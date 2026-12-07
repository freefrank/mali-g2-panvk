#version 450
// Writes per-pixel hash noise without any texture access, to time AFBC writes of
// incompressible content.
layout(location = 0) out vec4 color;
void main() {
   uvec2 p = uvec2(gl_FragCoord.xy);
   uint h = p.x * 0x9e3779b1u ^ p.y * 0x85ebca77u;
   h ^= h >> 15; h *= 0x2c1b3c6du; h ^= h >> 12;
   color = unpackUnorm4x8(h);
}
