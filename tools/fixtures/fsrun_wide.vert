#version 450
#ifndef SLOTS
#define SLOTS 8
#endif

layout(location = 0) in vec4 p;
layout(location = 0) out vec4 values[SLOTS];

void main()
{
    gl_Position = p;
    vec4 x = p.xyzx;
    for (int i = 0; i < SLOTS; i++) {
        x = fract(x.wxyz * vec4(.782, .693, .76, .95) +
                  x.yzwx * vec4(.49, .38, .43, .23) + float(i) * .011);
        values[i] = x;
    }
}
