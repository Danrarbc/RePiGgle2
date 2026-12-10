#version 450
// Game pixel shader F6F47235 (video). With a = tf0, b = tf1, d = tf2 (one
// channel each), the disassembly's swizzle chain reduces to
//   rgb = (a*c4 + b*c1 + d*c2 + c3) * c0.rgb,  alpha = c0.a.
#extension GL_GOOGLE_include_directive : require
#include "push.glsl"
layout(set = 0, binding = 0) uniform sampler2D tex0;
layout(set = 0, binding = 1) uniform sampler2D tex1;
layout(set = 0, binding = 2) uniform sampler2D tex2;
layout(location = 1) in vec2 in_uv;
layout(location = 0) out vec4 out_color;
void main() {
  float a = texture(tex0, in_uv).r;
  float b = texture(tex1, in_uv).r;
  float d = texture(tex2, in_uv).r;
  vec3 rgb = a * pc.ps_c[4].xyz + b * pc.ps_c[1].xyz + d * pc.ps_c[2].xyz + pc.ps_c[3].xyz;
  out_color = vec4(rgb * pc.ps_c[0].xyz, pc.ps_c[0].w);
}
