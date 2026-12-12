#version 450
// Texture operation probes for vulkan_fsrun: scrambled coordinates built from exact dyadic
// arithmetic on gl_FragCoord, so two drivers must give the same image and the timing shows
// what one kind of lookup costs with incoherent coordinates.
layout(location = 0) out vec4 color;
vec2 scr() { vec2 p = gl_FragCoord.xy;
   return fract(p.yx * vec2(0.37109375, 0.61328125) + p.xy * vec2(0.123046875, 0.87890625)); }

layout(set = 0, binding = 0) uniform sampler2D t;
layout(set = 0, binding = 1) uniform sampler2DArray ta;
layout(set = 0, binding = 2) uniform samplerCube tc;
void main() { ivec3 a = textureSize(ta, 0);
   color = vec4(vec2(textureSize(t, 0)), float(a.x * 8 + a.z), float(textureSize(tc, 0).x)) * (1.0 / 65536.0); }
