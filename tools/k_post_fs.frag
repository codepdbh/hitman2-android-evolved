#version 310 es
precision highp float;
in vec2 v_uv; uniform sampler2D u_scene, u_lut; out vec4 o;
void main() {
  vec3 c = clamp(texture(u_scene, v_uv).rgb, 0.0, 1.0) * (255.0 / 256.0) + (0.5 / 256.0);
  o = vec4(texture(u_lut, vec2(c.r, 0.5)).r, texture(u_lut, vec2(c.g, 0.5)).g, texture(u_lut, vec2(c.b, 0.5)).b, 1.0);
}
