#version 450
layout(location=0) flat in uint layer;
layout(location=0) out vec4 color;
#ifdef MRT
layout(location=1) out vec4 other;
#endif
void main() {
    uvec2 p = uvec2(gl_FragCoord.xy);
    uint i = (p.x + 256u*p.y + layer*7919u) & 65535u;
    vec3 rgb = vec3(i, (i * 17u) & 65535u, (i * 3511u) & 65535u) / 65535.0;
    float a = float((i + 7u) & 255u) / 255.0;
#ifdef DYNAMIC
    color = vec4(rgb, a);
#elif defined(HALF)
    color = vec4(rgb, 0.5);
#else
    color = vec4(rgb, 1);
#endif
#ifdef MRT
    other = vec4(rgb.bgr, a);
#endif
}
