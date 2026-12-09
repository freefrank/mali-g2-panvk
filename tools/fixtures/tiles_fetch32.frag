#version 450
// 32 texelFetch taps around the pixel, like Lost Odyssey's post-processing shaders
// (TEX_FETCH, the texture "direct path"). Compare with tiles_samp32.frag (same taps through a
// nearest sampler, TEX_SINGLE).
layout(binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 color;
void main() {
   ivec2 p = ivec2(gl_FragCoord.xy), size = textureSize(tex, 0) - 1;
   vec4 sum = vec4(0);
   for (int i = 0; i < 32; i++) {
      ivec2 o = ivec2((i * 7) % 9 - 4, (i * 5) % 9 - 4);
      sum += texelFetch(tex, clamp(p + o, ivec2(0), size), 0);
   }
   color = sum * (1.0 / 32.0);
}
