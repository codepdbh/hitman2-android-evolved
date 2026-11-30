#version 310 es
invariant gl_Position;
layout(location=0) in vec4 a_pos; layout(location=1) in vec3 a_nrm; layout(location=2) in vec4 a_col;
layout(location=3) in vec4 a_tc0; layout(location=4) in vec4 a_tc1;
uniform mat4 u_mv, u_proj, u_texm0, u_texm1; uniform mat3 u_nmat;
uniform int u_lighting, u_normalize, u_cm, u_cm_mode;
uniform vec4 u_lmodel;
uniform vec4 u_mat_amb, u_mat_dif, u_mat_spec, u_mat_emi; uniform float u_mat_shin;
uniform int u_l_on[8]; uniform vec4 u_l_amb[8], u_l_dif[8], u_l_spec[8], u_l_pos[8], u_l_sp[8]; uniform vec3 u_l_sdir[8], u_l_att[8];
uniform ivec4 u_tg0, u_tg1;   /* texgen mode per S,T,R,Q: 0 off, 1 object, 2 eye, 3 sphere */
out vec4 v_col; out vec4 v_tc0; out vec4 v_tc1; out float v_eyez;
/* NaN guards: pow(0,0) and normalize(0) are undefined in GLSL and come out as NaN on some GPUs (Adreno), which
 * paints a whole vertex black. Fixed-function GL never produces NaN there, so neither may this shader. */
vec3 snorm(vec3 v) { float l = dot(v, v); return l > 1e-24 ? v * inversesqrt(l) : v; }
float spow(float x, float e) { return e <= 0.0 ? 1.0 : (x <= 0.0 ? 0.0 : pow(x, e)); }
vec4 texgen(vec4 tc, ivec4 tg, vec4 obj, vec4 eye, vec3 en) {
  if (tg.x == 3 || tg.y == 3) {
    vec3 u = snorm(eye.xyz); vec3 r = reflect(u, en); float m = 2.0 * sqrt(r.x*r.x + r.y*r.y + (r.z+1.0)*(r.z+1.0));
    tc.xy = r.xy / m + 0.5; return tc; }
  if (tg.x == 1) tc.x = obj.x; else if (tg.x == 2) tc.x = eye.x;
  if (tg.y == 1) tc.y = obj.y; else if (tg.y == 2) tc.y = eye.y;
  if (tg.z == 1) tc.z = obj.z; else if (tg.z == 2) tc.z = eye.z;
  if (tg.w == 1) tc.w = obj.w; else if (tg.w == 2) tc.w = eye.w;
  return tc; }
void main() {
  vec4 eye = u_mv * a_pos; gl_Position = u_proj * eye; v_eyez = abs(eye.z);
  vec3 n = u_nmat * a_nrm; if (u_normalize != 0) n = snorm(n);
  vec4 col = a_col;
  if (u_lighting != 0) {
    vec4 amb = u_mat_amb, dif = u_mat_dif, spe = u_mat_spec, emi = u_mat_emi;
    if (u_cm != 0) { if (u_cm_mode == 0x1200) amb = a_col; else if (u_cm_mode == 0x1201) dif = a_col; else if (u_cm_mode == 0x1202) spe = a_col;
                     else if (u_cm_mode == 0x1600) emi = a_col; else { amb = a_col; dif = a_col; } }
    vec3 c = emi.rgb + amb.rgb * u_lmodel.rgb;
    for (int i = 0; i < 8; i++) { if (u_l_on[i] == 0) continue;
      vec3 L; float att = 1.0;
      if (u_l_pos[i].w == 0.0) L = snorm(u_l_pos[i].xyz);
      else { vec3 d = u_l_pos[i].xyz - eye.xyz; float dist = max(length(d), 1e-6); L = d / dist;
             att = 1.0 / (u_l_att[i].x + u_l_att[i].y * dist + u_l_att[i].z * dist * dist); }
      float spot = 1.0;
      if (u_l_sp[i].y != 180.0) { float cd = dot(-L, snorm(u_l_sdir[i])); spot = cd >= cos(radians(u_l_sp[i].y)) ? spow(cd, u_l_sp[i].x) : 0.0; }
      float ndl = max(dot(n, L), 0.0);
      vec3 t = u_l_amb[i].rgb * amb.rgb + ndl * u_l_dif[i].rgb * dif.rgb;
      if (ndl > 0.0) t += spow(dot(n, snorm(L + vec3(0.0, 0.0, 1.0))), u_mat_shin) * u_l_spec[i].rgb * spe.rgb;
      c += att * spot * t; }
    col = vec4(clamp(c, 0.0, 1.0), dif.a); }
  v_col = col;
  vec3 en = snorm(n);
  v_tc0 = u_texm0 * texgen(a_tc0, u_tg0, a_pos, eye, en);
  v_tc1 = u_texm1 * texgen(a_tc1, u_tg1, a_pos, eye, en);
}
