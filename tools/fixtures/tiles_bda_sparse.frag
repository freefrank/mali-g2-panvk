#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Block {
   vec4 value;
};
layout(push_constant) uniform PC { layout(offset = 8) uint64_t base; } pc;
layout(binding = 2) uniform sampler2D tex;
layout(location = 0) out vec4 color;

// vulkan_tiles with MALI_G2_TILES_UBO_FILL sets word i to 1000 + i after the tint.
#define CHECK_BLOCK(i) max_error = max(max_error, abs(                         \
   Block(pc.base + uint64_t(32 * (i))).value -                                 \
   (vec4(1000, 1001, 1002, 1003) + float(8 * (i)))))

void main()
{
   vec4 c = texelFetch(tex, ivec2(gl_FragCoord.xy), 0);
   vec4 max_error = vec4(0);
   CHECK_BLOCK(1);
   CHECK_BLOCK(2);
   CHECK_BLOCK(3);
   CHECK_BLOCK(4);
   CHECK_BLOCK(5);
   CHECK_BLOCK(6);
   CHECK_BLOCK(7);
   CHECK_BLOCK(8);
   CHECK_BLOCK(9);
   CHECK_BLOCK(10);
   CHECK_BLOCK(11);
   CHECK_BLOCK(12);
   color = any(greaterThan(max_error, vec4(0))) ? vec4(1, 0, 1, 1) : c;
}
