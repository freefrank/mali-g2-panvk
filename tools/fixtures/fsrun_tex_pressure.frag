#version 450
#ifndef LIVE
#define LIVE 12
#endif
#ifndef STRIDE
#define STRIDE 3
#endif
#ifndef SECOND
#define SECOND 1
#endif
#ifndef CHANNELS
#define CHANNELS xyzx
#endif
layout(binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 color;

void main()
{
    vec2 uv = gl_FragCoord.xy / 512.0;
    vec4 v[LIVE];
    for (int i = 0; i < LIVE; i++)
        v[i] = textureLod(tex, fract(uv + vec2(i * 0.02734375, i * 0.01171875)), 0.0);
    vec4 r = vec4(0.0);
    for (int i = 0; i < LIVE; i++)
        r = r * 0.625 + v[(i * STRIDE) % LIVE] * v[(i * SECOND + 1) % LIVE].CHANNELS;
    color = r * 0.375;
}
