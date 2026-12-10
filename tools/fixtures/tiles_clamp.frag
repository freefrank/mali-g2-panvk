#version 450

// min(max(x, lo), hi) over values on both sides of the bounds, with the bounds in order,
// swapped and equal, and with a NaN as the value, the lower or the upper bound. For
// vulkan_tiles with MALI_G2_TILES_DUMP_RENDER: the image must be the same with and without
// PAN_G2_ISEL bit 8, which turns each of these into one FCLAMP on v15. A NaN result is
// written as one fixed pattern, so only which operand comes out is compared.
layout(binding = 2) uniform sampler2D tex;
layout(location = 0) out vec4 color;

uint bits(float v)
{
   return isnan(v) ? 0x7fc00000u : floatBitsToUint(v);
}

void main()
{
   vec2 p = gl_FragCoord.xy;
   float x = (p.x - 31.7) * 0.37 + (p.y - 17.3) * 0.011;
   float lo = (p.y - 23.4) * 0.21;
   float hi = (40.2 - p.y) * 0.17 + p.x * 0.003;
   float nan = sqrt(-1.0 - fract(p.x * 0.5));             // a NaN made at run time
   bool odd = (int(p.x) & 1) != 0;
   bool third = int(p.y) % 3 == 0;

   float a = min(max(x, -1.0), 1.5);                      // constant bounds
   float b = min(max(x, lo), hi);                         // per-pixel bounds, lo > hi lower down
   float c = min(max(odd ? nan : x, lo), 2.0);            // NaN value
   float d = min(max(x, third ? nan : lo), hi);           // NaN lower bound
   float e = min(max(x, lo), (odd && third) ? nan : hi);  // NaN upper bound
   float f = min(max(-x, lo), abs(hi));                   // negated and absolute sources
   float g = min(max(x, lo), lo);                         // equal bounds

   uint acc = bits(a);
   acc = (acc << 5 | acc >> 27) ^ bits(b);
   acc = (acc << 5 | acc >> 27) ^ bits(c);
   acc = (acc << 5 | acc >> 27) ^ bits(d);
   acc = (acc << 5 | acc >> 27) ^ bits(e);
   acc = (acc << 5 | acc >> 27) ^ bits(f);
   acc = (acc << 5 | acc >> 27) ^ bits(g);
   color = vec4(uvec4(acc, acc >> 8, acc >> 16, acc >> 24) & 0xffu) / 255.0;
}
