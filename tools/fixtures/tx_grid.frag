#version 450

// vulkan_fsrun obtains the shared descriptor layout from this module.
layout(binding = 0) uniform sampler2D t0;
layout(binding = 1) uniform sampler2D t1;
layout(binding = 2) uniform sampler2D t2;
layout(binding = 3) uniform sampler2D t3;
layout(location = 0) in vec4 channels;
layout(location = 0) out vec4 color;

void main()
{
   color = channels;
}
