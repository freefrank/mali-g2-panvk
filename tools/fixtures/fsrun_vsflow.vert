#version 450
// Full-screen triangle for vulkan_fsrun (FSRUN_VS) whose position, point size and 16 varyings
// come out of control flow the compiler cannot flatten: loops whose trip count depends on the
// vertex. In the unified IDVS shader the output stores then sit in a later block than the first
// one of each copy (PAN_G2_IDVS_SPEC). Pair with fsrun_vsflow.frag, which weights every
// varying differently and also writes the interpolated depth.
layout(location = 0) out vec4 v[16];
void main() {
   vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
   float acc = 0.0;
   vec4 w = vec4(p, 0.5, 1.0);
   int n = 3 + gl_VertexIndex * 2;
   for (int i = 0; i < n; i++) {
      acc += fract(float(i) * 0.37 + p.x * 0.25 + p.y * 0.125);
      w = w.yzwx * 0.75 + vec4(acc * 0.0625);
   }
   // Only the position uses this loop.
   float z = 0.0;
   for (int i = 0; i < n + 1; i++)
      z = fract(z * 0.5 + 0.21 + 0.05 * float(i));
   // Only the varyings use this one.
   vec4 u = vec4(0.125);
   for (int i = 0; i < 7 - n / 2; i++)
      u = u.wxyz * 0.5 + vec4(0.1, 0.2, 0.3, 0.4) * float(i + 1) * 0.125;
   gl_Position = vec4(p * 2.0 - 1.0, 0.125 + 0.5 * z, 1.0);
   gl_PointSize = 1.0 + acc * 0.125;
   for (int i = 0; i < 16; i++) {
      if ((i & 1) == 0)
         v[i] = w * (0.5 + 0.0625 * float(i)) + u;
      else
         v[i] = vec4(p.x, p.y, acc * 0.125, 1.0) * (0.25 + 0.03125 * float(i)) + u.yxwz;
   }
}
