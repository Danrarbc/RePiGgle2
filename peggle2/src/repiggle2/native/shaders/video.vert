#version 450
// Game vertex shader D5E12A97: float3 position passed through, float2 UV.
#extension GL_GOOGLE_include_directive : require
#include "push.glsl"
layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec2 in_uv;
layout(location = 1) out vec2 out_uv;
void main() {
  vec4 p = vec4(in_pos, 1.0);
  p.xy += pc.misc.xy;
  gl_Position = p;
  out_uv = in_uv;
}
