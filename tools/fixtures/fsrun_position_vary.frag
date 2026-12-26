#version 450
layout(set=0,binding=7,std140) uniform A {vec4 a[16];} x;
layout(set=0,binding=4,std140) uniform B {vec4 b[16];} y;
layout(location=0) in vec4 uv;
#ifdef LIT
layout(location=1) in vec4 p;
layout(location=3) in vec4 n;
layout(location=4) in vec4 q;
#endif
layout(location=0) out vec4 c;
void main()
{
    c = vec4(uv.xy, gl_FragCoord.z, 1.0);
#ifdef LIT
    c = fract(c + 0.31 * vec4(p.xyz, n.x) + 0.27 * vec4(n.yz, q.xy) + 0.23 * q.w);
#endif
}
