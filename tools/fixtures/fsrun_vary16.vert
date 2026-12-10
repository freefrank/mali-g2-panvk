#version 450
// Full-screen triangle with a vec4 at each of locations 0-15, for vulkan_fsrun (FSRUN_VS) when
// the fragment shader under test reads varyings. The values differ per location and vary
// across the screen, so no input is constant.
layout(location = 0) out vec4 v[16];
void main() {
   vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
   gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
   for (int i = 0; i < 16; i++)
      v[i] = vec4(p.x, p.y, 0.25 + 0.03125 * float(i), 1.0) * (0.5 + 0.0625 * float(i));
}
