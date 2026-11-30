#version 310 es
precision highp float;
in vec4 v_col; in vec4 v_tc0; in vec4 v_tc1; in float v_eyez;
uniform sampler2D u_tex0, u_tex1; uniform int u_texon0, u_texon1, u_env0, u_env1;
uniform int u_fog, u_fogmode; uniform float u_fdens, u_fstart, u_fend; uniform vec4 u_fogcol;
uniform int u_atest, u_afunc; uniform float u_aref;
out vec4 o_col;
vec4 env(vec4 c, vec4 t, int mode) {
  if (mode == 0x1E01) return t;
  if (mode == 0x0104) return vec4(c.rgb + t.rgb, c.a * t.a);
  if (mode == 0x2101) return vec4(mix(c.rgb, t.rgb, t.a), c.a);
  return c * t; }
vec2 st(vec4 v) { return v.w != 0.0 && v.w != 1.0 ? v.xy / v.w : v.xy; }
void main() {
  vec4 c = v_col;
  if (u_texon0 != 0) c = env(c, texture(u_tex0, st(v_tc0)), u_env0);
  if (u_texon1 != 0) c = env(c, texture(u_tex1, st(v_tc1)), u_env1);
  if (u_atest != 0) {
    bool ok = true;
    if (u_afunc == 0x200) ok = false; else if (u_afunc == 0x201) ok = c.a < u_aref; else if (u_afunc == 0x202) ok = c.a == u_aref;
    else if (u_afunc == 0x203) ok = c.a <= u_aref; else if (u_afunc == 0x204) ok = c.a > u_aref; else if (u_afunc == 0x205) ok = c.a != u_aref;
    else if (u_afunc == 0x206) ok = c.a >= u_aref;
    if (!ok) discard; }
  if (u_fog != 0) {
    float f;
    if (u_fogmode == 0x2601) f = (u_fend - v_eyez) / max(u_fend - u_fstart, 1e-6);
    else if (u_fogmode == 0x800) f = exp(-u_fdens * v_eyez);
    else f = exp(-(u_fdens * v_eyez) * (u_fdens * v_eyez));
    c.rgb = mix(u_fogcol.rgb, c.rgb, clamp(f, 0.0, 1.0)); }
  o_col = c;
}
