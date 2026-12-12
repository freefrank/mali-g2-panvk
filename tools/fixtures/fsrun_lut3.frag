#version 450

// For vulkan_fsrun: three-input logic written as sums of products, the way shaders
// translated from Switch code carry it. PAN_G2_LUT3 rebuilds each from its truth table; the
// image must not change with the switch, the instruction count must.
layout(location = 0) out vec4 color;

void main()
{
   ivec2 p = ivec2(gl_FragCoord.xy);
   uint a = uint(p.x) * 2654435761u;
   uint b = uint(p.y) * 2246822519u + 12345u;
   uint c = (a ^ (b >> 3)) * 3266489917u;

   // a | b | c
   uint f1 = (c & ~a & ~b) | (~c & ~a & b) | (~a & b & c) | (a & ~b & ~c) | (a & ~b & c) |
             (a & b & ~c) | (a & b & c);
   // majority
   uint f2 = (a & b & ~c) | (a & ~b & c) | (~a & b & c) | (a & b & c);
   // a ^ b ^ c
   uint f3 = (a & ~b & ~c) | (~a & b & ~c) | (~a & ~b & c) | (a & b & c);
   // one input is a masked value
   uint m = a & 0xfcu;
   uint f4 = (m & ~b & ~c) | (m & b & ~c) | (~m & b & c) | (m & b & c);
   // a constant among the inputs
   uint f5 = (c & 0xfcu) | (~c & b) | (b & c);
   // b ? a : c, with a not on the selector
   uint f6 = (a & b & c) | (a & b & ~c) | (~a & ~b & c) | (a & ~b & c);

   uint h = f1 ^ (f2 * 3u) ^ (f3 * 5u) ^ (f4 * 7u) ^ (f5 * 11u) ^ (f6 * 13u);
   color = vec4(float(h & 0xffu), float((h >> 8) & 0xffu), float((h >> 16) & 0xffu),
                float(h >> 24)) * (1.0 / 255.0);
}
