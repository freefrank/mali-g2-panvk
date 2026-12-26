#version 450
layout(push_constant) uniform P { uint a; uint b; uint c; uint d; uint e; } pc;
layout(location = 0) out uvec2 o;
void main() {
   uvec2 p = uvec2(gl_FragCoord.xy);
   o = uvec2((p.x * pc.a + p.y * pc.b + pc.c) * 0x9e3779b1u,
             ((p.x + pc.d) ^ (p.y * 65537u + pc.e)) * 0x85ebca6bu);
}
