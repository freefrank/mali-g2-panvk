#version 450
// Fetches the texture for every pixel but writes a value that is constant over
// 64x64 pixels, to time texture reads with compressible output.
layout(binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 color;
void main() {
   color = texelFetch(tex, ivec2(gl_FragCoord.xy) & ~63, 0);
}
