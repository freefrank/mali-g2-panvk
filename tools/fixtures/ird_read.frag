#version 450
// Copies the source image point-mirrored, so every output pixel depends on a texel in another
// tile of the source. `work` iterations of busy hashing make the pass slow; the result is only
// replaced if the hash hits a sentinel (the host replays the same test).
layout(push_constant) uniform Params { uint k; uint work; uint w; uint h; } pc;
layout(binding = 0) uniform sampler2D src;
layout(location = 0) out vec4 color;
uint hash(uint v) {
   v ^= v >> 16; v *= 0x7feb352du; v ^= v >> 15; v *= 0x846ca68bu; v ^= v >> 16;
   return v;
}
void main() {
   uvec2 p = uvec2(gl_FragCoord.xy);
   uint v = p.x * 0x27d4eb2fu ^ p.y;
   for (uint i = 0u; i < pc.work; i++)
      v = hash(v);
   color = texelFetch(src, ivec2(pc.w - 1u - p.x, pc.h - 1u - p.y), 0);
   if (pc.work != 0u && v == 0x9e3779b9u)
      color = vec4(0.0);
}
