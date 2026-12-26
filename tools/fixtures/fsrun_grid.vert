#version 450
#extension GL_GOOGLE_include_directive : require
#include "fsrun_grid.glsl"

layout(location = 0) out vec2 uv;
layout(location = 1) flat out uint layer;

void main()
{
    gl_Position = vec4(gridPosition(uv, layer), 1.0);
}
