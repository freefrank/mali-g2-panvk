#version 450

#ifdef LAYERS
layout(location = 0) flat in uint layer;
#endif

#ifdef UINT_TARGET
layout(location = 0) out uvec4 color;
#else
layout(location = 0) out vec4 color;
#endif
#ifdef MRT
layout(location = 1) out vec4 second;
layout(location = 2) out vec4 third;
#endif

void main()
{
    uvec2 xy = uvec2(gl_FragCoord.xy);
    uvec4 bits = uvec4(xy, xy.x ^ xy.y, xy.x + xy.y) & 7u;
#ifdef LAYERS
    bits = (bits + layer) & 7u;
#endif
#ifdef UINT_TARGET
    color = bits + uvec4(1000u, 2000u, 3000u, 4000u);
#else
    color = vec4(bits) * 0.125;
#endif
#ifdef MRT
    second = color.yxwz;
    third = color.wzyx;
#endif
}
