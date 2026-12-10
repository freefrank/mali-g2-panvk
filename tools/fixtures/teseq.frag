#version 450
// Integer-only pattern for vulkan_teseq: every texel value is exactly reproducible on the CPU.
layout(push_constant) uniform P { int a; int b; int c; int d; int e; } pc;
layout(location = 0) out vec4 o;
void main() {
   ivec2 p = ivec2(gl_FragCoord.xy);
   o = vec4(float((p.x * pc.a + p.y * pc.b + pc.c) & 255), float((p.x ^ p.y ^ pc.d) & 255),
            float(pc.e & 255), 255.0) / 255.0;
}
