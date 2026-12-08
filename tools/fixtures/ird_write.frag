#version 450
// Writes hash(x, y, k), iterated `work` times so a pass can be made slow.
layout(push_constant) uniform Params { uint k; uint work; uint w; uint h; } pc;
layout(location = 0) out vec4 color;
uint hash(uint v) {
   v ^= v >> 16; v *= 0x7feb352du; v ^= v >> 15; v *= 0x846ca68bu; v ^= v >> 16;
   return v;
}
void main() {
   uvec2 p = uvec2(gl_FragCoord.xy);
   uint v = hash(p.x * 0x9e3779b1u ^ p.y * 0x85ebca77u ^ pc.k * 0xc2b2ae3du);
   for (uint i = 0u; i < pc.work; i++)
      v = hash(v);
   color = unpackUnorm4x8(v);
}
