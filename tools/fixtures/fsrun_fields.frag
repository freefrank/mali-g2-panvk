#version 450

layout(location=0) in vec4 a;
layout(location=1) noperspective in vec4 b;
layout(location=2) in vec4 c;
layout(location=3) noperspective in vec4 d;
layout(location=0) out uvec2 color;

void main()
{
    vec4 x = fma(a, b, c * d);
    uvec4 v = uvec4(fma(clamp(x, 0.0, 1.0), vec4(255.0), vec4(0.5)));
    uint packed = v.x + (v.y << 8) + (v.z << 16) + (v.w << 24);

    // The low field exceeds 255. Addition must still propagate its carry.
    uint lo = uint(fma(clamp(x.x, 0.0, 1.0), 255.0, 0.5)) + 256u;
    uint carry = lo + ((uint(gl_FragCoord.x) | 1u) << 8);
    color = uvec2(packed, carry);
}
