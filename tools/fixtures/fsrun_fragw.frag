#version 450

// For vulkan_fsrun: products with gl_FragCoord.w and its reciprocal in the orders the
// PAN_G2_FOLD_FRAG_W pass recognises. The full-screen triangle has w = 1, so the image must
// not change with the switch; the instruction count must.
layout(location = 0) out vec4 color;

void main()
{
   vec2 p = gl_FragCoord.xy;
   float w = gl_FragCoord.w;
   float r = 1.0 / w;
   float a = ((p.x * 0.001) * w) * r;
   float b = ((p.y * 0.002) * r) * w;
   float c = ((p.x + p.y) * 0.0005 * w) / w;
   float d = r * (w * (p.x * 0.003 + 0.25));
   color = vec4(a, b, c, d);
}
