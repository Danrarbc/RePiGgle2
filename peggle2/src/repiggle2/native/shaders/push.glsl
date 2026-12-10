// Push constants shared by every RePiGgle2 shader (160 bytes, under the
// 256-byte limit of the Pi 4's V3DV driver).
layout(push_constant) uniform Push {
  vec4 vs_c[4];   // vertex shader constants c0..c3 (the 4x4 transform)
  vec4 misc;      // xy: half-pixel offset in NDC (multiplied by w); zw: viewport size
  vec4 ps_c[5];   // pixel shader constants c0..c4 (video colour matrix)
} pc;
