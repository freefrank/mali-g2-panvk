#version 450
// tiles_tint.frag plus UBO_N constant-offset vec4 loads from the same uniform buffer. Run with
// MALI_G2_TILES_UBO_SIZE >= 16 * (UBO_N + 1): the extra vec4s are zero, so the expected colours
// do not change, but the compiler cannot drop the loads.
#ifndef UBO_N
#define UBO_N 16
#endif
layout(binding = 2) uniform sampler2D tex;
layout(binding = 1, std140) uniform Params { vec4 tint; vec4 p[UBO_N]; } pc;
layout(location = 0) out vec4 color;
void main() {
   vec4 c = texelFetch(tex, ivec2(gl_FragCoord.xy), 0);
   vec4 acc = vec4(0.0);
   for (int i = 0; i < UBO_N; i++)
      acc += pc.p[i] * c.gbar;
   color = vec4(mix(c.rgb, pc.tint.rgb + acc.rgb, pc.tint.a + acc.a), c.a);
}
