#version 450
// vulkan_fsrun: single uniform reads guarded by per-fragment conditions, the shape console
// shaders have (PAN_G2_UBO_SPEC). The last one reads a word that is out of range when the run
// uses FSRUN_UBO_RANGE=64. The image must not depend on the switch.
layout(set = 0, binding = 0) uniform U { vec4 v[64]; } u;
layout(location = 0) out vec4 o;
void main() {
   vec2 p = gl_FragCoord.xy;
   float a = 1.0, b = 1.0, c = 1.0, d = 1.0;
   if (fract(p.x * 0.37) > 0.5) a = u.v[3].x;
   if (fract(p.y * 0.41) > 0.5) b = u.v[3].x;
   if (fract((p.x + p.y) * 0.13) > 0.5) c = u.v[3].y;
   if (fract(p.x * 0.07) > 0.25) d = u.v[40].x;
   o = vec4(a, b, c, d) * 0.5;
}
