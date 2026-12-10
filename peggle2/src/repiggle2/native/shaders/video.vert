#version 450
// Game vertex shader D5E12A97: float3 position passed straight through, float2
// UV. The video player sends screen-space positions in pixels (D3D9-style,
// -0.5 .. 1279.5), which the hardware takes as window coordinates. Convert
// them to clip space for the current viewport: misc.zw = viewport size,
// misc.xy = the half-pixel shift (1/W, -1/H) or zero.
#extension GL_GOOGLE_include_directive : require
#include "push.glsl"
layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec2 in_uv;
layout(location = 1) out vec2 out_uv;
void main() {
  vec2 ndc = vec2(in_pos.x * 2.0 / pc.misc.z - 1.0, 1.0 - in_pos.y * 2.0 / pc.misc.w);
  gl_Position = vec4(ndc + pc.misc.xy, 0.0, 1.0);
  out_uv = in_uv;
}
