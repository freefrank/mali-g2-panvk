#version 450
// fsrun_slow.frag with a discard on a few percent of the fragments, decided at the end.
layout(location = 0) out vec4 o;
void main() {
   float acc = gl_FragCoord.x * 0.001 + gl_FragCoord.y * 0.002;
   for (int i = 0; i < 48; i++)
      acc = fract(acc * 1.37 + 0.11);
   o = vec4(acc, fract(acc * 3.0), 0.25, 1.0);
   if (acc < 0.03)
      discard;
}
