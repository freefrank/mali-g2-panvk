#version 450

// min(min(a, b), c) and max(max(a, b), c) in every association, five-value chains, and a NaN
// in each position. For vulkan_fsrun: the image hash must be the same with and without
// PAN_G2_ISEL bit 17, which turns each pair into one three-source instruction on v15
// (bit 18 swaps the two opcodes: the hash must then differ). A NaN result is written as one
// fixed pattern, so only which operand comes out is compared.
layout(location = 0) out vec4 color;

uint bits(float v)
{
   return isnan(v) ? 0x7fc00000u : floatBitsToUint(v);
}

void main()
{
   vec2 p = gl_FragCoord.xy;
   float a = (p.x - 31.7) * 0.37 + (p.y - 17.3) * 0.011;
   float b = (p.y - 23.4) * 0.21;
   float c = (40.2 - p.y) * 0.17 + p.x * 0.003;
   float d = (p.x - p.y) * 0.05;
   float e = 3.0 - (p.x + p.y) * 0.02;
   float nan = sqrt(-1.0 - fract(p.x * 0.5));             // a NaN made at run time
   int sel = (int(p.x) + 3 * int(p.y)) % 7;

   float na = sel == 1 ? nan : a;
   float nb = sel == 2 ? nan : b;
   float nc = sel == 3 ? nan : c;

   float r0 = min(min(a, b), c);
   float r1 = max(max(a, b), c);
   float r2 = min(a, min(b, c));
   float r3 = max(a, max(b, c));
   float r4 = min(min(min(min(a, b), c), d), e);
   float r5 = max(max(max(max(a, b), c), d), e);
   float r6 = min(min(na, nb), nc);
   float r7 = max(max(na, nb), nc);
   float r8 = min(min(-a, abs(b)), 0.25);
   float r9 = max(max(a, -0.5), abs(c));
   float r10 = min(min(sel == 4 ? nan : a, sel == 4 ? nan : b), c);  // two NaNs
   float r11 = max(max(a, sel == 5 ? nan : b), sel == 5 ? nan : c);

   uint acc = bits(r0);
   acc = (acc << 5 | acc >> 27) ^ bits(r1);
   acc = (acc << 5 | acc >> 27) ^ bits(r2);
   acc = (acc << 5 | acc >> 27) ^ bits(r3);
   acc = (acc << 5 | acc >> 27) ^ bits(r4);
   acc = (acc << 5 | acc >> 27) ^ bits(r5);
   acc = (acc << 5 | acc >> 27) ^ bits(r6);
   acc = (acc << 5 | acc >> 27) ^ bits(r7);
   acc = (acc << 5 | acc >> 27) ^ bits(r8);
   acc = (acc << 5 | acc >> 27) ^ bits(r9);
   acc = (acc << 5 | acc >> 27) ^ bits(r10);
   acc = (acc << 5 | acc >> 27) ^ bits(r11);
   color = vec4(acc & 0xffu, (acc >> 8) & 0xffu, (acc >> 16) & 0xffu, acc >> 24) / 255.0;
}
