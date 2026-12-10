#version 450
// Reads the 16 varyings of fsrun_vsflow.vert with a different weight each, so a missing or
// swapped varying store changes the image; alpha carries the interpolated depth.
layout(location = 0) in vec4 v[16];
layout(location = 0) out vec4 o;
void main() {
   vec3 s = vec3(0.0);
   for (int i = 0; i < 16; i++)
      s += v[i].xyz * (0.015625 * float(i + 1)) + v[i].www * (0.001953125 * float(16 - i));
   o = vec4(s * 0.1, gl_FragCoord.z);
}
