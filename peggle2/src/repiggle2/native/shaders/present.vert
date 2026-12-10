#version 450
// Full-screen triangle for copying the finished frame into the presenter's
// output image.
layout(location = 1) out vec2 out_uv;
void main() {
  vec2 uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
  out_uv = uv;
  gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
