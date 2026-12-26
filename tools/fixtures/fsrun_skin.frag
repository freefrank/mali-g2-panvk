#version 450
layout(set=0,binding=7,std140) uniform A {vec4 a[16];} x;
layout(set=0,binding=4,std140) uniform B {vec4 b[16];} y;
layout(set=0,binding=5,std140) uniform Bones {vec4 v[4096];} bones;
layout(location=0) out vec4 c;
void main(){c=vec4(gl_FragCoord.z,0.5,1,1);}
