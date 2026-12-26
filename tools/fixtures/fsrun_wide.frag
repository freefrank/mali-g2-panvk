#version 450
#ifndef SLOTS
#define SLOTS 8
#endif

layout(location = 0) in vec4 values[SLOTS];
layout(location = 0) out vec4 c;

void main()
{
    vec4 x = vec4(.13);
    for (int i = 0; i < SLOTS; i++)
        x = fract(x.wxyz * values[i].zwxy + values[i] * .73);
    c = x;
}
