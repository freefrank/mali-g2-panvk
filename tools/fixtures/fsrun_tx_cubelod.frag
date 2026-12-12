#version 450
// Texture operation probes for vulkan_fsrun: scrambled coordinates built from exact dyadic
// arithmetic on gl_FragCoord, so two drivers must give the same image and the timing shows
// what one kind of lookup costs with incoherent coordinates.
layout(location = 0) out vec4 color;
vec2 scr() { vec2 p = gl_FragCoord.xy;
   return fract(p.yx * vec2(0.37109375, 0.61328125) + p.xy * vec2(0.123046875, 0.87890625)); }

layout(set = 0, binding = 2) uniform samplerCube t;
void main() { vec2 u = scr(); color = textureLod(t, vec3(u * 2.0 - 1.0, fract(gl_FragCoord.x * 0.0625) * 2.0 - 1.0), 0.0); }
