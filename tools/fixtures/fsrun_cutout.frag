#version 450

layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform sampler2D tex;

void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 v = texelFetch(tex, p & 255, 0);
#if CASE == 0
    if (v.x < 0.5)
        discard;
#elif CASE == 1
    if (((p.x ^ p.y) & 1) == 0)
        discard;
#elif CASE == 2
    if ((p.x & 3) != 0) {
        if (v.z >= 0.75)
            discard;
    } else if (v.y < 0.25) {
        discard;
    }
#elif CASE == 3
    if (v.x < 0.25)
        discard;
    if (v.y > 0.75)
        discard;
#elif CASE == 4
    float f = (p.x & 1) == 0 ? uintBitsToFloat(0x7fc00001u) : v.x;
    if (f < 0.5)
        discard;
#elif CASE == 5
    if (v.x < 0.5)
        discard;
    color = vec4(dFdxFine(gl_FragCoord.x), dFdyFine(gl_FragCoord.y), v.z, 1.0);
    return;
#endif
    color = v;
}
