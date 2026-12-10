#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

// vulkan_bdawrite: v0 (offset 0) and v32 (offset 32) are read unconditionally, v16 (offset 16,
// between them) only when pc.flag is set. -DOUTSIDE reads offset 48 in the branch instead, past
// the last byte read unconditionally.
#ifdef OUTSIDE
#define BRANCH_OFFSET 48
#else
#define BRANCH_OFFSET 16
#endif
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Block {
   vec4 value;
};
layout(push_constant) uniform PC { uint64_t base; uint flag; } pc;
layout(location = 0) out vec4 color;

void main()
{
   vec4 v0 = Block(pc.base).value;
   vec4 v32 = Block(pc.base + uint64_t(32)).value;
   vec4 sum = v0 + v32;
   if (pc.flag != 0u)
      sum += Block(pc.base + uint64_t(BRANCH_OFFSET)).value;
   color = sum;
}
