#version 450
// Opaque full-screen shader with a fixed amount of arithmetic and no inputs, for overdraw
// tests (FSRUN_DRAWS): how many of the hidden layers' fragments still run.
layout(location = 0) out vec4 o;
void main() {
   float acc = gl_FragCoord.x * 0.001 + gl_FragCoord.y * 0.002;
   for (int i = 0; i < 48; i++)
      acc = fract(acc * 1.37 + 0.11);
   o = vec4(acc, fract(acc * 3.0), 0.25, 1.0);
}
