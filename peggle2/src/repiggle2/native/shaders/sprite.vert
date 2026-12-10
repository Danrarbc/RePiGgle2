#version 450
// Game vertex shader 847FA695: float4 position at dword 0, 8:8:8:8 colour
// at dword 4 (fetched .zyxw), float2 UV at dwords 6-7. Dword 5 is unused.
// Position = x*c0 + y*c1 + z*c2 + w*c3.
#extension GL_GOOGLE_include_directive : require
#include "push.glsl"
layout(location = 0) in vec4 in_pos;
layout(location = 1) in uint in_color;  // the big-endian ARGB word, byte-swapped to host order
layout(location = 2) in vec2 in_uv;
layout(location = 0) out vec4 out_color;
layout(location = 1) out vec2 out_uv;
void main() {
  vec4 p = in_pos.x * pc.vs_c[0] + in_pos.y * pc.vs_c[1] + in_pos.z * pc.vs_c[2] +
           in_pos.w * pc.vs_c[3];
  p.xy += pc.misc.xy * p.w;
  gl_Position = p;
  out_color = vec4(float((in_color >> 16) & 255u), float((in_color >> 8) & 255u),
                   float(in_color & 255u), float(in_color >> 24)) / 255.0;
  out_uv = in_uv;
}
