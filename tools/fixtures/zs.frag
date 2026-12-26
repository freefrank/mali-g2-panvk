#version 450
#if ZS_DERIV && !defined(PREPARE)
#extension GL_EXT_demote_to_helper_invocation : require
#endif
#if DEPTH_LAYOUT == 1
layout(depth_unchanged) out float gl_FragDepth;
#elif DEPTH_LAYOUT == 2
layout(depth_greater) out float gl_FragDepth;
#elif DEPTH_LAYOUT == 3
layout(depth_less) out float gl_FragDepth;
#endif
layout(push_constant) uniform Params { uint seed; uint discard_enabled; } pc;
#ifdef SIDE_EFFECTS
layout(set = 0, binding = 0, std430) buffer Hits { uint hits[]; } side_effects;
#endif
layout(location = 0) out uint color;
void main()
{
   uvec2 p = uvec2(gl_FragCoord.xy);
   uint result = 0x12340000u | ((p.x + pc.seed) & 255u) | ((p.y & 255u) << 8);
#ifdef PREPARE
   gl_FragDepth = float(1u + ((p.y + pc.seed) % 3u)) * 0.25;
   color = 0u;
#else
#ifdef SIDE_EFFECTS
   atomicAdd(side_effects.hits[p.y * 64u + p.x], 1u);
#endif
#if !ZS_DERIV
   if ((pc.discard_enabled & 1u) != 0u && ((p.x + p.y + pc.seed) & 3u) == 0u)
      discard;
#endif
   float delta = float((p.x + pc.seed) & 1u) *
                 ((pc.discard_enabled & 2u) != 0u ? 0.5 : 0.25);
#if DEPTH_LAYOUT == 1
   gl_FragDepth = gl_FragCoord.z;
#elif DEPTH_LAYOUT == 2
   gl_FragDepth = gl_FragCoord.z + delta;
#elif DEPTH_LAYOUT == 3
   gl_FragDepth = gl_FragCoord.z - delta;
#else
   gl_FragDepth = gl_FragCoord.z + (((p.x + pc.seed) & 2u) == 0u ? delta : -delta);
#endif
#if ZS_DERIV
   if ((pc.discard_enabled & 1u) != 0u && ((p.x + p.y + pc.seed) & 3u) == 0u)
      demote;

   // A nonzero, nonlinear field makes each demoted neighbour observable.
   uint phase = p.x * 3u + p.y * 7u + pc.seed;
   float v = float(1u + (phase & 15u));
   float dx = dFdxFine(v);
   float dy = dFdyFine(v);
   uint x0 = (phase - 3u * (p.x & 1u)) & 15u;
   uint y0 = (phase - 7u * (p.y & 1u)) & 15u;
   float wantX = float((x0 + 3u) & 15u) - float(x0);
   float wantY = float((y0 + 7u) & 15u) - float(y0);
   result ^= (dx != wantX ? 0x80000000u : 0u) | (dy != wantY ? 0x40000000u : 0u);
#endif
   color = result;
#endif
}
