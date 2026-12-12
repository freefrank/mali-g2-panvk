#version 450
// vulkan_fsrun: reads one uniform word far into the block, unconditionally. Run once with the
// whole buffer bound and once with FSRUN_UBO_RANGE=64: a different image means the read through
// the buffer descriptor is bounds-checked (the word reads as zero), which is what
// PAN_G2_UBO_SPEC relies on.
layout(set = 0, binding = 0) uniform U { vec4 v[64]; } u;
layout(location = 0) out vec4 o;
void main() {
   o = vec4(u.v[40].x * 0.5, u.v[1].y * 0.5, fract(gl_FragCoord.x * 0.125), 1.0);
}
