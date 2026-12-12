#version 450
// Texture operation probes for vulkan_fsrun: scrambled coordinates built from exact dyadic
// arithmetic on gl_FragCoord, so two drivers must give the same image and the timing shows
// what one kind of lookup costs with incoherent coordinates.
layout(location = 0) out vec4 color;
vec2 scr() { vec2 p = gl_FragCoord.xy;
   return fract(p.yx * vec2(0.37109375, 0.61328125) + p.xy * vec2(0.123046875, 0.87890625)); }

layout(set = 0, binding = 3) uniform sampler2DArrayShadow t;
void main() { float s = texture(t, vec4(scr(), float(int(gl_FragCoord.x) & 3), fract(gl_FragCoord.y * 0.03125)));
   color = vec4(s, s * 0.5, 0.25, 1.0); }
