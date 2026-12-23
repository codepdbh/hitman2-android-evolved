/*
 * gl_gles3_backend.c - the real graphics backend: OpenGL ES 3.0 over EGL (Android).
 *
 * Takes what h2_gl.c produces (state snapshot + vertex lists + RGBA8 textures) and draws it with one
 * "fixed-function emulation" shader: per-vertex lighting (8 lights, material, colour material, directional /
 * positional / spot), two texture units with the GL 1.x environments MODULATE / REPLACE / ADD / DECAL, texgen
 * (object linear, eye linear, sphere map with the default planes), fog (linear, exp, exp2), alpha test.
 * The surface is an EGL window when the host supplied one (h2_gles3_set_native_window) and a headless pbuffer
 * otherwise, which is what the command-line probe on a phone uses.
 *
 * Not implemented, by choice or because nothing needs it yet (a use is logged once, never silently accepted):
 *   glPolygonMode LINE/POINT (no ES equivalent), GL_FLAT shading, GL_BLEND texture environment (the
 *   environment colour is not tracked by the layer), two-sided lighting, local-viewer lighting, stencil.
 */
#if defined(__ANDROID__)

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include "h2_gl.h"
#include "h2_log.h"
#include "egl_config_policy.h"

#ifndef GL_CLAMP
#define GL_CLAMP 0x2900
#endif

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLSurface g_surf = EGL_NO_SURFACE;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLConfig g_config;
static EGLint g_present_error;
static GLuint g_scene_fbo;                    /* see "scene framebuffer" below */
static int g_use_fbo, g_present_w, g_present_h;
static void create_scene_fbo(int w, int h);
static GLuint g_cur_bound[2];                 /* texture-unit cache (see invalidate_gl_caches) */
static void active_unit(GLenum u);
static void invalidate_gl_caches(void);
static int g_state_valid;
static uint32_t g_applied[H2GL_MAX_TEXTURES][5];     /* min, mag, wrap s, wrap t, anisotropy last set on each GL texture (0 = unknown) */
static void *g_native_window;
static int g_w, g_h;
static uint64_t g_frame;
static char g_cap_path[260];
static uint64_t g_cap_frame;
static unsigned g_draws_this_frame;

/* The last small draw of a frame (at most 8 vertices) and where it landed, in picture pixels (origin top-left): in
 * the menus that is the mouse cursor sprite, drawn after everything else. Lets the touch layer move the cursor
 * closed-loop instead of guessing the game's mouse acceleration. Published once per presented frame. */
static volatile int g_probe_x = -1, g_probe_y = -1, g_probe_frame;
static int g_small_x = -1, g_small_y = -1;

static void note_small_draw(const H2GLState *s, const H2GLVertex *v, unsigned n)
{
    float minx = 1e30f, miny = 1e30f;
    for (unsigned i = 0; i < n; i++) {
        float p[4], q[4];
        for (int r = 0; r < 4; r++) p[r] = s->modelview.m[r] * v[i].pos[0] + s->modelview.m[4 + r] * v[i].pos[1] + s->modelview.m[8 + r] * v[i].pos[2] + s->modelview.m[12 + r] * v[i].pos[3];
        for (int r = 0; r < 4; r++) q[r] = s->projection.m[r] * p[0] + s->projection.m[4 + r] * p[1] + s->projection.m[8 + r] * p[2] + s->projection.m[12 + r] * p[3];
        if (q[3] == 0.0f) return;
        float nx = q[0] / q[3], ny = q[1] / q[3];
        float px = (nx * 0.5f + 0.5f) * (float)s->viewport[2] + (float)s->viewport[0];
        float py = (1.0f - (ny * 0.5f + 0.5f)) * (float)s->viewport[3] - (float)s->viewport[1];
        if (px < minx) minx = px;
        if (py < miny) miny = py;
    }
    g_small_x = (int)minx; g_small_y = (int)miny;
}

/* Position of the last small draw of the last presented frame, or -1,-1 if there was none. */
int h2_gles3_cursor_probe(int *x, int *y) { *x = g_probe_x; *y = g_probe_y; return g_probe_x >= 0; }
static int g_profile;
static int g_msaa_req = 4;             /* launcher choice: 0 off, 2 or 4 samples on the scene framebuffer */
static int g_aniso_req;            /* launcher choice: 0 off, else 2, 4, 8 or 16 */
static float g_aniso_max = 1.0f; /* what the driver offers (1 = no anisotropic filtering) */
static pthread_mutex_t g_info_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_info[768] = "GPU information available after starting the game.";

int h2_gles3_set_profile(int profile) {
    if (profile < 0 || profile > 3) return -1;
    g_profile = profile;
    return 0;
}
int h2_gles3_set_msaa(int samples) { g_msaa_req = samples < 2 ? 0 : samples > 4 ? 4 : samples; return 0; }
int h2_gles3_set_anisotropy(int level) { g_aniso_req = level < 2 ? 0 : level > 16 ? 16 : level; return 0; }
void h2_gles3_description(char *out, unsigned capacity) {
    if (!capacity) return;
    pthread_mutex_lock(&g_info_lock);
    snprintf(out, capacity, "%s", g_info);
    pthread_mutex_unlock(&g_info_lock);
}

void h2_gles3_set_native_window(void *anativewindow) { g_native_window = anativewindow; }
int h2_gles3_present_error(void) { return g_present_error; }

int h2_gles3_replace_native_window(void *window)
{
    if (g_dpy == EGL_NO_DISPLAY || g_ctx == EGL_NO_CONTEXT) return -1;
    if (!eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) goto failed;
    if (g_surf != EGL_NO_SURFACE) {
        if (!eglDestroySurface(g_dpy, g_surf)) goto failed;
        g_surf = EGL_NO_SURFACE;
    }
    g_native_window = window;
    if (window) {
        g_surf = eglCreateWindowSurface(g_dpy, g_config, (EGLNativeWindowType)window, 0);
        if (g_surf == EGL_NO_SURFACE || !eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) goto failed;
        if (!eglSwapInterval(g_dpy, 1)) goto failed;
        {   EGLint sw = 0, sh = 0; eglQuerySurface(g_dpy, g_surf, EGL_WIDTH, &sw); eglQuerySurface(g_dpy, g_surf, EGL_HEIGHT, &sh);
            if (sw > 0 && sh > 0) { g_present_w = sw; g_present_h = sh; } }
        if (g_use_fbo) glBindFramebuffer(GL_FRAMEBUFFER, g_scene_fbo);   /* a new surface starts on the default framebuffer */
    }
    g_present_error = 0;
    H2_INFO(H2_LOG_GRAPHICS, "EGL window %s; context and textures retained", window ? "reattached" : "detached");
    return 0;
failed:
    H2_ERROR(H2_LOG_GRAPHICS, "EGL window replacement failed: 0x%X", eglGetError());
    return -1;
}
void h2_gles3_request_capture(const char *ppm_path, uint64_t frame)
{
    snprintf(g_cap_path, sizeof g_cap_path, "%s", ppm_path);
    g_cap_frame = frame;
}

/* ---------------- shaders ---------------- */
static const char *k_vs =
"#version 300 es\n"
"invariant gl_Position;\n"
"layout(location=0) in vec4 a_pos; layout(location=1) in vec3 a_nrm; layout(location=2) in vec4 a_col;\n"
"layout(location=3) in vec4 a_tc0; layout(location=4) in vec4 a_tc1;\n"
"uniform mat4 u_mv, u_proj, u_texm0, u_texm1; uniform mat3 u_nmat;\n"
"uniform int u_lighting, u_normalize, u_cm, u_cm_mode;\n"
"uniform vec4 u_lmodel;\n"
"uniform vec4 u_mat_amb, u_mat_dif, u_mat_spec, u_mat_emi; uniform float u_mat_shin;\n"
"uniform int u_l_on[8]; uniform vec4 u_l_amb[8], u_l_dif[8], u_l_spec[8], u_l_pos[8], u_l_sp[8]; uniform vec3 u_l_sdir[8], u_l_att[8];\n"
"uniform ivec4 u_tg0, u_tg1;   /* texgen mode per S,T,R,Q: 0 off, 1 object, 2 eye, 3 sphere */\n"
"out vec4 v_col; out vec4 v_tc0; out vec4 v_tc1; out float v_eyez;\n"
"/* NaN guards: pow(0,0) and normalize(0) are undefined in GLSL and come out as NaN on some GPUs (Adreno), which\n"
" * paints a whole vertex black. Fixed-function GL never produces NaN there, so neither may this shader. */\n"
"vec3 snorm(vec3 v) { float l = dot(v, v); return l > 1e-24 ? v * inversesqrt(l) : v; }\n"
"float spow(float x, float e) { return e <= 0.0 ? 1.0 : (x <= 0.0 ? 0.0 : pow(x, e)); }\n"
"vec4 texgen(vec4 tc, ivec4 tg, vec4 obj, vec4 eye, vec3 en) {\n"
"  if (tg.x == 3 || tg.y == 3) {\n"
"    vec3 u = snorm(eye.xyz); vec3 r = reflect(u, en); float m = 2.0 * sqrt(r.x*r.x + r.y*r.y + (r.z+1.0)*(r.z+1.0));\n"
"    tc.xy = r.xy / max(m, 1e-6) + 0.5; return tc; }\n"
"  if (tg.x == 1) tc.x = obj.x; else if (tg.x == 2) tc.x = eye.x;\n"
"  if (tg.y == 1) tc.y = obj.y; else if (tg.y == 2) tc.y = eye.y;\n"
"  if (tg.z == 1) tc.z = obj.z; else if (tg.z == 2) tc.z = eye.z;\n"
"  if (tg.w == 1) tc.w = obj.w; else if (tg.w == 2) tc.w = eye.w;\n"
"  return tc; }\n"
"void main() {\n"
"  vec4 eye = u_mv * a_pos; gl_Position = u_proj * eye; v_eyez = abs(eye.z);\n"
"  vec3 n = u_nmat * a_nrm; if (u_normalize != 0) n = snorm(n);\n"
"  vec4 col = a_col;\n"
"  if (u_lighting != 0) {\n"
"    vec4 amb = u_mat_amb, dif = u_mat_dif, spe = u_mat_spec, emi = u_mat_emi;\n"
"    if (u_cm != 0) { if (u_cm_mode == 0x1200) amb = a_col; else if (u_cm_mode == 0x1201) dif = a_col; else if (u_cm_mode == 0x1202) spe = a_col;\n"
"                     else if (u_cm_mode == 0x1600) emi = a_col; else { amb = a_col; dif = a_col; } }\n"
"    vec3 c = emi.rgb + amb.rgb * u_lmodel.rgb;\n"
"    for (int i = 0; i < 8; i++) { if (u_l_on[i] == 0) continue;\n"
"      vec3 L; float att = 1.0;\n"
"      if (u_l_pos[i].w == 0.0) L = snorm(u_l_pos[i].xyz);\n"
"      else { vec3 d = u_l_pos[i].xyz - eye.xyz; float dist = max(length(d), 1e-6); L = d / dist;\n"
"             att = 1.0 / max(u_l_att[i].x + u_l_att[i].y * dist + u_l_att[i].z * dist * dist, 1e-6); }\n"
"      float spot = 1.0;\n"
"      if (u_l_sp[i].y != 180.0) { float cd = dot(-L, snorm(u_l_sdir[i])); spot = cd >= cos(radians(u_l_sp[i].y)) ? spow(cd, u_l_sp[i].x) : 0.0; }\n"
"      float ndl = max(dot(n, L), 0.0);\n"
"      vec3 t = u_l_amb[i].rgb * amb.rgb + ndl * u_l_dif[i].rgb * dif.rgb;\n"
"      /* The game draws with a black specular material and shininess 0: skip the highlight when its weight is zero,\n"
"       * so no GPU ever evaluates it (Mali and Adreno phones have painted whole characters black through it). */\n"
"      vec3 ks = u_l_spec[i].rgb * spe.rgb;\n"
"      if (ndl > 0.0 && any(greaterThan(abs(ks), vec3(0.0)))) t += spow(dot(n, snorm(L + vec3(0.0, 0.0, 1.0))), u_mat_shin) * ks;\n"
"      c += att * spot * t; }\n"
"    col = vec4(clamp(c, 0.0, 1.0), dif.a); }\n"
"  v_col = col;\n"
"  vec3 en = snorm(n);\n"
"  v_tc0 = u_texm0 * texgen(a_tc0, u_tg0, a_pos, eye, en);\n"
"  v_tc1 = u_texm1 * texgen(a_tc1, u_tg1, a_pos, eye, en);\n"
"}\n";

static const char *k_fs =
"#version 300 es\n"
"precision highp float;\n"
"in vec4 v_col; in vec4 v_tc0; in vec4 v_tc1; in float v_eyez;\n"
"uniform sampler2D u_tex0, u_tex1; uniform int u_texon0, u_texon1, u_env0, u_env1;\n"
"uniform int u_fog, u_fogmode; uniform float u_fdens, u_fstart, u_fend; uniform vec4 u_fogcol;\n"
"uniform int u_atest, u_afunc; uniform float u_aref;\n"
"out vec4 o_col;\n"
"vec4 env(vec4 c, vec4 t, int mode) {\n"
"  if (mode == 0x1E01) return t;\n"
"  if (mode == 0x0104) return vec4(c.rgb + t.rgb, c.a * t.a);\n"
"  if (mode == 0x2101) return vec4(mix(c.rgb, t.rgb, t.a), c.a);\n"
"  return c * t; }\n"
"vec2 st(vec4 v) { return v.w != 0.0 && v.w != 1.0 ? v.xy / v.w : v.xy; }\n"
"void main() {\n"
"  vec4 c = v_col;\n"
"  if (u_texon0 != 0) c = env(c, texture(u_tex0, st(v_tc0)), u_env0);\n"
"  if (u_texon1 != 0) c = env(c, texture(u_tex1, st(v_tc1)), u_env1);\n"
"  if (u_atest != 0) {\n"
"    bool ok = true;\n"
"    if (u_afunc == 0x200) ok = false; else if (u_afunc == 0x201) ok = c.a < u_aref; else if (u_afunc == 0x202) ok = c.a == u_aref;\n"
"    else if (u_afunc == 0x203) ok = c.a <= u_aref; else if (u_afunc == 0x204) ok = c.a > u_aref; else if (u_afunc == 0x205) ok = c.a != u_aref;\n"
"    else if (u_afunc == 0x206) ok = c.a >= u_aref;\n"
"    if (!ok) discard; }\n"
"  if (u_fog != 0) {\n"
"    float f;\n"
"    if (u_fogmode == 0x2601) f = (u_fend - v_eyez) / max(u_fend - u_fstart, 1e-6);\n"
"    else if (u_fogmode == 0x800) f = exp(-u_fdens * v_eyez);\n"
"    else f = exp(-(u_fdens * v_eyez) * (u_fdens * v_eyez));\n"
"    c.rgb = mix(u_fogcol.rgb, c.rgb, clamp(f, 0.0, 1.0)); }\n"
"  o_col = c;\n"
"}\n";

static GLuint g_prog, g_vao, g_vbo, g_ebo;
static GLint U[64];
enum { uMV, uPROJ, uTEXM0, uTEXM1, uNMAT, uLIGHTING, uNORMALIZE, uCM, uCMMODE, uLMODEL, uMAMB, uMDIF, uMSPEC, uMEMI, uMSHIN,
       uLON, uLAMB, uLDIF, uLSPEC, uLPOS, uLSP, uLSDIR, uLATT, uTG0, uTG1, uTEX0, uTEX1, uTEXON0, uTEXON1, uENV0, uENV1,
       uFOG, uFOGMODE, uFDENS, uFSTART, uFEND, uFOGCOL, uATEST, uAFUNC, uAREF, uCOUNT };
static const char *const k_unames[uCOUNT] = {
    "u_mv", "u_proj", "u_texm0", "u_texm1", "u_nmat", "u_lighting", "u_normalize", "u_cm", "u_cm_mode", "u_lmodel", "u_mat_amb",
    "u_mat_dif", "u_mat_spec", "u_mat_emi", "u_mat_shin", "u_l_on", "u_l_amb", "u_l_dif", "u_l_spec", "u_l_pos", "u_l_sp",
    "u_l_sdir", "u_l_att", "u_tg0", "u_tg1", "u_tex0", "u_tex1", "u_texon0", "u_texon1", "u_env0", "u_env1", "u_fog",
    "u_fogmode", "u_fdens", "u_fstart", "u_fend", "u_fogcol", "u_atest", "u_afunc", "u_aref" };

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, 0);
    glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[2048]; glGetShaderInfoLog(s, sizeof log, 0, log); H2_ERROR(H2_LOG_GRAPHICS, "GLES shader compile failed: %s", log); return 0; }
    return s;
}

/* Copy of `src` with the first occurrence of `from` replaced by `to` (malloc'd; the caller frees). */
static char *replace_once(const char *src, const char *from, const char *to)
{
    const char *at = strstr(src, from);
    size_t n = strlen(src), lf = strlen(from), lt = strlen(to);
    char *out = (char *)malloc(n - (at ? lf : 0) + (at ? lt : 0) + 1);
    if (!out) return 0;
    if (!at) { memcpy(out, src, n + 1); return out; }
    memcpy(out, src, (size_t)(at - src)); memcpy(out + (at - src), to, lt); memcpy(out + (at - src) + lt, at + lf, n - (size_t)(at - src) - lf + 1);
    return out;
}

static int g_shader_variant;

/* Shader variants, most faithful first. A driver that rejects one is not abandoned: the next, more conservative
 * variant is tried, and the one in use is logged and shown in the GPU info.
 *   0  full: invariant position (stable depth for decals/shadows), highp fragment math, 8 lights
 *   1  as 0 without the `invariant` qualifier (some drivers refuse or mis-handle it)
 *   2  as 1 with mediump fragment math and 4 lights (visibly reduced: last resort, reported as such) */
static int try_variant(int v)
{
    char *vs_src = replace_once(k_vs, v >= 1 ? "invariant gl_Position;\n" : "\x01", "");
    char *fs_src = replace_once(k_fs, v >= 2 ? "precision highp float;" : "\x01", "precision mediump float;");
    if (vs_src && v >= 2) { char *t = replace_once(vs_src, "i < 8; i++) { if (u_l_on[i] == 0)", "i < 4; i++) { if (u_l_on[i] == 0)"); free(vs_src); vs_src = t; }
    GLuint vs = vs_src ? compile(GL_VERTEX_SHADER, vs_src) : 0, fs = fs_src ? compile(GL_FRAGMENT_SHADER, fs_src) : 0;
    free(vs_src); free(fs_src);
    if (!vs || !fs) { if (vs) glDeleteShader(vs); if (fs) glDeleteShader(fs); return -1; }
    GLuint p = glCreateProgram();
    glAttachShader(p, vs); glAttachShader(p, fs);
    glLinkProgram(p);
    glDeleteShader(vs); glDeleteShader(fs);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[2048]; glGetProgramInfoLog(p, sizeof log, 0, log); H2_ERROR(H2_LOG_GRAPHICS, "GLES program link failed (variant %d): %s", v, log); glDeleteProgram(p); return -1; }
    g_prog = p;
    for (int i = 0; i < uCOUNT; i++) U[i] = glGetUniformLocation(g_prog, k_unames[i]);
    return 0;
}

static int build_program(void)
{
    /* The compatibility profiles (1 Mali, 2 Unisoc) start one step down: they exist for drivers that need it. */
    int start = (g_profile == 1 || g_profile == 2) ? 1 : 0;
    for (int v = start; v <= 2; v++) {
        if (try_variant(v) == 0) {
            g_shader_variant = v;
            if (v == 2) H2_WARN(H2_LOG_GRAPHICS, "GLES shader variant 2 (reduced: mediump, 4 lights) is in use: the driver rejected the full shaders");
            else H2_INFO(H2_LOG_GRAPHICS, "GLES shader variant %d in use", v);
            return 0;
        }
        H2_WARN(H2_LOG_GRAPHICS, "GLES shader variant %d failed on this driver%s", v, v < 2 ? ": trying a more conservative one" : "");
    }
    return -1;
}

/* What the driver offers, for the log and the launcher's GPU info (facts read from the driver, no vendor guesses). */
static void log_driver_caps(void)
{
    GLint vu = 0, vv = 0, fu = 0, range[2] = { 0, 0 }, prec = 0;
    glGetIntegerv(GL_MAX_VERTEX_UNIFORM_VECTORS, &vu); glGetIntegerv(GL_MAX_VARYING_VECTORS, &vv);
    glGetIntegerv(GL_MAX_FRAGMENT_UNIFORM_VECTORS, &fu);
    glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER, GL_HIGH_FLOAT, range, &prec);
    H2_INFO(H2_LOG_GRAPHICS, "GLES driver: %s | max vertex uniform vectors %d, fragment %d, varyings %d, highp fragment %s (precision bits %d)",
            (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION), vu, fu, vv, prec ? "yes" : "NO", prec);
    if (vu < 96) H2_WARN(H2_LOG_GRAPHICS, "GLES driver offers only %d vertex uniform vectors: the lighting shader needs about 80", vu);
}

/* ---------------- textures ---------------- */
static GLuint g_tex[H2GL_MAX_TEXTURES];
static uint32_t g_tex_min[H2GL_MAX_TEXTURES], g_tex_mag[H2GL_MAX_TEXTURES], g_tex_wrap_s[H2GL_MAX_TEXTURES], g_tex_wrap_t[H2GL_MAX_TEXTURES];

static GLenum wrap_of(uint32_t w) { return w == GL_CLAMP ? GL_CLAMP_TO_EDGE : (GLenum)w; }

static GLuint tex_obj(uint32_t id)
{
    if (id >= H2GL_MAX_TEXTURES) id = 0;
    if (!g_tex[id]) {
        glGenTextures(1, &g_tex[id]);
        glBindTexture(GL_TEXTURE_2D, g_tex[id]);
        /* GL 1.1 defaults: minification NEAREST_MIPMAP_LINEAR, magnification LINEAR, wrap REPEAT */
        g_tex_min[id] = GL_NEAREST_MIPMAP_LINEAR; g_tex_mag[id] = GL_LINEAR; g_tex_wrap_s[id] = g_tex_wrap_t[id] = GL_REPEAT;
    }
    return g_tex[id];
}

static void apply_params(uint32_t id)
{
    /* a mipmap filter on a texture without the full chain is incomplete in ES; the layer uploads whatever levels the
     * guest gave. If only level 0 exists, fall back to the non-mipmapped filter so it samples at all. */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (GLint)g_tex_min[id]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, (GLint)g_tex_mag[id]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)wrap_of(g_tex_wrap_s[id]));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)wrap_of(g_tex_wrap_t[id]));
}

static unsigned char g_has_levels[H2GL_MAX_TEXTURES];      /* bit mask of uploaded mip levels (0..7) */

static void gb_tex_image(uint32_t id, int level, int w, int h, const uint8_t *rgba)
{
    if (id >= H2GL_MAX_TEXTURES) id = 0;
    active_unit(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, tex_obj(id)); g_cur_bound[0] = g_tex[id];
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    if (level < 8) g_has_levels[id] |= (unsigned char)(1u << level);
}
static void gb_tex_subimage(uint32_t id, int level, int x, int y, int w, int h, const uint8_t *rgba)
{
    if (id >= H2GL_MAX_TEXTURES) id = 0;
    active_unit(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, tex_obj(id)); g_cur_bound[0] = g_tex[id];
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, level, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
}
static void gb_tex_param(uint32_t id, uint32_t pname, uint32_t v)
{
    if (id >= H2GL_MAX_TEXTURES) id = 0;
    tex_obj(id);
    switch (pname) {
    case 0x2801: g_tex_min[id] = v; break;
    case 0x2800: g_tex_mag[id] = v; break;
    case 0x2802: g_tex_wrap_s[id] = v; break;
    case 0x2803: g_tex_wrap_t[id] = v; break;
    }
}
static void gb_tex_delete(uint32_t id)
{
    if (id == 0 || id >= H2GL_MAX_TEXTURES || !g_tex[id]) return;
    glDeleteTextures(1, &g_tex[id]); g_tex[id] = 0; g_has_levels[id] = 0;
    memset(g_applied[id], 0, sizeof g_applied[id]); g_cur_bound[0] = g_cur_bound[1] = 0;
}

/* Bind a guest texture on a GL unit with its sampler parameters; a mipmapped filter without a level chain
 * degrades to its non-mipmapped equivalent (same visual intent, complete texture). */
static void bind_unit(int unit, uint32_t id)
{
    if (id >= H2GL_MAX_TEXTURES) id = 0;
    GLuint t = tex_obj(id);
    active_unit(GL_TEXTURE0 + (GLenum)unit);
    if (g_cur_bound[unit] != t) { glBindTexture(GL_TEXTURE_2D, t); g_cur_bound[unit] = t; }
    uint32_t mn = g_tex_min[id];
    if (g_has_levels[id] == 1u || g_has_levels[id] == 0u) {
        if (mn == GL_NEAREST_MIPMAP_NEAREST || mn == GL_NEAREST_MIPMAP_LINEAR) mn = GL_NEAREST;
        else if (mn == GL_LINEAR_MIPMAP_NEAREST || mn == GL_LINEAR_MIPMAP_LINEAR) mn = GL_LINEAR;
    }
    uint32_t want[4] = { mn, g_tex_mag[id], wrap_of(g_tex_wrap_s[id]), wrap_of(g_tex_wrap_t[id]) };
    static const GLenum pn[4] = { GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER, GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T };
    for (int k = 0; k < 4; k++) if (g_applied[id][k] != want[k]) { glTexParameteri(GL_TEXTURE_2D, pn[k], (GLint)want[k]); g_applied[id][k] = want[k]; }
    /* Anisotropic filtering only helps (and only costs) on a mipmapped texture seen at a glancing angle. */
    uint32_t an = 1;
    if (g_aniso_req > 1 && g_aniso_max > 1.0f && mn >= 0x2700 && mn <= 0x2703) an = (uint32_t)(g_aniso_req < (int)g_aniso_max ? g_aniso_req : (int)g_aniso_max);
    if ((g_applied[id][4] ? g_applied[id][4] : 1u) != an) { glTexParameterf(GL_TEXTURE_2D, 0x84FE /* TEXTURE_MAX_ANISOTROPY_EXT */, (GLfloat)an); g_applied[id][4] = an; }
}

/* ---------------- state ---------------- */
static void warn_once(int *flag, const char *what) { if (!*flag) { *flag = 1; H2_WARN(H2_LOG_GRAPHICS, "GLES backend: %s is not implemented (ignored)", what); } }

static struct {
    int vp[4], sc[4], scissor, depth, depth_mask, cull, blend; GLenum depth_func, cull_mode, bsrc, bdst, beq;
} g_fs;
static void apply_fixed_state(const H2GLState *s)
{
    static int w_poly, w_flat;
    int all = !g_state_valid;
    if (all || memcmp(g_fs.vp, s->viewport, sizeof g_fs.vp)) { glViewport(s->viewport[0], s->viewport[1], s->viewport[2], s->viewport[3]); memcpy(g_fs.vp, s->viewport, sizeof g_fs.vp); }
    if (all || g_fs.scissor != s->scissor_test) { if (s->scissor_test) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST); g_fs.scissor = s->scissor_test; }
    if (s->scissor_test && (all || memcmp(g_fs.sc, s->scissor, sizeof g_fs.sc))) { glScissor(s->scissor[0], s->scissor[1], s->scissor[2], s->scissor[3]); memcpy(g_fs.sc, s->scissor, sizeof g_fs.sc); }
    if (all || g_fs.depth != s->depth_test) { if (s->depth_test) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST); g_fs.depth = s->depth_test; }
    if (all || g_fs.depth_func != (GLenum)s->depth_func) { glDepthFunc((GLenum)s->depth_func); g_fs.depth_func = (GLenum)s->depth_func; }
    if (all || g_fs.depth_mask != s->depth_mask) { glDepthMask(s->depth_mask ? GL_TRUE : GL_FALSE); g_fs.depth_mask = s->depth_mask; }
    if (all || g_fs.cull != s->cull_face) { if (s->cull_face) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE); g_fs.cull = s->cull_face; }
    if (s->cull_face && (all || g_fs.cull_mode != (GLenum)s->cull_mode)) { glCullFace((GLenum)s->cull_mode); g_fs.cull_mode = (GLenum)s->cull_mode; }
    if (all || g_fs.blend != s->blend) { if (s->blend) glEnable(GL_BLEND); else glDisable(GL_BLEND); g_fs.blend = s->blend; }
    if (s->blend && (all || g_fs.bsrc != (GLenum)s->blend_src || g_fs.bdst != (GLenum)s->blend_dst)) {
        glBlendFunc((GLenum)s->blend_src, (GLenum)s->blend_dst); g_fs.bsrc = (GLenum)s->blend_src; g_fs.bdst = (GLenum)s->blend_dst;
    }
    if (s->blend && (all || g_fs.beq != (GLenum)s->blend_equation)) { glBlendEquation((GLenum)s->blend_equation); g_fs.beq = (GLenum)s->blend_equation; }
    g_state_valid = 1;
    if (s->polygon_mode != 0x1B02 /* GL_FILL */) warn_once(&w_poly, "glPolygonMode other than FILL");
    if (s->shade_model == 0x1D00) warn_once(&w_flat, "GL_FLAT shading (drawn smooth)");
}

static void mat3_normal(const H2Mat4 *mv, float out[9])
{
    /* inverse transpose of the upper 3x3 of the modelview (column-major) */
    const float *m = mv->m;
    float a = m[0], b = m[4], c = m[8], d = m[1], e = m[5], f = m[9], g = m[2], h = m[6], i = m[10];
    float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (fabsf(det) < 1e-20f) { for (int k = 0; k < 9; k++) out[k] = (k % 4 == 0); return; }
    float r = 1.0f / det;
    /* inverse rows: inv[row][col]; the transpose of the inverse, stored column-major, equals the inverse row-major */
    float inv00 = (e * i - f * h) * r, inv01 = (c * h - b * i) * r, inv02 = (b * f - c * e) * r;
    float inv10 = (f * g - d * i) * r, inv11 = (a * i - c * g) * r, inv12 = (c * d - a * f) * r;
    float inv20 = (d * h - e * g) * r, inv21 = (b * g - a * h) * r, inv22 = (a * e - b * d) * r;
    /* normal matrix N = (M^-1)^T: N[row][col] = inv[col][row]; GL uniform is column-major: out[col*3+row] */
    out[0] = inv00; out[1] = inv01; out[2] = inv02;
    out[3] = inv10; out[4] = inv11; out[5] = inv12;
    out[6] = inv20; out[7] = inv21; out[8] = inv22;
}

/* Uniform cache: a value is sent to the driver only when it differs from what the program already holds. Each GL
 * call costs microseconds on a phone and the game makes hundreds of draws per frame with mostly unchanged state. */
static unsigned char g_ucache[uCOUNT][512];
static int g_ulen[uCOUNT];
static int uchanged(int k, const void *data, int len)
{
    if (g_ulen[k] == len && memcmp(g_ucache[k], data, (size_t)len) == 0) return 0;
    memcpy(g_ucache[k], data, (size_t)len); g_ulen[k] = len;
    return 1;
}
static void u1i(int k, GLint v) { if (uchanged(k, &v, 4)) glUniform1i(U[k], v); }
static void u1f(int k, GLfloat v) { if (uchanged(k, &v, 4)) glUniform1f(U[k], v); }
static void u1iv(int k, int n, const GLint *p) { if (uchanged(k, p, 4 * n)) glUniform1iv(U[k], n, p); }
static void u3fv(int k, int n, const GLfloat *p) { if (uchanged(k, p, 12 * n)) glUniform3fv(U[k], n, p); }
static void u4fv(int k, int n, const GLfloat *p) { if (uchanged(k, p, 16 * n)) glUniform4fv(U[k], n, p); }
static void u4iv(int k, const GLint *p) { if (uchanged(k, p, 16)) glUniform4iv(U[k], 1, p); }
static void um3(int k, const GLfloat *p) { if (uchanged(k, p, 36)) glUniformMatrix3fv(U[k], 1, GL_FALSE, p); }
static void um4(int k, const GLfloat *p) { if (uchanged(k, p, 64)) glUniformMatrix4fv(U[k], 1, GL_FALSE, p); }

/* Program / texture-unit / fixed-state caches; post_pass() and window changes invalidate them. */
static GLuint g_cur_prog;
static GLenum g_cur_active = 0;
static GLuint g_cur_bound[2];
static int g_state_valid;
static void use_program(GLuint p) { if (g_cur_prog != p) { glUseProgram(p); g_cur_prog = p; } }
static void active_unit(GLenum u) { if (g_cur_active != u) { glActiveTexture(u); g_cur_active = u; } }
static void invalidate_gl_caches(void) { g_cur_prog = 0; g_cur_active = 0; g_cur_bound[0] = g_cur_bound[1] = 0; g_state_valid = 0; }

static void upload_uniforms(const H2GLState *s)
{
    static int w_blend, w_ts;
    use_program(g_prog);
    um4(uMV, s->modelview.m);
    um4(uPROJ, s->projection.m);
    um4(uTEXM0, s->tex[0].matrix.m);
    um4(uTEXM1, s->tex[1].matrix.m);
    float nm[9]; mat3_normal(&s->modelview, nm);
    um3(uNMAT, nm);
    u1i(uLIGHTING, s->lighting); u1i(uNORMALIZE, s->normalize);
    u1i(uCM, s->color_material); u1i(uCMMODE, (GLint)s->color_material_mode);
    u4fv(uLMODEL, 1, s->light_model_ambient);
    const H2GLMaterial *m = &s->material_front;
    u4fv(uMAMB, 1, m->ambient); u4fv(uMDIF, 1, m->diffuse); u4fv(uMSPEC, 1, m->specular);
    u4fv(uMEMI, 1, m->emission); u1f(uMSHIN, m->shininess);
    GLint on[8]; float amb[32], dif[32], spec[32], pos[32], sp[32], sdir[24], att[24];
    for (int i = 0; i < 8; i++) {
        const H2GLLight *l = &s->light[i];
        on[i] = s->light_enabled[i];
        memcpy(amb + 4 * i, l->ambient, 16); memcpy(dif + 4 * i, l->diffuse, 16); memcpy(spec + 4 * i, l->specular, 16);
        memcpy(pos + 4 * i, l->position, 16);
        sp[4 * i] = l->spot_exponent; sp[4 * i + 1] = l->spot_cutoff; sp[4 * i + 2] = 0; sp[4 * i + 3] = 0;
        memcpy(sdir + 3 * i, l->spot_dir, 12);
        att[3 * i] = l->att_const; att[3 * i + 1] = l->att_linear; att[3 * i + 2] = l->att_quad;
    }
    u1iv(uLON, 8, on); u4fv(uLAMB, 8, amb); u4fv(uLDIF, 8, dif); u4fv(uLSPEC, 8, spec);
    u4fv(uLPOS, 8, pos); u4fv(uLSP, 8, sp); u3fv(uLSDIR, 8, sdir); u3fv(uLATT, 8, att);
    for (int u = 0; u < 2; u++) {
        GLint tg[4];
        for (int k = 0; k < 4; k++) {
            uint32_t mode = s->tex[u].gen_mode[k];
            tg[k] = !s->tex[u].gen_enabled[k] ? 0 : mode == 0x2401 ? 1 : mode == 0x2400 ? 2 : mode == 0x2402 ? 3 : 0;
        }
        u4iv(u ? uTG1 : uTG0, tg);
        u1i(u ? uTEXON1 : uTEXON0, s->tex[u].enabled);
        uint32_t env = s->tex[u].env_mode;
        if (env == 0x0BE2) { warn_once(&w_blend, "GL_BLEND texture environment (drawn as MODULATE)"); env = 0x2100; }
        u1i(u ? uENV1 : uENV0, (GLint)env);
        u1i(u ? uTEX1 : uTEX0, u);
        (void)w_ts;
    }
    u1i(uFOG, s->fog); u1i(uFOGMODE, (GLint)s->fog_mode);
    u1f(uFDENS, s->fog_density); u1f(uFSTART, s->fog_start); u1f(uFEND, s->fog_end);
    u4fv(uFOGCOL, 1, s->fog_color);
    u1i(uATEST, s->alpha_test); u1i(uAFUNC, (GLint)s->alpha_func); u1f(uAREF, s->alpha_ref);
}

/* ---------------- backend functions ---------------- */
static int try_surface_config(void *user, int depth, int stencil)
{
    const EGLint attr[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, g_native_window ? EGL_WINDOW_BIT : EGL_PBUFFER_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, depth, EGL_STENCIL_SIZE, stencil, EGL_NONE };
    EGLint count = 0;
    if (!eglChooseConfig(g_dpy, attr, (EGLConfig *)user, 1, &count)) {
        H2_ERROR(H2_LOG_GRAPHICS, "eglChooseConfig failed (0x%X)", eglGetError());
        return -1;
    }
    H2_INFO(H2_LOG_GRAPHICS, "EGL surface candidate depth=%d stencil=%d: %s", depth, stencil, count ? "available" : "unavailable");
    return count > 0;
}

static int gb_init(int w, int h)
{
    g_w = w; g_h = h;
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj, min;
    if (g_dpy == EGL_NO_DISPLAY || !eglInitialize(g_dpy, &maj, &min)) { H2_ERROR(H2_LOG_GRAPHICS, "EGL: no display (0x%X)", eglGetError()); return -1; }
    EGLConfig cfg;
    int selected = h2_egl_select_config(g_profile, try_surface_config, &cfg);
    if (selected < 0) { H2_ERROR(H2_LOG_GRAPHICS, "EGL: no usable ES3 surface for graphics profile %d", g_profile); return -1; }
    if (selected > 0) H2_WARN(H2_LOG_GRAPHICS, "EGL compatibility surface: requested depth=%d stencil=%d", h2_egl_formats[selected][0], h2_egl_formats[selected][1]);
    g_config = cfg;
    if (g_native_window) g_surf = eglCreateWindowSurface(g_dpy, cfg, (EGLNativeWindowType)g_native_window, 0);
    else { const EGLint pb[] = { EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE }; g_surf = eglCreatePbufferSurface(g_dpy, cfg, pb); }
    if (g_surf == EGL_NO_SURFACE) { H2_ERROR(H2_LOG_GRAPHICS, "EGL: surface creation failed (0x%X)", eglGetError()); return -1; }
    const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    g_ctx = eglCreateContext(g_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (g_ctx == EGL_NO_CONTEXT || !eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) { H2_ERROR(H2_LOG_GRAPHICS, "EGL: context failed (0x%X)", eglGetError()); return -1; }
    H2_INFO(H2_LOG_GRAPHICS, "GLES: %s | %s | %s (%s surface %dx%d)", (const char *)glGetString(GL_VENDOR), (const char *)glGetString(GL_RENDERER),
            (const char *)glGetString(GL_VERSION), g_native_window ? "window" : "pbuffer", w, h);
    GLint max_texture = 0, texture_units = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_texture);
    glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &texture_units);
    if (texture_units < 2) { H2_ERROR(H2_LOG_GRAPHICS, "GLES: two texture units are required, found %d", texture_units); return -1; }
    EGLint actual_depth = 0, actual_stencil = 0;
    if (!eglGetConfigAttrib(g_dpy, cfg, EGL_DEPTH_SIZE, &actual_depth) ||
        !eglGetConfigAttrib(g_dpy, cfg, EGL_STENCIL_SIZE, &actual_stencil)) {
        H2_ERROR(H2_LOG_GRAPHICS, "EGL: cannot inspect selected surface (0x%X)", eglGetError()); return -1;
    }
    pthread_mutex_lock(&g_info_lock);
    snprintf(g_info, sizeof g_info, "%s | %s\n%s\nSystem GLES driver | profile %d | depth %d, stencil %d\nMax texture %d | texture units %d",
        (const char *)glGetString(GL_VENDOR), (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION),
        g_profile, actual_depth, actual_stencil, max_texture, texture_units);
    pthread_mutex_unlock(&g_info_lock);
    H2_INFO(H2_LOG_GRAPHICS, "graphics profile %d: depth=%d stencil=%d max_texture=%d units=%d", g_profile, actual_depth, actual_stencil, max_texture, texture_units);
    if (g_native_window) eglSwapInterval(g_dpy, 1);         /* pace to the display: the game would otherwise run at hundreds of fps */
    log_driver_caps();
    {   GLint n = 0, has = 0; glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        for (GLint i = 0; i < n && !has; i++) { const char *e = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)i); has = e && strcmp(e, "GL_EXT_texture_filter_anisotropic") == 0; }
        g_aniso_max = 1.0f;
        if (has) glGetFloatv(0x84FF /* MAX_TEXTURE_MAX_ANISOTROPY_EXT */, &g_aniso_max);
        if (g_aniso_max < 1.0f) g_aniso_max = 1.0f;
        H2_INFO(H2_LOG_GRAPHICS, "anisotropic filtering: driver offers up to %gx; requested %dx%s", (double)g_aniso_max, g_aniso_req,
                g_aniso_req > 1 && g_aniso_max <= 1.0f ? " (not available on this driver)" : "");
        pthread_mutex_lock(&g_info_lock);
        { size_t used = strlen(g_info); snprintf(g_info + used, sizeof g_info - used, "%cAnisotropic filtering: %s (driver max %gx)", 10,
                                                g_aniso_req > 1 && g_aniso_max > 1.0f ? (g_aniso_req >= 16 ? "16x" : g_aniso_req >= 8 ? "8x" : g_aniso_req >= 4 ? "4x" : "2x") : "off", (double)g_aniso_max); }
        pthread_mutex_unlock(&g_info_lock);
    }
    if (build_program() != 0) return -1;
    pthread_mutex_lock(&g_info_lock);
    { size_t used = strlen(g_info); snprintf(g_info + used, sizeof g_info - used, "%cShader variant %d%s", 10, g_shader_variant, g_shader_variant == 2 ? " (reduced)" : ""); }
    pthread_mutex_unlock(&g_info_lock);
    glGenVertexArrays(1, &g_vao); glGenBuffers(1, &g_vbo); glGenBuffers(1, &g_ebo);
    {   EGLint sw = 0, sh = 0; eglQuerySurface(g_dpy, g_surf, EGL_WIDTH, &sw); eglQuerySurface(g_dpy, g_surf, EGL_HEIGHT, &sh);
        g_present_w = sw > 0 ? sw : w; g_present_h = sh > 0 ? sh : h; }
    create_scene_fbo(w, h);
    glBindVertexArray(g_vao); glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    const GLsizei stride = sizeof(H2GLVertex);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, stride, (void *)offsetof(H2GLVertex, pos));
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, (void *)offsetof(H2GLVertex, normal));
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, (void *)offsetof(H2GLVertex, color));
    glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, stride, (void *)offsetof(H2GLVertex, tc[0]));
    glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, stride, (void *)offsetof(H2GLVertex, tc[1]));
    for (int i = 0; i < 5; i++) glEnableVertexAttribArray((GLuint)i);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ebo);
    return 0;
}

static void gb_shutdown(void)
{
    if (g_dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g_ctx != EGL_NO_CONTEXT) eglDestroyContext(g_dpy, g_ctx);
        if (g_surf != EGL_NO_SURFACE) eglDestroySurface(g_dpy, g_surf);
        eglTerminate(g_dpy);
    }
    g_dpy = EGL_NO_DISPLAY; g_surf = EGL_NO_SURFACE; g_ctx = EGL_NO_CONTEXT;
}

static int gb_read_pixels(int x, int y, int w, int h, uint8_t *rgba)
{
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    return glGetError() == GL_NO_ERROR;
}

static void write_ppm(const char *path)
{
    uint8_t *px = (uint8_t *)malloc((size_t)g_w * (size_t)g_h * 4);
    FILE *f = px ? fopen(path, "wb") : 0;
    if (!px || !f) { H2_ERROR(H2_LOG_GRAPHICS, "capture: cannot write %s", path); free(px); if (f) fclose(f); return; }
    gb_read_pixels(0, 0, g_w, g_h, px);
    fprintf(f, "P6\n%d %d\n255\n", g_w, g_h);
    for (int y = g_h - 1; y >= 0; y--)                      /* GL rows run bottom-up */
        for (int x = 0; x < g_w; x++) fwrite(px + ((size_t)y * (size_t)g_w + (size_t)x) * 4, 1, 3, f);
    fclose(f); free(px);
    H2_INFO(H2_LOG_GRAPHICS, "captured frame %llu to %s", (unsigned long long)g_frame, path);
}

/* ---------------- scene framebuffer + final pass (gamma ramp) ----------------
 * The game sets a display gamma ramp (SetDeviceGammaRamp; its ini asks for GammaValue 0.63) that on Windows
 * brightens the finished picture. Applying it per draw would be wrong for blended geometry, so the scene is drawn
 * into a 4x multisampled framebuffer, resolved into a texture and copied to the screen through the ramp (a 256-entry
 * lookup per channel). If the framebuffer cannot be created the game still renders, straight to the screen and
 * without the ramp (logged). */
static GLuint g_scene_color, g_scene_depth, g_resolve_fbo, g_resolve_tex, g_lut_tex, g_post_prog, g_post_vao;
static int g_lut_dirty = 1;
static uint16_t g_ramp[3][256];
static int g_ramp_set;

static const char *k_post_vs =
"#version 300 es\n"
"out vec2 v_uv;\n"
"void main() { vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2)); v_uv = p; gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
static const char *k_post_fs =
"#version 300 es\n"
"precision highp float;\n"
"in vec2 v_uv; uniform sampler2D u_scene, u_lut; out vec4 o;\n"
"void main() {\n"
"  vec3 c = clamp(texture(u_scene, v_uv).rgb, 0.0, 1.0) * (255.0 / 256.0) + (0.5 / 256.0);\n"
"  o = vec4(texture(u_lut, vec2(c.r, 0.5)).r, texture(u_lut, vec2(c.g, 0.5)).g, texture(u_lut, vec2(c.b, 0.5)).b, 1.0);\n"
"}\n";

static int build_post_program(void)
{
    GLuint vs = compile(GL_VERTEX_SHADER, k_post_vs), fs = compile(GL_FRAGMENT_SHADER, k_post_fs);
    if (!vs || !fs) return -1;
    g_post_prog = glCreateProgram();
    glAttachShader(g_post_prog, vs); glAttachShader(g_post_prog, fs);
    glLinkProgram(g_post_prog);
    glDeleteShader(vs); glDeleteShader(fs);
    GLint ok = 0; glGetProgramiv(g_post_prog, GL_LINK_STATUS, &ok);
    if (!ok) { char log[1024]; glGetProgramInfoLog(g_post_prog, sizeof log, 0, log); H2_ERROR(H2_LOG_GRAPHICS, "post-process link failed: %s", log); return -1; }
    glUseProgram(g_post_prog);
    glUniform1i(glGetUniformLocation(g_post_prog, "u_scene"), 0);
    glUniform1i(glGetUniformLocation(g_post_prog, "u_lut"), 1);
    return 0;
}

static void upload_lut(void)
{
    uint8_t lut[256 * 4];
    for (int i = 0; i < 256; i++) {
        for (int ch = 0; ch < 3; ch++) lut[i * 4 + ch] = g_ramp_set ? (uint8_t)(g_ramp[ch][i] >> 8) : (uint8_t)i;
        lut[i * 4 + 3] = 255;
    }
    if (!g_lut_tex) glGenTextures(1, &g_lut_tex);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, g_lut_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, lut);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glActiveTexture(GL_TEXTURE0);
    g_lut_dirty = 0;
}

static void create_scene_fbo(int w, int h)
{
    GLint max_samples = 0;
    glGetIntegerv(GL_MAX_SAMPLES, &max_samples);
    int samples = g_msaa_req < max_samples ? g_msaa_req : max_samples;      /* 0 = a plain single-sample framebuffer */
    glGenFramebuffers(1, &g_scene_fbo); glGenRenderbuffers(1, &g_scene_color); glGenRenderbuffers(1, &g_scene_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, g_scene_color);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, w, h);
    glBindRenderbuffer(GL_RENDERBUFFER, g_scene_depth);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, w, h);
    glBindFramebuffer(GL_FRAMEBUFFER, g_scene_fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g_scene_color);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g_scene_depth);
    GLenum st1 = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glGenTextures(1, &g_resolve_tex);
    glBindTexture(GL_TEXTURE_2D, g_resolve_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &g_resolve_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_resolve_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_resolve_tex, 0);
    GLenum st2 = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glGenVertexArrays(1, &g_post_vao);
    if (st1 != GL_FRAMEBUFFER_COMPLETE || st2 != GL_FRAMEBUFFER_COMPLETE || build_post_program() != 0) {
        H2_WARN(H2_LOG_GRAPHICS, "scene framebuffer unavailable (status 0x%X / 0x%X): drawing straight to the screen, no gamma ramp", st1, st2);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        g_use_fbo = 0;
        return;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, g_scene_fbo);
    g_use_fbo = 1;
    H2_INFO(H2_LOG_GRAPHICS, "scene framebuffer %dx%d, %s%d, resolved through the gamma ramp", w, h, samples ? "multisampled x" : "no multisampling, samples ", samples);
}

/* Resolve the multisampled scene and copy it to the screen through the ramp. Leaves the scene framebuffer bound. */
static void post_pass(void)
{
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_scene_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_resolve_fbo);
    glBlitFramebuffer(0, 0, g_w, g_h, 0, 0, g_w, g_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    {   const GLenum discard[1] = { GL_DEPTH_STENCIL_ATTACHMENT };
        glInvalidateFramebuffer(GL_READ_FRAMEBUFFER, 1, discard); }      /* tilers need not keep the multisampled depth */
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, g_present_w, g_present_h);
    glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
    if (g_lut_dirty) upload_lut();
    glUseProgram(g_post_prog);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, g_resolve_tex);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, g_lut_tex);
    glActiveTexture(GL_TEXTURE0);
    glBindVertexArray(g_post_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(g_vao);
    invalidate_gl_caches();
}

/* Where a frame's time goes: inside this backend (GL calls on the CPU), in eglSwapBuffers (waiting for the GPU /
 * display), and everything else (the recompiled game itself). Reported every 10 s with the frame rate. */
static uint64_t g_prof_draw_ns, g_prof_swap_ns, g_prof_draws, g_prof_verts, g_prof_state_ns, g_prof_upload_ns, g_prof_drawcall_ns;
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

static void report_fps(void)
{
    static struct timespec t0; static uint64_t f0;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (!t0.tv_sec && !t0.tv_nsec) { t0 = t; f0 = g_frame; return; }
    double dt = (double)(t.tv_sec - t0.tv_sec) + (double)(t.tv_nsec - t0.tv_nsec) / 1e9;
    if (dt >= 10.0) {
        uint64_t n = g_frame - f0 ? g_frame - f0 : 1;
        double frame_ms = dt * 1000.0 / (double)n, draw_ms = (double)g_prof_draw_ns / 1e6 / (double)n, swap_ms = (double)g_prof_swap_ns / 1e6 / (double)n;
        H2_INFO(H2_LOG_GRAPHICS, "frame rate: %.1f fps over %.1f s (%llu frames) | per frame: %.1f ms = game %.1f + GL calls %.1f + swap %.1f | %llu draws, %llu vertices | GL split: state+uniforms %.1f, uploads %.1f, draw calls %.1f ms",
                (double)(g_frame - f0) / dt, dt, (unsigned long long)(g_frame - f0), frame_ms, frame_ms - draw_ms - swap_ms, draw_ms, swap_ms,
                (unsigned long long)(g_prof_draws / n), (unsigned long long)(g_prof_verts / n), (double)g_prof_state_ns / 1e6 / (double)n, (double)g_prof_upload_ns / 1e6 / (double)n, (double)g_prof_drawcall_ns / 1e6 / (double)n);
        g_prof_state_ns = g_prof_upload_ns = g_prof_drawcall_ns = 0;
        g_prof_draw_ns = g_prof_swap_ns = g_prof_draws = g_prof_verts = 0;
        t0 = t; f0 = g_frame;
    }
}

static void gb_present(void)
{
    g_frame++;
    report_fps();
    if (g_use_fbo) post_pass();
    /* capture the first frame at or after the requested one that actually drew something (most frames are bare clears) */
    if (g_cap_path[0] && g_frame >= g_cap_frame && g_draws_this_frame > 0) { write_ppm(g_cap_path); g_cap_path[0] = 0; }
    g_probe_x = g_small_x; g_probe_y = g_small_y; g_small_x = g_small_y = -1;
    g_draws_this_frame = 0;
    g_present_error = 0;
    {   /* Tile-based GPUs (Mali, Adreno, PowerVR) need not write depth/stencil back to memory: say so before the swap. */
        const GLenum discard[2] = { GL_DEPTH, GL_STENCIL };
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, discard);
    }
    uint64_t ts = now_ns();
    int swapped = eglSwapBuffers(g_dpy, g_surf);
    g_prof_swap_ns += now_ns() - ts;
    if (!swapped) {
        g_present_error = eglGetError();
        H2_ERROR(H2_LOG_GRAPHICS, "eglSwapBuffers failed: 0x%X", g_present_error);
    }
    if (g_use_fbo) glBindFramebuffer(GL_FRAMEBUFFER, g_scene_fbo);
}
static void gb_flush(void) { glFlush(); }

static void gb_clear(uint32_t mask, const float color[4], double depth, int stencil, const H2GLState *s)
{
    apply_fixed_state(s);                                   /* scissor and depth mask affect clears */
    GLbitfield m = 0;
    if (mask & 0x4000) { glClearColor(color[0], color[1], color[2], color[3]); glColorMask(1, 1, 1, 1); m |= GL_COLOR_BUFFER_BIT; }
    if (mask & 0x0100) { glClearDepthf((float)depth); m |= GL_DEPTH_BUFFER_BIT; }
    if (mask & 0x0400) { glClearStencil(stencil); m |= GL_STENCIL_BUFFER_BIT; }
    if (m) glClear(m);
}

static void gb_draw_impl(const H2GLState *s, H2GLPrim prim, const H2GLVertex *v, unsigned nverts, const uint32_t *idx, unsigned nidx);
static void gb_draw(const H2GLState *s, H2GLPrim prim, const H2GLVertex *v, unsigned nverts, const uint32_t *idx, unsigned nidx)
{
    uint64_t t = now_ns();
    gb_draw_impl(s, prim, v, nverts, idx, nidx);
    g_prof_draw_ns += now_ns() - t; g_prof_draws++; g_prof_verts += nverts;
}
#define H2_POOL 4096u
static GLuint g_pool_vb[H2_POOL], g_pool_ib[H2_POOL];
static uint32_t g_pool_vcap[H2_POOL], g_pool_icap[H2_POOL];
static unsigned g_pool_next;
static void gb_draw_impl(const H2GLState *s, H2GLPrim prim, const H2GLVertex *v, unsigned nverts, const uint32_t *idx, unsigned nidx)
{
    g_draws_this_frame++;
    uint64_t t0 = now_ns();
    if (nverts <= 8) note_small_draw(s, v, nverts);
    apply_fixed_state(s);
    upload_uniforms(s);
    for (int u = 0; u < 2; u++) if (s->tex[u].enabled) bind_unit(u, s->tex[u].bound);
    /* Vertex streaming through a pool of buffers used in rotation. Each buffer is reused only after ~4096 draws
     * (several frames), when the GPU has finished with it, so glBufferSubData neither stalls nor allocates.
     * Measured on the S25 (mission 2, ~600 draws per frame): two glBufferData per draw cost ~45 us (27 ms per frame);
     * client-side arrays were slower; one big ring buffer with glBufferSubData / unsynchronized mapping stalled. */
    uint64_t t1 = now_ns(); g_prof_state_ns += t1 - t0;
    unsigned k = g_pool_next++ % H2_POOL;
    if (!g_pool_vb[k]) { glGenBuffers(1, &g_pool_vb[k]); glGenBuffers(1, &g_pool_ib[k]); }
    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_pool_vb[k]);
    uint32_t vbytes = nverts * (uint32_t)sizeof(H2GLVertex);
    if (vbytes > g_pool_vcap[k]) { uint32_t cap = 4096; while (cap < vbytes) cap <<= 1; glBufferData(GL_ARRAY_BUFFER, cap, 0, GL_DYNAMIC_DRAW); g_pool_vcap[k] = cap; }
    glBufferSubData(GL_ARRAY_BUFFER, 0, vbytes, v);
    const GLsizei stride = sizeof(H2GLVertex);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, stride, (void *)offsetof(H2GLVertex, pos));
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, (void *)offsetof(H2GLVertex, normal));
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, (void *)offsetof(H2GLVertex, color));
    glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, stride, (void *)offsetof(H2GLVertex, tc[0]));
    glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, stride, (void *)offsetof(H2GLVertex, tc[1]));
    if (idx) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_pool_ib[k]);
        uint32_t ibytes = nidx * 4u;
        if (ibytes > g_pool_icap[k]) { uint32_t cap = 2048; while (cap < ibytes) cap <<= 1; glBufferData(GL_ELEMENT_ARRAY_BUFFER, cap, 0, GL_DYNAMIC_DRAW); g_pool_icap[k] = cap; }
        glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0, ibytes, idx);
    }
    uint64_t t2 = now_ns(); g_prof_upload_ns += t2 - t1;
    GLenum mode = prim == H2GL_POINTS ? GL_POINTS : prim == H2GL_LINES ? GL_LINES : GL_TRIANGLES;
    if (idx) glDrawElements(mode, (GLsizei)nidx, GL_UNSIGNED_INT, 0);
    else glDrawArrays(mode, 0, (GLsizei)nverts);
    g_prof_drawcall_ns += now_ns() - t2;
}

static void gb_draw_pixels(const H2GLState *s, int x, int y, int w, int h, const uint8_t *rgba)
{
    /* a textured quad in window coordinates at the raster position; the layer gives it already resolved */
    static int warned;
    (void)s; (void)x; (void)y; (void)w; (void)h; (void)rgba;
    warn_once(&warned, "glDrawPixels");
}

static void gb_set_gamma(const uint16_t ramp[3][256])
{
    memcpy(g_ramp, ramp, sizeof g_ramp); g_ramp_set = 1; g_lut_dirty = 1;
    H2_INFO(H2_LOG_GRAPHICS, "gamma ramp set by the game: R[0,64,128,192,255]=%u,%u,%u,%u,%u  G[128]=%u  B[128]=%u", ramp[0][0], ramp[0][64], ramp[0][128], ramp[0][192], ramp[0][255], ramp[1][128], ramp[2][128]);
}

static int gb_caps(int what)
{
    GLint v = 0;
    switch (what) {
    case H2GL_CAP_MAX_TEXTURE_SIZE: glGetIntegerv(GL_MAX_TEXTURE_SIZE, &v); return v;
    case H2GL_CAP_DEPTH_BITS: return 24;
    case H2GL_CAP_STENCIL_BITS: return 8;
    default: return 0;
    }
}

static void gb_tex_unused(void) { (void)apply_params; (void)gb_tex_unused; }

static const H2GLBackend k_gles3 = {
    "OpenGL ES 3.0 (EGL)", gb_init, gb_shutdown, gb_present, gb_flush, gb_clear, gb_tex_image, gb_tex_subimage, gb_tex_param,
    gb_tex_delete, gb_draw, gb_draw_pixels, gb_read_pixels, gb_set_gamma, gb_caps
};

const H2GLBackend *h2_gl_gles3_backend(void) { return &k_gles3; }

#endif /* __ANDROID__ */
