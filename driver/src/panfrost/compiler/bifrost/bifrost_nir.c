/*
 * Copyright (C) 2020,2026 Collabora Ltd.
 * Copyright (C) 2022 Alyssa Rosenzweig
 * Copyright (C) 2025 Arm Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "compiler/glsl_types.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_range_analysis.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/pan_nir.h"
#include "util/perf/cpu_trace.h"
#include "util/u_debug.h"
#include "util/u_dynarray.h"

#include "panfrost/model/pan_model.h"
#include "valhall/valhall.h"
#include "bi_debug.h"
#include "bifrost_compile.h"
#include "bifrost_nir.h"
#include "compiler.h"
#include "../kraid/kraid.h"

static bool
bi_use_kraid(nir_shader *nir, unsigned arch)
{
   return pan_use_kraid(arch, nir->info.stage, nir->info.internal);
}

/*
 * Some operations are only available as 32-bit instructions. 64-bit floats are
 * unsupported and ints are lowered with nir_lower_int64.  Certain 8-bit and
 * 16-bit instructions, however, are lowered here.
 */
struct lower_bit_size_opts {
   bool use_kraid;
   unsigned arch;
};
static unsigned
bi_lower_bit_size(const nir_instr *instr, void *data)
{
   const struct lower_bit_size_opts *opts = data;
   switch (instr->type) {
   case nir_instr_type_alu: {
      nir_alu_instr *alu = nir_instr_as_alu(instr);
      switch (alu->op) {
      case nir_op_fexp2:
      case nir_op_flog2:
      case nir_op_fpow:
         // Kraid can handle 16-bit fexp/flog/fpow on v12+
         if (opts->use_kraid && opts->arch >= 12)
            return 0;
         FALLTHROUGH;
      case nir_op_fsin:
      case nir_op_fcos:
      case nir_op_bit_count:
      case nir_op_bitfield_reverse:
         return (nir_src_bit_size(alu->src[0].src) == 32) ? 0 : 32;
      case nir_op_fround_even:
      case nir_op_fceil:
      case nir_op_ffloor:
      case nir_op_ffract:
      case nir_op_ftrunc:
      case nir_op_frexp_sig:
      case nir_op_frexp_exp:
         /* On v11+, FROUND.v2s16 is gone */
         if (opts->arch < 11)
            return 0;
         return (nir_src_bit_size(alu->src[0].src) == 32) ? 0 : 32;
      case nir_op_iadd:
      case nir_op_isub:
      case nir_op_iadd_sat:
      case nir_op_uadd_sat:
      case nir_op_isub_sat:
      case nir_op_usub_sat:
      case nir_op_ineg:
      case nir_op_iabs:
         /* On v11+, IABS.v4s8, IADD.v4s8 and ISUB.v4s8 are gone */
         if (opts->arch < 11)
            return 0;

         return (nir_src_bit_size(alu->src[0].src) == 8) ? 16 : 0;
      default:
         return 0;
      }
   }

   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

      switch (intr->intrinsic) {
      case nir_intrinsic_ballot:
      case nir_intrinsic_ballot_relaxed:
         /* We only support ballot on 32-bit types. */
         return (nir_src_bit_size(intr->src[0]) == 32) ? 0 : 32;
      case nir_intrinsic_read_invocation:
         /* CLPER only supports 32-bit types. */
         return (intr->def.bit_size < 32) ? 32 : 0;
      default:
         return 0;
      }
   }

   default:
      return 0;
   }
}

/* Although Bifrost generally supports packed 16-bit vec2 and 8-bit vec4,
 * transcendentals are an exception. Also shifts because of lane size mismatch
 * (8-bit in Bifrost, 32-bit in NIR TODO - workaround!). Some conversions need
 * to be scalarized due to type size. */

static uint8_t
bi_vectorize_filter(const nir_instr *instr, const void *data)
{
   unsigned arch = *((unsigned *)data);

   if (instr->type == nir_instr_type_phi) {
      unsigned bit_size = nir_instr_as_phi(instr)->def.bit_size;
      if (bit_size == 8)
         return 4;
      if (bit_size == 16)
         return 2;
      return 1;
   }

   /* Do not vectorize all non-ALU instruction */
   if (instr->type != nir_instr_type_alu)
      return 0;

   const nir_alu_instr *alu = nir_instr_as_alu(instr);

   switch (alu->op) {
   case nir_op_ball_fequal2:
   case nir_op_ball_fequal3:
   case nir_op_ball_fequal4:
   case nir_op_ball_fequal5:
   case nir_op_ball_fequal8:
   case nir_op_ball_fequal16:
   case nir_op_bany_fnequal2:
   case nir_op_bany_fnequal3:
   case nir_op_bany_fnequal4:
   case nir_op_bany_fnequal5:
   case nir_op_bany_fnequal8:
   case nir_op_bany_fnequal16:
   case nir_op_ball_iequal2:
   case nir_op_ball_iequal3:
   case nir_op_ball_iequal4:
   case nir_op_ball_iequal5:
   case nir_op_ball_iequal8:
   case nir_op_ball_iequal16:
   case nir_op_bany_inequal2:
   case nir_op_bany_inequal3:
   case nir_op_bany_inequal4:
   case nir_op_bany_inequal5:
   case nir_op_bany_inequal8:
   case nir_op_bany_inequal16:
      return 1;
   case nir_op_pack_uvec2_to_uint:
   case nir_op_pack_uvec4_to_uint:
      return 0;
   case nir_op_fexp2:
   case nir_op_flog2:
   case nir_op_fpow:
   case nir_op_frcp:
   case nir_op_frsq:
   case nir_op_ishl:
   case nir_op_ishr:
   case nir_op_ushr:
   case nir_op_extract_u16:
   case nir_op_extract_i16:
   case nir_op_insert_u16:
      return 1;
   case nir_op_f2f16:
   case nir_op_f2f16_rtz:
   case nir_op_f2f16_rtne:
   case nir_op_u2f16:
   case nir_op_i2f16:
      /* On v10 and earlier we can take 2 32-bit floats as srcs, while on v11+
       * we lost all packed F16 conversions.
       */
      return (arch >= 11) ? 1 : 2;
   /* On v11+, we lost packed 16-bit frexp_*  */
   case nir_op_frexp_sig:
   case nir_op_frexp_exp:
      if (arch >= 11)
         return 1;

      break;
   default:
      break;
   }

   const uint8_t bit_size =
      MAX2(alu->def.bit_size, nir_src_bit_size(alu->src[0].src));

   if (bit_size == 1)
      return 0;
   else
      return MAX2(1, 32 / bit_size);
}

static bool
mem_vectorize_cb(unsigned align_mul, unsigned align_offset, unsigned bit_size,
                 unsigned num_components, int64_t hole_size,
                 nir_intrinsic_instr *low, nir_intrinsic_instr *high,
                 void *data)
{
   unsigned arch = *(unsigned *)data;

   if (hole_size > 0)
      return false;

   /* We have a hard limit of at most 4 components */
   if (num_components > 4)
      return false;

   const unsigned bytes = num_components * (bit_size / 8);
   const unsigned max_bytes = 128u / 8u; /* LOAD.i128 */

   if (bytes > max_bytes)
      return false;

   /* Valhall+ (v9+) supports unaligned load/store, so we don't need the
    * combined access to be naturally aligned.
    */
   if (arch >= 9)
      return true;

   const unsigned combined_align = nir_combined_align(align_mul, align_offset);
   return bytes <= combined_align;
}

/* The same with bounds checks on v15. LD_PKA returns 0 for every word when the last one is out of
 * bounds, and the range of a uniform buffer is a multiple of 16 bytes: only words of one 16-byte
 * slot are all in or all out. */
static bool
g2_mem_vectorize_robust_cb(unsigned align_mul, unsigned align_offset, unsigned bit_size,
                           unsigned num_components, int64_t hole_size,
                           nir_intrinsic_instr *low, nir_intrinsic_instr *high, void *data)
{
   if (low->intrinsic == nir_intrinsic_load_ubo &&
       (align_mul < 16 || align_offset % 16 + num_components * (bit_size / 8) > 16))
      return false;

   return mem_vectorize_cb(align_mul, align_offset, bit_size, num_components, hole_size, low,
                           high, data);
}

/* PAN_G2_UBO_SPEC: mark load_ubo with a constant buffer handle and a constant offset as
 * speculatable (see pan_compiler.h). With bit 2 only words the shader reads in more than one
 * place: those reads merge once the branches around them are gone, while a word read once
 * would just be read on every path instead of some. */
struct g2_ubo_spec_state {
   struct set *seen, *twice;
};

static bool
g2_ubo_spec_key(nir_intrinsic_instr *intr, uint64_t *key)
{
   if (intr->intrinsic != nir_intrinsic_load_ubo ||
       !nir_src_is_const(intr->src[0]) || !nir_src_is_const(intr->src[1]))
      return false;

   /* never 0, which the pointer set cannot hold */
   *key = ((uint64_t)nir_src_as_uint(intr->src[0]) << 32 |
           (nir_src_as_uint(intr->src[1]) & 0x7fffffff)) + 1;
   return true;
}

static bool
g2_count_ubo_reads(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct g2_ubo_spec_state *st = data;
   uint64_t key;

   if (!g2_ubo_spec_key(intr, &key))
      return false;

   bool found = false;
   _mesa_set_search_or_add(st->seen, (void *)(uintptr_t)key, &found);
   if (found)
      _mesa_set_add(st->twice, (void *)(uintptr_t)key);
   return false;
}

static bool
g2_mark_ubo_speculatable(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct g2_ubo_spec_state *st = data;
   uint64_t key;

   if (!g2_ubo_spec_key(intr, &key) ||
       (nir_intrinsic_access(intr) & ACCESS_CAN_SPECULATE))
      return false;
   if (st->twice && !_mesa_set_search(st->twice, (void *)(uintptr_t)key))
      return false;

   nir_intrinsic_set_access(intr, nir_intrinsic_access(intr) | ACCESS_CAN_SPECULATE);
   return true;
}

static void
g2_ubo_spec(nir_shader *nir)
{
   struct g2_ubo_spec_state st = {0};

   if (pan_g2_ubo_spec() & 4) {
      st.seen = _mesa_pointer_set_create(NULL);
      st.twice = _mesa_pointer_set_create(NULL);
      nir_shader_intrinsics_pass(nir, g2_count_ubo_reads, nir_metadata_all, &st);
   }
   nir_shader_intrinsics_pass(nir, g2_mark_ubo_speculatable, nir_metadata_all, &st);
   if (st.seen) {
      _mesa_set_destroy(st.seen, NULL);
      _mesa_set_destroy(st.twice, NULL);
   }
}

/* PAN_G2_UNIFORM_IF=N: ifs whose condition is uniform and whose branches
 * hold at least N instructions stay branches instead of being flattened into
 * selects, so a warp only runs the side it takes. 0 (default) keeps the
 * normal peephole_select limits. */
DEBUG_GET_ONCE_NUM_OPTION(g2_uniform_if, "PAN_G2_UNIFORM_IF", 8)

unsigned
pan_g2_uniform_if_min(void)
{
   return debug_get_option_g2_uniform_if();
}

static unsigned
g2_cf_list_size(struct exec_list *list)
{
   unsigned n = 0;

   foreach_list_typed(nir_cf_node, node, node, list) {
      switch (node->type) {
      case nir_cf_node_block:
         nir_foreach_instr(instr, nir_cf_node_as_block(node)) {
            if (instr->type == nir_instr_type_alu ||
                instr->type == nir_instr_type_intrinsic ||
                instr->type == nir_instr_type_tex)
               n++;
         }
         break;
      case nir_cf_node_if: {
         nir_if *nif = nir_cf_node_as_if(node);
         n += g2_cf_list_size(&nif->then_list) +
              g2_cf_list_size(&nif->else_list);
         break;
      }
      case nir_cf_node_loop:
         n += g2_cf_list_size(&nir_cf_node_as_loop(node)->body);
         break;
      default:
         break;
      }
   }

   return n;
}

/* Marks the ifs PAN_G2_UNIFORM_IF keeps as branches. Run it right before
 * nir_opt_peephole_select. */
bool
pan_nir_keep_uniform_ifs(nir_shader *nir)
{
   unsigned min = pan_g2_uniform_if_min();

   if (!min)
      return false;

   nir_divergence_analysis(nir);

   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_if *nif = nir_block_get_following_if(block);

         if (!nif || nif->control != nir_selection_control_none ||
             nif->condition.ssa->divergent)
            continue;

         unsigned size = g2_cf_list_size(&nif->then_list) +
                         g2_cf_list_size(&nif->else_list);

         /* PAN_G2_ISEL bit 3: flattened, every value the if selects is a select that all
          * warps run; as a branch, the side that keeps the old values costs nothing. */
         if (pan_g2_isel() & 8) {
            nir_block *after =
               nir_cf_node_as_block(nir_cf_node_next(&nif->cf_node));

            nir_foreach_phi(phi, after)
               size += 2 * phi->def.num_components;
         }

         if (size >= min)
            nif->control = nir_selection_control_dont_flatten;
      }
   }

   /* Only the if control hints change. */
   return false;
}

/* PAN_G2_HOIST (default 0): bit 0 fragment shaders, bit 1 other stages. Uniform values computed
 * inside ifs and loops (UBO and push constant loads whose sources are already in the start
 * block or constants, ALU on such values) move to the end of the start block, so CSE can merge the
 * copies. Lost Odyssey's post-processing shaders reload and convert the same UBO constants
 * before each of their 32 texel fetches, every copy under its own small if, and the loads also
 * keep those ifs from being flattened. */
DEBUG_GET_ONCE_NUM_OPTION(g2_hoist, "PAN_G2_HOIST", 0)

unsigned
pan_g2_hoist(void)
{
   return debug_get_option_g2_hoist();
}

static bool
g2_hoist_src_ok(nir_src *src, void *data)
{
   nir_block *start = data;
   nir_instr *def = nir_def_instr(src->ssa);

   return def->type == nir_instr_type_load_const ||
          (def->block == start && !src->ssa->divergent);
}

/* Constants are not hoisted on their own: merged into one value in the start block they would
 * stay live in a register for the whole shader instead of being folded into each use. A hoisted
 * instruction gets its own copy of the constants it reads. */
static bool
g2_hoist_copy_const(nir_src *src, void *data)
{
   nir_block *start = data;
   nir_instr *def = nir_def_instr(src->ssa);

   if (def->type == nir_instr_type_load_const && def->block != start) {
      nir_instr *copy = nir_instr_clone(nir_cf_node_get_function(&start->cf_node)->function->shader,
                                        def);
      nir_instr_insert(nir_after_block_before_jump(start), copy);
      nir_src_rewrite(src, &nir_instr_as_load_const(copy)->def);
   }
   return true;
}

static bool
g2_hoistable(nir_instr *instr)
{
   switch (instr->type) {
   case nir_instr_type_alu:
      return !nir_instr_as_alu(instr)->def.divergent;
   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

      if (intr->intrinsic != nir_intrinsic_load_ubo &&
          intr->intrinsic != nir_intrinsic_load_push_constant)
         return false;
      if (nir_intrinsic_has_access(intr) &&
          (nir_intrinsic_access(intr) & ACCESS_VOLATILE))
         return false;
      return !intr->def.divergent;
   }
   default:
      return false;
   }
}

/* Sources are equal if they are the same value or constants with the same value: copies in
 * different blocks read their own load_const. */
static bool
g2_hoist_src_equal(nir_src *a, nir_src *b)
{
   if (a->ssa == b->ssa)
      return true;

   nir_instr *x = nir_def_instr(a->ssa), *y = nir_def_instr(b->ssa);
   if (x->type != nir_instr_type_load_const || y->type != nir_instr_type_load_const)
      return false;

   nir_load_const_instr *cx = nir_instr_as_load_const(x), *cy = nir_instr_as_load_const(y);
   if (cx->def.bit_size != cy->def.bit_size || cx->def.num_components != cy->def.num_components)
      return false;

   for (unsigned i = 0; i < cx->def.num_components; i++) {
      if (nir_const_value_as_uint(cx->value[i], cx->def.bit_size) !=
          nir_const_value_as_uint(cy->value[i], cy->def.bit_size))
         return false;
   }
   return true;
}

static bool
g2_hoist_equal(nir_instr *a, nir_instr *b)
{
   if (a->type != b->type)
      return false;

   if (a->type == nir_instr_type_alu) {
      nir_alu_instr *x = nir_instr_as_alu(a), *y = nir_instr_as_alu(b);

      if (x->op != y->op || x->no_signed_wrap != y->no_signed_wrap ||
          x->no_unsigned_wrap != y->no_unsigned_wrap || x->fp_math_ctrl != y->fp_math_ctrl ||
          x->def.num_components != y->def.num_components || x->def.bit_size != y->def.bit_size)
         return false;

      for (unsigned i = 0; i < nir_op_infos[x->op].num_inputs; i++) {
         if (!g2_hoist_src_equal(&x->src[i].src, &y->src[i].src) ||
             memcmp(x->src[i].swizzle, y->src[i].swizzle, sizeof(x->src[i].swizzle)))
            return false;
      }
      return true;
   }

   nir_intrinsic_instr *x = nir_instr_as_intrinsic(a), *y = nir_instr_as_intrinsic(b);
   const nir_intrinsic_info *info = &nir_intrinsic_infos[x->intrinsic];

   if (x->intrinsic != y->intrinsic || x->def.num_components != y->def.num_components ||
       x->def.bit_size != y->def.bit_size ||
       memcmp(x->const_index, y->const_index, info->num_indices * sizeof(x->const_index[0])))
      return false;

   for (unsigned i = 0; i < info->num_srcs; i++) {
      if (!g2_hoist_src_equal(&x->src[i], &y->src[i]))
         return false;
   }
   return true;
}

/* Only values computed at least twice move, so a value used once stays next to its use instead
 * of holding a register across the shader. Moved copies are merged by CSE, which can make the
 * next level of copies equal; repeat until nothing moves. */
static bool
pan_nir_hoist_uniform(nir_shader *nir)
{
   unsigned mask = pan_g2_hoist();
   bool progress = false;

   if (!(mask & (nir->info.stage == MESA_SHADER_FRAGMENT ? 1 : 2)))
      return false;

   nir_divergence_analysis(nir);

   nir_foreach_function_impl(impl, nir) {
      nir_block *start = nir_start_block(impl);
      bool moved;

      do {
         struct util_dynarray cands = UTIL_DYNARRAY_INIT;

         moved = false;
         nir_foreach_block(block, impl) {
            if (block == start)
               continue;

            nir_foreach_instr(instr, block) {
               if (g2_hoistable(instr) && nir_foreach_src(instr, g2_hoist_src_ok, start))
                  util_dynarray_append(&cands, instr);
            }
         }

         unsigned n = util_dynarray_num_elements(&cands, nir_instr *);
         nir_instr **c = util_dynarray_begin(&cands);
         bool *dup = calloc(n, sizeof(bool));

         for (unsigned i = 0; i < n; i++) {
            if (dup[i])
               continue;
            for (unsigned j = i + 1; j < n; j++) {
               if (!dup[j] && g2_hoist_equal(c[i], c[j]))
                  dup[i] = dup[j] = true;
            }
         }

         for (unsigned i = 0; i < n; i++) {
            if (!dup[i])
               continue;
            nir_foreach_src(c[i], g2_hoist_copy_const, start);
            nir_instr_move(nir_after_block_before_jump(start), c[i]);
            moved = true;
         }

         free(dup);
         util_dynarray_fini(&cands);

         if (moved) {
            progress = true;
            nir_progress(true, impl, nir_metadata_control_flow);
            nir_opt_cse(nir);
         }
      } while (moved);
   }

   if (!progress)
      nir_shader_preserve_all_metadata(nir);
   return progress;
}

static bool
g2_loop_samples(nir_cf_node *node)
{
   nir_foreach_block_in_cf_node(block, node) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_tex)
            return true;
      }
   }
   return false;
}

/* PAN_G2_UNROLL: mark the sampling loops nir_opt_loop_unroll should leave alone. */
static void
g2_keep_sampling_loops(nir_shader *nir, unsigned arch)
{
   const unsigned mode = pan_g2_unroll();
   const bool compute = arch == 15 && nir->info.stage == MESA_SHADER_COMPUTE;
   const unsigned min_trips = (mode >> 8) & 0xff;
   const bool fragment = arch >= 15 && nir->info.stage == MESA_SHADER_FRAGMENT;
   if (!(compute && min_trips) && !(fragment && (mode & 3)))
      return;

   nir_foreach_function_impl(impl, nir) {
      bool any = false;

      nir_foreach_block(block, impl) {
         nir_cf_node *next = nir_cf_node_next(&block->cf_node);
         if (next && next->type == nir_cf_node_loop &&
             nir_cf_node_as_loop(next)->control != nir_loop_control_dont_unroll)
            any = true;
      }
      if (!any)
         continue;

      nir_loop_analyze_impl(impl, nir->options->force_indirect_unrolling,
                            nir->options->force_indirect_unrolling_sampler);

      nir_foreach_block(block, impl) {
         nir_cf_node *next = nir_cf_node_next(&block->cf_node);
         if (!next || next->type != nir_cf_node_loop)
            continue;

         nir_loop *loop = nir_cf_node_as_loop(next);
         if (loop->control == nir_loop_control_dont_unroll || !loop->info ||
             loop->info->force_unroll || !g2_loop_samples(&loop->cf_node))
            continue;

         /* Structured-control-flow wrappers run once (do { ... } while (false)); those
          * always unroll. */
         const unsigned trips = loop->info->max_trip_count ? loop->info->max_trip_count
                                                           : loop->info->guessed_trip_count;
         if (trips < 3)
            continue;

         if (compute) {
            if (loop->control == nir_loop_control_none && loop->info->exact_trip_count_known &&
                trips >= min_trips)
               loop->control = nir_loop_control_dont_unroll;
         } else if ((mode & 2) || !loop->info->exact_trip_count_known) {
            loop->control = nir_loop_control_dont_unroll;
         }
      }
   }
}

static void
bi_optimize_loop(nir_shader *nir, unsigned arch, bool allow_copies)
{
   bool progress;

   do {
      progress = false;

      NIR_PASS(progress, nir, nir_split_array_vars, nir_var_function_temp);
      NIR_PASS(progress, nir, nir_shrink_vec_array_vars, nir_var_function_temp);
      NIR_PASS(progress, nir, nir_opt_deref);

      NIR_PASS(progress, nir, nir_lower_vars_to_ssa);
      NIR_PASS(progress, nir, nir_lower_wrmasks);

      if (allow_copies) {
         /* Only run this pass in the first call to bi_optimize_loop. Later
          * calls assume that we've lowered away any copy_deref instructions
          * and we don't want to introduce any more.
          */
         NIR_PASS(progress, nir, nir_opt_find_array_copies);
      }

      NIR_PASS(progress, nir, nir_opt_copy_prop_vars);
      NIR_PASS(progress, nir, nir_opt_dead_write_vars);
      NIR_PASS(progress, nir, nir_opt_combine_stores, nir_var_all);

      NIR_PASS(progress, nir, nir_lower_alu_width, bi_vectorize_filter, &arch);
      NIR_PASS(progress, nir, nir_opt_vectorize, bi_vectorize_filter, &arch);
      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_dce);
      NIR_PASS(progress, nir, nir_opt_cse);

      if (arch >= 15 &&
          (pan_g2_ubo_spec() & (nir->info.stage == MESA_SHADER_FRAGMENT ? 1 : 2)))
         g2_ubo_spec(nir);
      pan_nir_keep_uniform_ifs(nir);
      nir_opt_peephole_select_options peephole_select_options = {
         .limit = pan_nir_select_limit(nir, arch),
         .expensive_alu_ok = true,
      };
      NIR_PASS(progress, nir, nir_opt_peephole_select,
               &peephole_select_options);
      NIR_PASS(progress, nir, nir_opt_idiv_const, 8);
      NIR_PASS(progress, nir, nir_opt_algebraic);
      NIR_PASS(progress, nir, nir_opt_constant_folding);

      NIR_PASS(progress, nir, nir_opt_dead_cf);

      bool loop_progress = false;
      NIR_PASS(loop_progress, nir, nir_opt_loop);
      progress |= loop_progress;

      if (loop_progress) {
         /* If nir_opt_loop makes progress, then we need to clean things up
          * if we want any hope of nir_opt_if or nir_opt_loop_unroll to make
          * progress.
          */
         NIR_PASS(progress, nir, nir_opt_copy_prop);
         NIR_PASS(progress, nir, nir_opt_dce);
      }

      /* XXX: On Bifrost (G52), this cause a failure on
       * "dEQP-VK.graphicsfuzz.spv-composite-phi" and is related to an unknown
       * scheduling issue */
      if (arch >= 9)
         NIR_PASS(
            progress, nir, nir_opt_if,
            nir_opt_if_optimize_phi_true_false | nir_opt_if_avoid_64bit_phis);

      NIR_PASS(progress, nir, nir_opt_phi_to_bool);
      g2_keep_sampling_loops(nir, arch);
      NIR_PASS(progress, nir, nir_opt_loop_unroll);
      NIR_PASS(progress, nir, nir_opt_remove_phis);
      NIR_PASS(progress, nir, nir_opt_undef);
   } while (progress);

   NIR_PASS(_, nir, nir_lower_undef_to_zero, NULL);

   NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_function_temp, NULL);
}

/* PAN_G2_ISEL bit 14 (16384): b2f32(iand(fneu(b2f32(b), K), feq(K, K))), the "compare result
 * differs from K" test the Xenia shadow lookups do per tap, becomes
 * bcsel(b, b2f32(<1.0 differs from K>), b2f32(<0.0 differs from K>)). Both arms only depend on
 * K and are shared by every tap, so each tap is one select on its own comparison. Exact: b2f32(b)
 * is 1.0 or 0.0, and the iand with feq(K, K) is evaluated the same way in both arms. */
static bool
g2_is_alu(nir_scalar s, nir_op op)
{
   return nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == op;
}

static bool
g2_fold_b2f_cmp_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_b2f32 || alu->def.num_components != 1)
      return false;

   nir_scalar and = nir_scalar_chase_movs(nir_get_scalar(alu->src[0].src.ssa,
                                                         alu->src[0].swizzle[0]));
   if (!g2_is_alu(and, nir_op_iand))
      return false;

   for (unsigned i = 0; i < 2; i++) {
      nir_scalar ne = nir_scalar_chase_movs(nir_scalar_chase_alu_src(and, i));
      nir_scalar eq = nir_scalar_chase_movs(nir_scalar_chase_alu_src(and, 1 - i));
      if (!g2_is_alu(ne, nir_op_fneu) || !g2_is_alu(eq, nir_op_feq))
         continue;

      nir_scalar k = nir_scalar_chase_movs(nir_scalar_chase_alu_src(eq, 0));
      nir_scalar k1 = nir_scalar_chase_movs(nir_scalar_chase_alu_src(eq, 1));
      if (!nir_scalar_equal(k, k1))
         continue;

      for (unsigned j = 0; j < 2; j++) {
         nir_scalar x = nir_scalar_chase_movs(nir_scalar_chase_alu_src(ne, j));
         nir_scalar kk = nir_scalar_chase_movs(nir_scalar_chase_alu_src(ne, 1 - j));
         if (!nir_scalar_equal(kk, k) || !g2_is_alu(x, nir_op_b2f32) ||
             x.def->bit_size != 32)
            continue;

         nir_scalar cond = nir_scalar_chase_movs(nir_scalar_chase_alu_src(x, 0));

         b->cursor = nir_before_instr(&alu->instr);
         /* Keep the NaN/Inf guarantees of the original compares, or feq(K, K) folds to true. */
         b->fp_math_ctrl = nir_def_as_alu(ne.def)->fp_math_ctrl |
                           nir_def_as_alu(eq.def)->fp_math_ctrl;
         nir_def *kd = nir_mov_scalar(b, k);
         nir_def *ord = nir_feq(b, kd, kd);
         nir_def *one = nir_b2f32(b, nir_iand(b, nir_fneu_imm(b, kd, 1.0), ord));
         nir_def *zero = nir_b2f32(b, nir_iand(b, nir_fneu_imm(b, kd, 0.0), ord));
         nir_def *res = nir_bcsel(b, nir_mov_scalar(b, cond), one, zero);
         nir_def_replace(&alu->def, res);
         return true;
      }
   }

   return false;
}

static bool
g2_fold_b2f_cmp(nir_shader *nir)
{
   return nir_shader_alu_pass(nir, g2_fold_b2f_cmp_instr, nir_metadata_control_flow,
                              NULL);
}

static void
bi_optimize_late(nir_shader *nir, unsigned arch,
                const struct pan_shader_info *info)
{
   NIR_PASS(_, nir, nir_opt_shrink_stores, false /* shrink_image_store */);
   if (arch >= 15 && (pan_g2_isel() & 16384))
      NIR_PASS(_, nir, g2_fold_b2f_cmp);
   if (arch >= 15)
      NIR_PASS(_, nir, pan_nir_hoist_uniform);
   bi_optimize_loop(nir, arch, false /* allow_copies */);

   NIR_PASS(_, nir, nir_opt_shrink_vectors, false);

   NIR_PASS(_, nir, pan_nir_fuse_io_cvt, &info->varyings.formats);

   /* nir_lower_pack can generate split operations, execute algebraic again to
    * handle them */
   bool algebraic_progress = true;
   while (algebraic_progress) {
      algebraic_progress = false;
      NIR_PASS(algebraic_progress, nir, nir_opt_algebraic);
   }

   /* This is only needed because we support iadd64 but not isub64.
    * nir_opt_algebraic lowers isub64 into iadd64 + ineg64 and since ineg64 is
    * not supported either we lower that too.
    * TODO: wire up isub64 and ineg64, then remove this
    */
   NIR_PASS(_, nir, nir_lower_int64);

   /* Algebraic can materialize instructions with a bit_size that we need to lower */
   NIR_PASS(_, nir, nir_lower_bit_size, bi_lower_bit_size,
            &(struct lower_bit_size_opts) {
               .use_kraid = bi_use_kraid(nir, arch),
               .arch = arch,
            });

   /* We need to cleanup after each iteration of late algebraic
    * optimizations, since otherwise NIR can produce weird edge cases
    * (like fneg of a constant) which we don't handle */
   bool late_algebraic = true;
   while (late_algebraic) {
      late_algebraic = false;
      NIR_PASS(late_algebraic, nir, nir_opt_algebraic_late);
      NIR_PASS(_, nir, nir_lower_alu_width, bi_vectorize_filter, &arch);
      NIR_PASS(_, nir, nir_opt_constant_folding);
      NIR_PASS(_, nir, nir_opt_copy_prop);
      NIR_PASS(_, nir, nir_opt_dce);
      NIR_PASS(_, nir, nir_opt_cse);
   }

   /* This opt currently helps on Bifrost but not Valhall */
   if (arch < 9)
      NIR_PASS(_, nir, bifrost_nir_opt_boolean_bitwise);
}

/* PAN_G2_EMPTY_IF (default 1 since chain238): an if that pan_nir_keep_uniform_ifs() kept as a branch can come
 * out of value-numbered global code motion with nothing left inside: the copies of the same
 * computation in several such ifs are merged in the block that dominates them all, and the if
 * only picks between two values. It still costs two branches and a move per value on each side;
 * flattened it is one select per value, which is what the vendor compiler emits (TOTK
 * eee75a23: 12 such ifs). */
DEBUG_GET_ONCE_NUM_OPTION(g2_empty_if, "PAN_G2_EMPTY_IF", 1)

unsigned
pan_g2_empty_if(void)
{
   return debug_get_option_g2_empty_if();
}

/* PAN_G2_CBUF_ADDR (default 2): TOTK's vertex shaders address constant buffers word by word as
 *   o = B + k;  addr = (min(o >> 4, 0xfff) << 4) + (((o >> 2) & 3) << 2)
 * where B is a multiple of 16 (an index times 48, plus 16), one such chain per 32-bit load
 * (vs 70ce26fa: 252 loads, 504 shifts). When B has at least s low zero bits, (B + k) >> s is
 * (B + (k & ~(2^s - 1))) >> s, and bits [s, s + w) of B + k are those of k when B has s + w low
 * zero bits; both hold with 32-bit wrap-around. Rewriting them leaves the words of one vec4
 * differing by constants only, so CSE shares the clamp and the vectorizer merges the loads. */
DEBUG_GET_ONCE_NUM_OPTION(g2_cbuf_addr, "PAN_G2_CBUF_ADDR", 2)

unsigned
pan_g2_cbuf_addr(void)
{
   return debug_get_option_g2_cbuf_addr();
}

static bool
g2_iadd_const(nir_scalar x, nir_scalar *base, uint32_t *k)
{
   if (!nir_scalar_is_alu(x) || nir_scalar_alu_op(x) != nir_op_iadd || x.def->bit_size != 32)
      return false;

   for (unsigned i = 0; i < 2; i++) {
      nir_scalar c = nir_scalar_chase_alu_src(x, i);
      if (nir_scalar_is_const(c)) {
         *k = nir_scalar_as_uint(c);
         *base = nir_scalar_chase_alu_src(x, 1 - i);
         return true;
      }
   }
   return false;
}

static bool
g2_const_u32(nir_alu_instr *alu, unsigned src, uint32_t *v)
{
   nir_scalar c = nir_get_scalar(alu->src[src].src.ssa, alu->src[src].swizzle[0]);
   if (!nir_scalar_is_const(c))
      return false;
   *v = nir_scalar_as_uint(c);
   return true;
}

/* Bits [s, s + w) of B + k, with B + k given as x; false unless B has s + w low zero bits. */
static bool
g2_cbuf_field(struct hash_table *ht, nir_scalar x, uint32_t s, uint32_t w, uint32_t *v)
{
   nir_scalar base;
   uint32_t k;
   if (x.def->bit_size != 32 || s >= 32 || !w || s + w > 32)
      return false;
   if (!g2_iadd_const(x, &base, &k)) {
      base = x;
      k = 0;
   }
   if (nir_def_num_lsb_zero(ht, base) < s + w)
      return false;
   *v = (k >> s) & (uint32_t)BITFIELD64_MASK(w);
   return true;
}

static bool
g2_u16_product(nir_scalar x, nir_scalar *src, uint32_t *half, uint32_t *factor)
{
   if (!nir_scalar_is_alu(x) || nir_scalar_alu_op(x) != nir_op_imul)
      return false;

   for (unsigned i = 0; i < 2; i++) {
      nir_scalar c = nir_scalar_chase_alu_src(x, i);
      nir_scalar ext = nir_scalar_chase_alu_src(x, 1 - i);
      if (!nir_scalar_is_const(c) || !nir_scalar_is_alu(ext) ||
          nir_scalar_alu_op(ext) != nir_op_extract_u16)
         continue;
      nir_scalar h = nir_scalar_chase_alu_src(ext, 1);
      *src = nir_scalar_chase_alu_src(ext, 0);
      if (!nir_scalar_is_const(h) || nir_scalar_as_uint(h) > 1 || src->def->bit_size != 32)
         return false;
      *half = nir_scalar_as_uint(h);
      *factor = nir_scalar_as_uint(c);
      return true;
   }
   return false;
}

static bool
g2_cbuf_addr_instr(nir_builder *b, nir_alu_instr *alu, struct hash_table *ht, bool compact)
{
   if (alu->def.bit_size != 32 || alu->def.num_components != 1)
      return false;

   uint32_t s, w, m, v;
   switch (alu->op) {
   case nir_op_ishl: {
      if (!compact || !g2_const_u32(alu, 1, &s) || !(s &= 31))
         return false;
      nir_scalar y = nir_get_scalar(alu->src[0].src.ssa, alu->src[0].swizzle[0]);
      if (!nir_scalar_is_alu(y) || nir_scalar_alu_op(y) != nir_op_umin)
         return false;
      for (unsigned i = 0; i < 2; i++) {
         nir_scalar limit = nir_scalar_chase_alu_src(y, i);
         nir_scalar shift = nir_scalar_chase_alu_src(y, 1 - i);
         if (!nir_scalar_is_const(limit) || nir_scalar_as_uint(limit) > (UINT32_MAX >> s) ||
             !nir_scalar_is_alu(shift) || nir_scalar_alu_op(shift) != nir_op_ushr)
            continue;
         nir_scalar rhs = nir_scalar_chase_alu_src(shift, 1);
         nir_scalar x = nir_scalar_chase_alu_src(shift, 0);
         if (!nir_scalar_is_const(rhs) || (nir_scalar_as_uint(rhs) & 31) != s ||
             nir_def_num_lsb_zero(ht, x) < s)
            continue;
         b->cursor = nir_before_instr(&alu->instr);
         nir_def *clamp = nir_imm_int(b, (uint32_t)nir_scalar_as_uint(limit) << s);
         nir_def_replace(&alu->def, nir_umin(b, nir_channel(b, x.def, x.comp), clamp));
         return true;
      }
      return false;
   }
   case nir_op_iadd: {
      if (!compact)
         return false;
      nir_scalar src[2];
      uint32_t half[2], factor[2], offset = 0;
      for (unsigned i = 0; i < 2; i++) {
         nir_scalar a = nir_get_scalar(alu->src[i].src.ssa, alu->src[i].swizzle[0]), base;
         uint32_t k;
         if (g2_iadd_const(a, &base, &k)) {
            offset += k;
            a = base;
         }
         if (!g2_u16_product(a, &src[i], &half[i], &factor[i]))
            return false;
      }
      if (half[0] == half[1] || !nir_scalar_equal(src[0], src[1]))
         return false;
      const unsigned low = half[0] ? 1 : 0;
      const uint32_t k = factor[low];
      if (factor[1 - low] != (k << 16))
         return false;
      b->cursor = nir_before_instr(&alu->instr);
      nir_def *mul = nir_imul_imm(b, nir_channel(b, src[0].def, src[0].comp), k);
      nir_def_replace(&alu->def, offset ? nir_iadd_imm(b, mul, offset) : mul);
      return true;
   }
   case nir_op_ushr: {
      nir_scalar x = nir_get_scalar(alu->src[0].src.ssa, alu->src[0].swizzle[0]), base;
      uint32_t k;
      if (!g2_const_u32(alu, 1, &s) || !(s &= 31) || !g2_iadd_const(x, &base, &k))
         return false;
      const uint32_t lo = k & BITFIELD_MASK(s);
      if (!lo || nir_def_num_lsb_zero(ht, base) < s)
         return false;
      b->cursor = nir_before_instr(&alu->instr);
      nir_def *sum = nir_iadd_imm(b, nir_channel(b, base.def, base.comp), k - lo);
      nir_def_replace(&alu->def, nir_ushr_imm(b, sum, s));
      return true;
   }
   case nir_op_iand: {
      for (unsigned i = 0; i < 2; i++) {
         if (!g2_const_u32(alu, i, &m) || !m || (m & (m + 1)))
            continue;
         nir_scalar y = nir_get_scalar(alu->src[1 - i].src.ssa, alu->src[1 - i].swizzle[0]);
         if (!nir_scalar_is_alu(y) || nir_scalar_alu_op(y) != nir_op_ushr)
            continue;
         nir_scalar sh = nir_scalar_chase_alu_src(y, 1);
         if (!nir_scalar_is_const(sh))
            continue;
         s = nir_scalar_as_uint(sh) & 31;
         w = util_bitcount(m);
         if (!g2_cbuf_field(ht, nir_scalar_chase_alu_src(y, 0), s, w, &v))
            continue;
         b->cursor = nir_before_instr(&alu->instr);
         nir_def_replace(&alu->def, nir_imm_int(b, v));
         return true;
      }
      return false;
   }
   case nir_op_ubfe: {
      nir_scalar x = nir_get_scalar(alu->src[0].src.ssa, alu->src[0].swizzle[0]);
      if (!g2_const_u32(alu, 1, &s) || !g2_const_u32(alu, 2, &w))
         return false;
      s &= 31;
      w &= 31;
      if (!g2_cbuf_field(ht, x, s, w, &v))
         return false;
      b->cursor = nir_before_instr(&alu->instr);
      nir_def_replace(&alu->def, nir_imm_int(b, v));
      return true;
   }
   default:
      return false;
   }
}

static bool
g2_cbuf_candidate(nir_function_impl *impl)
{
   bool candidate = false;
   nir_foreach_block(block, impl) {
      unsigned words = 0;
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_load_ubo &&
             intr->def.bit_size == 32 && intr->def.num_components == 1 &&
             !nir_src_is_const(intr->src[1]) && ++words > BI_MAX_REGS)
            return false;
      }
      candidate |= words >= 2;
   }
   return candidate;
}

static bool
g2_opt_cbuf_addr(nir_shader *nir, bool selective, bool compact)
{
   bool progress = false;
   nir_foreach_function_impl(impl, nir) {
      if (selective && !g2_cbuf_candidate(impl))
         continue;

      struct hash_table ht;
      _mesa_pointer_hash_table_init(&ht, NULL);
      bool changed = false;
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type == nir_instr_type_alu)
               changed |= g2_cbuf_addr_instr(&b, nir_instr_as_alu(instr), &ht, compact);
         }
      }
      _mesa_hash_table_fini(&ht, NULL);
      progress |= nir_progress(changed, impl, nir_metadata_control_flow);
   }
   return progress;
}

static void
g2_replace_offset(nir_builder *b, nir_alu_instr *cmp, uint32_t k, nir_def *remaining)
{
   b->cursor = nir_before_instr(&cmp->instr);
   nir_src_rewrite(&cmp->src[0].src, nir_imm_int(b, k));
   nir_src_rewrite(&cmp->src[1].src, remaining);
}

static bool
g2_share_limit(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   bool progress = false;
   nir_alu_instr *first = NULL;
   nir_def *base = NULL, *limit = NULL, *remaining = NULL;
   uint32_t first_k = 0;
   struct hash_table ht;
   _mesa_pointer_hash_table_init(&ht, NULL);
   nir_metadata_require(impl, nir_metadata_dominance);
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;

         nir_alu_instr *alu = nir_instr_as_alu(instr);
         if (alu->op != nir_op_ult_pan || alu->def.num_components != 1)
            continue;

         nir_def *sum = alu->src[0].src.ssa, *bound = alu->src[1].src.ssa;
         nir_scalar x;
         uint32_t k;
         if (sum->num_components != 1 || bound->num_components != 1 ||
             sum->bit_size != 32 || nir_src_is_const(alu->src[1].src) ||
             !list_is_singular(&sum->uses) ||
             !g2_iadd_const(nir_get_scalar(sum, 0), &x, &k) ||
             x.def->num_components != 1 || !k)
            continue;

         unsigned zeros = nir_def_num_lsb_zero(&ht, x);
         if (k > BITFIELD_MASK(zeros))
            continue;

         if (!first || base != x.def || limit != bound ||
             !nir_block_dominates(first->instr.block, block)) {
            base = x.def;
            limit = bound;
            first = alu;
            first_k = k;
            remaining = NULL;
            continue;
         }

         if (!remaining) {
            b.cursor = nir_before_instr(&first->instr);
            remaining = nir_usub_sat(&b, limit, base);
            g2_replace_offset(&b, first, first_k, remaining);
         }
         g2_replace_offset(&b, alu, k, remaining);
         progress = true;
      }
   }
   _mesa_hash_table_fini(&ht, NULL);
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

static bool
g2_cf_list_is_empty(struct exec_list *list)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type != nir_cf_node_block ||
          !exec_list_is_empty(&nir_cf_node_as_block(node)->instr_list))
         return false;
   }
   return true;
}

static bool
g2_flatten_empty_ifs(nir_shader *nir)
{
   bool found = false;

   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_if *nif = nir_block_get_following_if(block);
         if (nif && nif->control == nir_selection_control_dont_flatten &&
             g2_cf_list_is_empty(&nif->then_list) && g2_cf_list_is_empty(&nif->else_list)) {
            nif->control = nir_selection_control_none;
            found = true;
         }
      }
   }
   if (!found)
      return false;

   /* limit 0: only ifs with nothing inside become selects */
   const nir_opt_peephole_select_options opts = {.limit = 0};
   return nir_opt_peephole_select(nir, &opts);
}

/* PAN_G2_LATENCY bit 4. Blocks on one level of the control flow tree all run or none does, so a
 * load in a later one may as well go out in the first where its address is known, and wait there
 * together with the others instead of after them. Only loads nothing can write to in between,
 * and not inside loops, where a break can skip the rest of the body. */
static bool
g2_is_hoistable_load(const nir_instr *instr)
{
   if (instr->type == nir_instr_type_tex)
      return true;
   if (instr->type != nir_instr_type_intrinsic)
      return false;

   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_load_attr_pan:
   case nir_intrinsic_lea_attr_pan:
   case nir_intrinsic_lea_buf_pan:
   case nir_intrinsic_load_global_constant:
      return true;
   case nir_intrinsic_load_global:
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_ssbo_address:
      return nir_intrinsic_can_reorder(intr);
   default:
      return false;
   }
}

/* What an address is made of, and can move along with the load */
static bool
g2_is_hoistable_calc(const nir_instr *instr)
{
   switch (instr->type) {
   case nir_instr_type_alu:
   case nir_instr_type_load_const:
   case nir_instr_type_undef:
      return true;
   case nir_instr_type_intrinsic:
      return nir_intrinsic_can_reorder(nir_instr_as_intrinsic(instr));
   default:
      return false;
   }
}

struct g2_hoist_state {
   /* For the blocks of the list being handled: 1 + position in it, 0 for all others */
   unsigned *level;
   nir_block **blocks;
};

static bool
g2_hoist_max_src(nir_src *src, void *data)
{
   unsigned **p = data;
   unsigned *earliest = p[0], *out = p[1];

   *out = MAX2(*out, earliest[src->ssa->index]);
   return true;
}

static void g2_hoist_instr(nir_instr *instr, nir_block *to, unsigned pos,
                           const struct g2_hoist_state *s);

struct g2_hoist_move {
   nir_block *to;
   unsigned pos;
   const struct g2_hoist_state *s;
};

static bool
g2_hoist_src(nir_src *src, void *data)
{
   struct g2_hoist_move *m = data;
   nir_instr *def = nir_def_instr(src->ssa);

   if (m->s->level[def->block->index] > m->pos)
      g2_hoist_instr(def, m->to, m->pos, m->s);
   return true;
}

static void
g2_hoist_instr(nir_instr *instr, nir_block *to, unsigned pos, const struct g2_hoist_state *s)
{
   struct g2_hoist_move m = {to, pos, s};

   nir_foreach_src(instr, g2_hoist_src, &m);
   nir_instr_move(nir_after_block_before_jump(to), instr);
}

struct g2_hoist_nested {
   unsigned *earliest;
   unsigned pos;
};

static bool
g2_hoist_nested_def(nir_def *def, void *data)
{
   struct g2_hoist_nested *m = data;

   m->earliest[def->index] = m->pos;
   return true;
}

static bool
g2_hoist_list(nir_shader *nir, struct exec_list *list, unsigned num_blocks, unsigned num_defs)
{
   bool progress = false;
   unsigned n = 0;

   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         progress |= g2_hoist_list(nir, &nif->then_list, num_blocks, num_defs);
         progress |= g2_hoist_list(nir, &nif->else_list, num_blocks, num_defs);
      }
      n += node->type == nir_cf_node_block;
   }
   if (n < 2)
      return progress;

   struct g2_hoist_state s = {
      .level = rzalloc_array(NULL, unsigned, num_blocks),
      .blocks = rzalloc_array(NULL, nir_block *, n + 1),
   };
   /* The first block of the list (as 1 + position) each value could be computed in; 0 for what
    * comes from outside the list */
   unsigned *earliest = rzalloc_array(NULL, unsigned, num_defs);

   n = 0;
   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_block) {
         s.blocks[++n] = nir_cf_node_as_block(node);
         s.level[s.blocks[n]->index] = n;
      }
   }

   for (unsigned k = 1; k <= n; ++k) {
      /* What the if or loop before this block computes is there from this block on. Values can
       * be used past the end of either without a phi, when only one way leads out of it. */
      nir_cf_node *before = nir_cf_node_prev(&s.blocks[k]->cf_node);

      if (before) {
         struct g2_hoist_nested m = {earliest, k};

         nir_foreach_block_in_cf_node(block, before) {
            nir_foreach_instr(instr, block)
               nir_foreach_def(instr, g2_hoist_nested_def, &m);
         }
      }

      nir_foreach_instr_safe(instr, s.blocks[k]) {
         nir_def *def = nir_instr_def(instr);

         if (!def)
            continue;

         unsigned at = k;
         const bool load = g2_is_hoistable_load(instr);

         if (load || g2_is_hoistable_calc(instr)) {
            at = 1;
            unsigned *p[2] = {earliest, &at};
            nir_foreach_src(instr, g2_hoist_max_src, p);
         }
         earliest[def->index] = at;

         if (load && at < k) {
            g2_hoist_instr(instr, s.blocks[at], at, &s);
            progress = true;
         }
      }
   }

   ralloc_free(s.level);
   ralloc_free(s.blocks);
   ralloc_free(earliest);
   return progress;
}

bool
g2_nir_hoist_loads(nir_shader *nir)
{
   bool any = false;

   nir_foreach_function_impl(impl, nir) {
      nir_index_blocks(impl);
      nir_index_ssa_defs(impl);

      const bool progress =
         g2_hoist_list(nir, &impl->body, impl->num_blocks, impl->ssa_alloc);

      any |= nir_progress(progress, impl, nir_metadata_control_flow);
   }
   return any;
}

static bool
g2_private_to(nir_def *def, nir_instr **slice, unsigned count)
{
   if (nir_def_is_unused(def))
      return false;

   nir_foreach_use_including_if(use, def) {
      if (nir_src_is_if(use))
         return false;
      unsigned i = 0;
      while (i < count && slice[i] != nir_src_use_instr(use))
         i++;
      if (i == count)
         return false;
   }
   return true;
}

static bool
g2_guard_gather(nir_builder *b, nir_alu_instr *both, unsigned side)
{
   nir_alu_instr *test = nir_src_as_alu(both->src[side].src);
   nir_alu_instr *costly = nir_src_as_alu(both->src[1 - side].src);
   if (!test || !costly || test == costly || test->def.num_components != 1 ||
       costly->def.num_components != 1 || nir_op_infos[test->op].num_inputs != 2 ||
       !nir_alu_instr_is_comparison(test) ||
       !nir_alu_instr_is_comparison(costly) ||
       costly->instr.block != both->instr.block ||
       !(nir_src_is_tex(test->src[0].src) || nir_src_is_tex(test->src[1].src)) ||
       !list_is_singular(&costly->def.uses))
      return false;

   nir_instr *slice[48] = {&costly->instr};
   unsigned n = 0, scanned = 0;
   for (nir_instr *ins = nir_instr_prev(&both->instr); ins && scanned++ < 96;
        ins = nir_instr_prev(ins)) {
      if (ins->type == nir_instr_type_load_const ||
          (ins->type == nir_instr_type_intrinsic &&
           nir_instr_as_intrinsic(ins)->intrinsic == nir_intrinsic_load_push_constant))
         continue;
      if (ins->type != nir_instr_type_alu && ins->type != nir_instr_type_tex)
         return false;
      if (ins == &costly->instr) {
         n = 1;
         continue;
      }
      if (!n || !g2_private_to(nir_instr_def(ins), slice, n))
         continue;
      if (n == ARRAY_SIZE(slice))
         return false;
      slice[n++] = ins;
      if (ins->type != nir_instr_type_tex)
         continue;

      nir_tex_instr *tex = nir_instr_as_tex(ins);
      int handle = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);
      if (n < 10 || tex->op != nir_texop_tg4 || tex->is_sparse ||
          tex->texture_non_uniform || tex->sampler_non_uniform ||
          handle < 0 || !nir_src_is_const(tex->src[handle].src))
         return false;

      b->cursor = nir_before_instr(&both->instr);
      nir_def *zero = nir_imm_false(b);
      nir_if *branch = nir_push_if(b, &test->def);
      while (n)
         nir_instr_move(nir_after_block(nir_if_first_then_block(branch)), slice[--n]);
      nir_pop_if(b, branch);
      nir_def *result = nir_if_phi(b, &costly->def, zero);
      nir_def_rewrite_uses(&both->def, result);
      nir_instr_remove(&both->instr);
      return true;
   }
   return false;
}

static bool
g2_short_circuit_gather(nir_shader *nir)
{
   if (nir->info.derivative_group != DERIVATIVE_GROUP_NONE || nir->info.internal)
      return false;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   bool progress = false;
   nir_foreach_block_reverse_safe(block, impl) {
      nir_foreach_instr_reverse(ins, block) {
         if (ins->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(ins);
         if (alu->op == nir_op_iand && alu->def.bit_size == 1 &&
             alu->def.num_components == 1 &&
             (g2_guard_gather(&b, alu, 0) || g2_guard_gather(&b, alu, 1))) {
            progress = true;
            break;
         }
      }
   }
   return nir_progress(progress, impl, nir_metadata_none);
}

static bool
g2_same_tex_input(nir_src a, nir_src b)
{
   if (a.ssa == b.ssa)
      return true;
   if ((nir_src_is_const(a) && nir_src_is_const(b)) ||
       (nir_src_is_alu(a) && nir_src_is_alu(b) && nir_op_is_vec(nir_src_as_alu(a)->op) &&
        nir_op_is_vec(nir_src_as_alu(b)->op)))
      return nir_instrs_equal(nir_def_instr(a.ssa), nir_def_instr(b.ssa));
   return false;
}

static bool
g2_same_explicit_tex(nir_tex_instr *a, nir_tex_instr *b)
{
   if (a->num_srcs != b->num_srcs || a->def.bit_size != b->def.bit_size)
      return false;
   for (unsigned i = 0; i < a->num_srcs; i++) {
      if (a->src[i].src_type != b->src[i].src_type ||
          !g2_same_tex_input(a->src[i].src, b->src[i].src))
         return false;
   }
   nir_tex_instr other = *b;
   other.src = a->src;
   return nir_instrs_equal(&a->instr, &other.instr);
}

static nir_def *
g2_find_previous_sample(nir_if *branch, nir_tex_instr *tex, unsigned channel, nir_def *fallback)
{
   nir_block *dst = tex->instr.block;
   if (nir_block_is_unreachable(dst))
      return NULL;

   unsigned uses = 0;
   nir_foreach_if_use(src, branch->condition.ssa) {
      if (++uses > 8)
         break;
      nir_if *prev = nir_src_use_if(src);
      if (prev == branch)
         continue;
      nir_block *yes = nir_if_first_then_block(prev);
      nir_block *no = nir_if_first_else_block(prev);
      nir_block *join = nir_cf_node_as_block(nir_cf_node_next(&prev->cf_node));
      if (yes != nir_if_last_then_block(prev) || no != nir_if_last_else_block(prev) ||
          nir_block_ends_in_jump(yes) || nir_block_ends_in_jump(no) ||
          !nir_block_dominates(join, dst) || !nir_block_dominates(nir_def_block(fallback), no))
         continue;
      unsigned count = 0;
      nir_tex_instr *earlier = NULL;
      for (nir_block *block = yes; block; block = nir_block_cf_tree_next(block)) {
         if (nir_block_ends_in_jump(block) || (block != dst && nir_block_get_following_loop(block)))
            goto skip;
         nir_foreach_instr(i, block) {
            if (++count > 192)
               goto skip;
            if (i == &tex->instr)
               break;
            if (i->type != nir_instr_type_alu && i->type != nir_instr_type_load_const &&
                i->type != nir_instr_type_phi && i->type != nir_instr_type_tex &&
                !(i->type == nir_instr_type_intrinsic &&
                  nir_instr_as_intrinsic(i)->intrinsic == nir_intrinsic_load_push_constant))
               goto skip;
            if (block == yes && i->type == nir_instr_type_tex &&
                g2_same_explicit_tex(nir_instr_as_tex(i), tex))
               earlier = nir_instr_as_tex(i);
         }
         if (!earlier)
            break;
         if (block == dst) {
            nir_builder b = nir_builder_at(nir_after_block(yes));
            nir_def *value = nir_channel(&b, &earlier->def, channel);
            b.cursor = nir_before_block(join);
            return nir_if_phi(&b, value, fallback);
         }
      }
   skip:;
   }
   return NULL;
}

static bool
g2_reuse_guarded_tex(nir_shader *nir)
{
   const bool compute = nir->info.stage == MESA_SHADER_COMPUTE;
   if ((!compute && nir->info.writes_memory) || nir->info.uses_memory_barrier ||
       nir->info.uses_control_barrier)
      return false;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool progress = false;
   struct {
      nir_def *cond, *result;
      nir_tex_instr *tex;
      nir_phi_src *fallback;
      unsigned channel;
   } seen[16];
   unsigned count = 0;

   nir_metadata_require(impl, nir_metadata_dominance);
   nir_foreach_block(block, impl) {
      nir_cf_node *prev = nir_cf_node_prev(&block->cf_node);
      if (!prev || prev->type != nir_cf_node_if || !nir_first_phi_in_block(block))
         continue;
      nir_if *branch = nir_cf_node_as_if(prev);
      nir_block *yes = nir_if_first_then_block(branch);
      nir_block *no = nir_if_first_else_block(branch);
      if (yes != nir_if_last_then_block(branch) || no != nir_if_last_else_block(branch) ||
          nir_block_ends_in_jump(yes) || nir_block_ends_in_jump(no))
         continue;

      nir_foreach_phi(phi, block) {
         if (phi->def.num_components != 1)
            continue;
         nir_alu_instr *mov = nir_src_as_alu(nir_phi_get_src_from_block(phi, yes)->src);
         if (!mov || mov->op != nir_op_mov)
            continue;
         nir_tex_instr *tex = nir_src_as_tex(mov->src[0].src);
         if (!tex || tex->instr.block != yes || tex->op != nir_texop_txl ||
             tex->is_sparse || tex->texture_non_uniform || tex->sampler_non_uniform)
            continue;
         int handle = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);
         if (handle < 0 || !nir_src_is_const(tex->src[handle].src))
            continue;
         nir_phi_src *fallback = nir_phi_get_src_from_block(phi, no);
         unsigned channel = mov->src[0].swizzle[0];
         if (compute) {
            nir_def *value = g2_find_previous_sample(branch, tex, channel, fallback->src.ssa);
            if (value) {
               nir_def_rewrite_uses(&phi->def, value);
               progress = true;
            }
            continue;
         }

         unsigned i;
         for (i = 0; i < count; i++) {
            if (seen[i].cond == branch->condition.ssa && seen[i].channel == channel &&
                seen[i].result->bit_size == phi->def.bit_size &&
                nir_block_dominates(nir_def_block(seen[i].result), block) &&
                g2_same_tex_input(seen[i].fallback->src, fallback->src) &&
                g2_same_explicit_tex(seen[i].tex, tex)) {
               nir_def_rewrite_uses(&phi->def, seen[i].result);
               progress = true;
               break;
            }
         }
         if (i == count && count < ARRAY_SIZE(seen))
            seen[count++] = (__typeof__(seen[0])){branch->condition.ssa, &phi->def, tex,
                                                  fallback, channel};
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

static bool
g2_hoist_live_out(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool progress = false;
   nir_metadata_require(impl, nir_metadata_control_flow | nir_metadata_loop_analysis,
                        nir->options->force_indirect_unrolling,
                        nir->options->force_indirect_unrolling_sampler);

   nir_foreach_block(header, impl) {
      nir_cf_node *node = header->cf_node.parent;
      if (node->type != nir_cf_node_loop)
         continue;
      nir_loop *loop = nir_cf_node_as_loop(node);
      if (header != nir_loop_first_block(loop) || nir_loop_has_continue_construct(loop))
         continue;
      if (!loop->info || !loop->info->exact_trip_count_known ||
          loop->info->max_trip_count < 4)
         continue;
      nir_block *pre = nir_loop_predecessor_block(loop);
      if (nir_block_ends_in_jump(pre) || nir_block_is_unreachable(pre))
         continue;

      bool nested = false;
      nir_foreach_block_in_cf_node(b, node) {
         if (b->cf_node.parent != node && b->cf_node.parent->type == nir_cf_node_loop) {
            nested = true;
            break;
         }
      }
      if (nested)
         continue;

      unsigned last = nir_loop_last_block(loop)->index;
      nir_instr *ops[64];
      uint64_t deps[64], move = 0;
      unsigned count = 0;
      nir_foreach_instr(instr, header) {
         if (count == ARRAY_SIZE(ops))
            break;
         uint64_t chain = BITFIELD64_BIT(count);
         if (instr->type == nir_instr_type_load_const) {
            ops[count] = instr;
            deps[count++] = chain;
            continue;
         }
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         if (alu->def.bit_size != 32 || alu->def.num_components != 1)
            continue;
         switch (alu->op) {
         case nir_op_fadd:
         case nir_op_fmul:
         case nir_op_ffma:
         case nir_op_frcp:
         case nir_op_fneg:
         case nir_op_fabs:
            break;
         default:
            continue;
         }

         bool invariant = true;
         for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) {
            nir_def *src = alu->src[i].src.ssa;
            if (nir_block_dominates(nir_def_block(src), pre))
               continue;
            unsigned j = 0;
            while (j < count && ops[j] != nir_def_instr(src))
               j++;
            if (j == count) {
               invariant = false;
               break;
            }
            chain |= deps[j];
         }
         if (!invariant)
            continue;
         ops[count] = instr;
         deps[count++] = chain;
         nir_foreach_use(use, &alu->def) {
            if (nir_src_use_instr(use)->block->index > last) {
               move |= chain;
               break;
            }
         }
      }
      if (util_bitcount64(move) < 4)
         continue;
      for (unsigned i = 0; i < count; i++) {
         if (move & BITFIELD64_BIT(i)) {
            nir_instr_move(nir_before_cf_node(node), ops[i]);
            progress = true;
         }
      }
   }

   return nir_progress(progress, impl, nir_metadata_control_flow);
}

static bool
g2_index_op_one(nir_alu_instr *a, nir_op op, nir_def *index)
{
   return a->op == op && a->def.num_components == 1 &&
          a->src[0].src.ssa == index && nir_src_is_const(a->src[1].src) &&
          nir_alu_src_as_uint(a->src[1]) == 1;
}

static bool
g2_pair_shared_iterations(nir_shader *nir, nir_loop *loop)
{
   if (nir_loop_has_continue_construct(loop) || loop->control == nir_loop_control_dont_unroll)
      return false;
   nir_block *head = nir_loop_first_block(loop), *tail = nir_loop_last_block(loop);
   nir_block *pre = nir_loop_predecessor_block(loop);
   if (nir_block_num_preds(head) != 2 || !nir_block_has_pred(head, pre) ||
       !nir_block_has_pred(head, tail) || nir_block_is_unreachable(pre))
      return false;

   nir_if *exit = nir_block_get_following_if(head);
   if (!exit || nir_cf_node_next(&exit->cf_node) != &tail->cf_node ||
       nir_if_first_then_block(exit) != nir_if_last_then_block(exit) ||
       nir_if_first_else_block(exit) != nir_if_last_else_block(exit) ||
       nir_block_first_instr(nir_if_first_else_block(exit)) || nir_block_first_instr(tail))
      return false;
   nir_block *stop = nir_if_first_then_block(exit);
   if (!nir_block_ends_in_break(stop) || nir_block_first_instr(stop) != nir_block_last_instr(stop))
      return false;

   nir_alu_instr *test = nir_def_as_alu_or_null(exit->condition.ssa);
   if (!test || test->instr.block != head || !nir_def_only_used_by_if(&test->def) ||
       test->op != nir_op_uge || !nir_src_is_const(test->src[1].src) ||
       test->src[0].src.ssa->bit_size != 32 || test->src[0].src.ssa->num_components != 1)
      return false;
   unsigned length = nir_alu_src_as_uint(test->src[1]);
   if (!(length & 1) || length < 5 || length > 127)
      return false;
   nir_alu_instr *inc = nir_def_as_alu_or_null(test->src[0].src.ssa);
   if (!inc || inc->op != nir_op_iadd || inc->instr.block != head)
      return false;
   nir_def *index = inc->src[0].src.ssa;
   nir_phi_instr *iv = nir_def_as_phi_or_null(index);
   if (!iv || iv->instr.block != head || index->num_components != 1 ||
       !g2_index_op_one(inc, nir_op_iadd, index) ||
       nir_phi_get_src_from_block(iv, tail)->src.ssa != &inc->def)
      return false;
   nir_src *start = &nir_phi_get_src_from_block(iv, pre)->src;
   if (!nir_src_is_const(*start) || nir_src_as_uint(*start) != 0)
      return false;

   nir_alu_instr *pair = NULL, *parity = NULL;
   nir_intrinsic_instr *load = NULL;
   unsigned count = 0;
   nir_foreach_instr(I, head) {
      if (++count > 130)
         return false;
      switch (I->type) {
      case nir_instr_type_phi:
      case nir_instr_type_load_const:
         break;
      case nir_instr_type_alu: {
         nir_alu_instr *a = nir_instr_as_alu(I);
         if (g2_index_op_one(a, nir_op_ushr, index))
            pair = a;
         if (g2_index_op_one(a, nir_op_iand, index))
            parity = a;
         break;
      }
      case nir_instr_type_intrinsic:
         if (load)
            return false;
         load = nir_instr_as_intrinsic(I);
         if (load->intrinsic != nir_intrinsic_load_shared || nir_intrinsic_access(load))
            return false;
         break;
      default:
         return false;
      }
   }
   if (!pair || !parity || !load)
      return false;

   nir_def *addr = load->src[0].ssa;
   while (addr != &pair->def) {
      nir_alu_instr *a = nir_def_as_alu_or_null(addr);
      if (!a || a->instr.block != head ||
          (a->op != nir_op_ishl && a->op != nir_op_iadd && a->op != nir_op_imul))
         return false;
      nir_def *x = a->src[0].src.ssa, *y = a->src[1].src.ssa;
      if (nir_def_instr(y)->block != head || nir_src_is_const(a->src[1].src))
         addr = x;
      else if (nir_def_instr(x)->block != head || nir_src_is_const(a->src[0].src))
         addr = y;
      else
         return false;
   }

   struct hash_table ht;
   _mesa_pointer_hash_table_init(&ht, NULL);
   nir_builder b = nir_builder_at(nir_after_block(tail));
   nir_foreach_instr(I, head) {
      if (I->type == nir_instr_type_phi) {
         nir_phi_instr *p = nir_instr_as_phi(I);
         _mesa_hash_table_insert(&ht, &p->def, nir_phi_get_src_from_block(p, tail)->src.ssa);
      } else if (I == &parity->instr) {
         _mesa_hash_table_insert(&ht, &parity->def, nir_imm_int(&b, 1));
      } else if (I->type == nir_instr_type_alu && I != &pair->instr && I != &test->instr) {
         nir_alu_instr *a = nir_instr_as_alu(I);
         for (unsigned i = 0; i < nir_op_infos[a->op].num_inputs; i++) {
            if (_mesa_hash_table_search(&ht, a->src[i].src.ssa)) {
               nir_builder_instr_insert(&b, nir_instr_clone_deep(nir, I, &ht));
               break;
            }
         }
      }
   }

   nir_foreach_phi(p, head) {
      nir_phi_src *back = nir_phi_get_src_from_block(p, tail);
      struct hash_entry *entry = _mesa_hash_table_search(&ht, back->src.ssa);
      if (entry)
         nir_src_rewrite(&back->src, entry->data);
   }
   _mesa_hash_table_fini(&ht, NULL);

   b.cursor = nir_before_instr(&parity->instr);
   nir_def_rewrite_uses(&parity->def, nir_imm_int(&b, 0));
   return true;
}

static bool
g2_pair_shared(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool progress = false;
   nir_metadata_require(impl, nir_metadata_control_flow);
   nir_foreach_block(block, impl) {
      nir_loop *loop = nir_block_get_following_loop(block);
      if (loop)
         progress |= g2_pair_shared_iterations(nir, loop);
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

struct g2_shared_tail {
   nir_block *arm[2];
   nir_def *index[2];
   nir_def *def[16][2];
   nir_src *varying[8];
   unsigned count, loads, num_varying;
};

static bool
g2_shared_arm(nir_block *block)
{
   unsigned loads = 0;
   nir_foreach_instr(instr, block) {
      if (instr->type == nir_instr_type_alu || instr->type == nir_instr_type_load_const)
         continue;
      if (instr->type != nir_instr_type_intrinsic)
         return false;
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      if (intr->intrinsic != nir_intrinsic_load_shared || nir_intrinsic_access(intr))
         return false;
      loads++;
   }
   return loads != 0;
}

static bool
g2_shared_tail_match(struct g2_shared_tail *t, nir_src *left, nir_src *right,
                     unsigned depth)
{
   nir_def *a = left->ssa, *b = right->ssa;

   if (a == b)
      return true;
   if (depth >= ARRAY_SIZE(t->def) || a->num_components != b->num_components ||
       a->bit_size != b->bit_size)
      return false;

   for (unsigned i = 0; i < t->count; ++i) {
      if (t->def[i][0] == a || t->def[i][1] == b)
         return t->def[i][0] == a && t->def[i][1] == b;
   }

   if (t->index[0] == a || t->index[1] == b)
      goto index;

   nir_instr *x = nir_def_instr(a), *y = nir_def_instr(b);
   if (x->block != t->arm[0] || y->block != t->arm[1] || x->type != y->type)
      goto index;

   if (x->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *p = nir_instr_as_intrinsic(x), *q = nir_instr_as_intrinsic(y);
      if (memcmp(p->const_index, q->const_index, sizeof(p->const_index)) ||
          !g2_shared_tail_match(t, &p->src[0], &q->src[0], depth + 1))
         return false;
      t->loads++;
      if (t->loads > 1)
         return false;
   } else if (x->type == nir_instr_type_alu) {
      nir_alu_instr *p = nir_instr_as_alu(x), *q = nir_instr_as_alu(y);
      if (p->op != q->op || p->no_signed_wrap != q->no_signed_wrap ||
          p->no_unsigned_wrap != q->no_unsigned_wrap || p->fp_math_ctrl != q->fp_math_ctrl)
         goto index;
      switch (p->op) {
      case nir_op_iadd:
      case nir_op_iand:
      case nir_op_ixor:
      case nir_op_ishl:
      case nir_op_ushr:
      case nir_op_ieq:
      case nir_op_ine:
      case nir_op_unpack_32_2x16:
      case nir_op_f2f32:
      case nir_op_bcsel:
         break;
      default:
         goto index;
      }
      for (unsigned i = 0; i < nir_op_infos[p->op].num_inputs; i++) {
         if (memcmp(p->src[i].swizzle, q->src[i].swizzle,
                    nir_ssa_alu_instr_src_components(p, i) * sizeof(p->src[i].swizzle[0])) ||
             !g2_shared_tail_match(t, &p->src[i].src, &q->src[i].src, depth + 1))
            return false;
      }
   } else {
      goto index;
   }

   if (t->count == ARRAY_SIZE(t->def))
      return false;
   t->def[t->count][0] = a;
   t->def[t->count++][1] = b;
   return true;

index:
   if ((t->index[0] && (t->index[0] != a || t->index[1] != b)) ||
       a->num_components != 1 || a->bit_size != 32 || t->num_varying == ARRAY_SIZE(t->varying))
      return false;
   t->varying[t->num_varying++] = left;
   t->index[0] = a;
   t->index[1] = b;
   return true;
}

static bool
g2_shared_tail_closed(const struct g2_shared_tail *t, nir_phi_instr *phi)
{
   for (unsigned i = 0; i < t->count; i++) {
      for (unsigned side = 0; side < 2; side++) {
         nir_foreach_use_including_if(src, t->def[i][side]) {
            if (nir_src_is_if(src))
               return false;
            nir_instr *user = nir_src_use_instr(src);
            if (user == &phi->instr)
               continue;
            unsigned j = i + 1;
            while (j < t->count && nir_def_instr(t->def[j][side]) != user)
               j++;
            if (j == t->count)
               return false;
         }
      }
   }
   return true;
}

static bool
g2_shared_select(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool progress = false;

   nir_foreach_block(block, impl) {
      nir_cf_node *prev = nir_cf_node_prev(&block->cf_node);
      if (!prev || prev->type != nir_cf_node_if || !nir_first_phi_in_block(block))
         continue;
      nir_if *branch = nir_cf_node_as_if(prev);
      nir_block *yes = nir_if_first_then_block(branch);
      nir_block *no = nir_if_first_else_block(branch);
      if (yes != nir_if_last_then_block(branch) || no != nir_if_last_else_block(branch) ||
          !g2_shared_arm(yes) || !g2_shared_arm(no))
         continue;

      nir_foreach_phi_safe(phi, block) {
         struct g2_shared_tail t = {.arm = {yes, no}};
         nir_src *a = &nir_phi_get_src_from_block(phi, yes)->src;
         nir_src *b = &nir_phi_get_src_from_block(phi, no)->src;
         if (!g2_shared_tail_match(&t, a, b, 0) || !t.loads || !t.index[0] ||
             !g2_shared_tail_closed(&t, phi))
            continue;

         nir_builder build = nir_builder_at(nir_before_block(block));
         nir_def *index = nir_if_phi(&build, t.index[0], t.index[1]);
         for (unsigned i = 0; i < t.num_varying; i++)
            nir_src_rewrite(t.varying[i], index);
         nir_def_rewrite_uses(&phi->def, a->ssa);
         nir_instr_remove(&phi->instr);
         for (unsigned i = t.count; i-- > 0;) {
            nir_instr *instr = nir_def_instr(t.def[i][0]);
            nir_instr_move(nir_after_phis(block), instr);
            nir_instr_remove(nir_def_instr(t.def[i][1]));
         }
         progress = true;
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* The rest of the late optimizations, from global code motion on. With value_number, equal
 * values computed in sibling blocks are also merged at the nearest block that dominates them.
 * This has to run before booleans are lowered to their bit size: the loop analysis global code
 * motion asks for does not know the lowered comparisons. */
static void
bi_optimize_late_gcm(nir_shader *nir, unsigned arch, bool value_number)
{
   bool late_algebraic = false, uniform_select = false;

   if (arch == 15 && nir->info.stage == MESA_SHADER_FRAGMENT && !bi_use_kraid(nir, arch)) {
      bool reused = false;
      NIR_PASS(reused, nir, g2_reuse_guarded_tex);
      if (reused) {
         NIR_PASS(_, nir, nir_opt_dce);
         NIR_PASS(_, nir, nir_opt_dead_cf);
      }
   }

   /* Hoist loop-invariant code out of loops */
   NIR_PASS(_, nir, nir_opt_gcm, value_number);
   if (arch == 15 && nir->info.stage == MESA_SHADER_COMPUTE && !nir->info.internal &&
       (pan_g2_gcm_vn() & BITFIELD_BIT(10)) && !bi_use_kraid(nir, arch)) {
      bool reused = false;
      NIR_PASS(reused, nir, g2_reuse_guarded_tex);
      if (reused) {
         NIR_PASS(_, nir, nir_opt_dce);
         NIR_PASS(_, nir, nir_opt_dead_cf);
         NIR_PASS(_, nir, nir_opt_cse);
         NIR_PASS(_, nir, nir_opt_dce);
      }
   }

   if (arch == 15 && nir->info.stage == MESA_SHADER_COMPUTE && !nir->info.internal &&
       (pan_g2_gcm_vn() & BITFIELD_BIT(9)) && !nir->info.uses_control_barrier &&
       !nir->info.uses_memory_barrier && !bi_use_kraid(nir, arch)) {
      NIR_PASS(_, nir, g2_hoist_live_out);

      if ((pan_g2_gcm_vn() & BITFIELD_BIT(8)) && nir->info.shared_size) {
         bool paired = false;
         NIR_PASS(paired, nir, g2_pair_shared);
         if (paired) {
            NIR_PASS(_, nir, nir_opt_constant_folding);
            NIR_PASS(_, nir, nir_opt_algebraic);
            NIR_PASS(_, nir, nir_opt_copy_prop);
         }
      }
   }

   if (arch == 15 && nir->info.stage == MESA_SHADER_COMPUTE && nir->info.shared_size &&
       !nir->info.internal && (pan_g2_gcm_vn() & BITFIELD_BIT(15)) && !bi_use_kraid(nir, arch)) {
      bool merged = false;
      NIR_PASS(merged, nir, g2_shared_select);
      if (merged) {
         NIR_PASS(_, nir, nir_opt_cse);
         NIR_PASS(_, nir, nir_opt_dce);
         NIR_PASS(_, nir, nir_opt_dead_cf);
      }
   }

   NIR_PASS(_, nir, nir_opt_dce);
   if (arch >= 15 && pan_g2_empty_if())
      NIR_PASS(_, nir, g2_flatten_empty_ifs);
   if (arch >= 15)
      NIR_PASS(uniform_select, nir, pan_nir_g2_uniform_select);

   const unsigned latency =
      arch >= 15 && nir->info.stage == MESA_SHADER_VERTEX ? pan_g2_latency() : 0;
   if (latency & BITFIELD_BIT(3)) {
      const nir_opt_peephole_select_options opts = {
         .limit = 16,
         .expensive_alu_ok = true,
      };
      NIR_PASS(_, nir, nir_opt_peephole_select, &opts);
   }

   if (arch == 15 && nir->info.stage == MESA_SHADER_COMPUTE &&
       (pan_g2_gcm_vn() & BITFIELD_BIT(6)) && !bi_use_kraid(nir, arch))
      NIR_PASS(_, nir, g2_short_circuit_gather);
   if (arch == 15 && nir->info.stage == MESA_SHADER_FRAGMENT &&
       nir->info.fs.uses_discard && !bi_use_kraid(nir, arch)) {
      const nir_opt_peephole_select_options opts = {.limit = 0, .discard_ok = true};
      NIR_PASS(_, nir, nir_opt_peephole_select, &opts);
   }
   NIR_PASS(_, nir, pan_nir_lower_bool_to_bitsize);
   NIR_PASS(_, nir, nir_lower_alu_width, bi_vectorize_filter, &arch);
   NIR_PASS(_, nir, nir_opt_vectorize, bi_vectorize_filter, &arch);

   /* Prepass to simplify instruction selection */
   bool late_algebraic_progress = true;
   while (late_algebraic_progress) {
      late_algebraic_progress = false;
      NIR_PASS(late_algebraic_progress, nir, bifrost_nir_lower_algebraic_late,
               arch, bi_use_kraid(nir, arch));
      late_algebraic |= late_algebraic_progress;
   }

   while (late_algebraic) {
      late_algebraic = false;
      NIR_PASS(late_algebraic, nir, nir_opt_algebraic_late);
      NIR_PASS(_, nir, nir_lower_alu_width, bi_vectorize_filter, &arch);
      NIR_PASS(_, nir, nir_opt_constant_folding);
      NIR_PASS(_, nir, nir_opt_copy_prop);
      if (arch == 15)
         NIR_PASS(_, nir, nir_opt_dead_cf);
      NIR_PASS(_, nir, nir_opt_dce);
      NIR_PASS(_, nir, nir_opt_cse);
   }

   if (arch == 15 && nir->info.stage == MESA_SHADER_COMPUTE &&
       (pan_g2_gcm_vn() & BITFIELD_BIT(11)) && !bi_use_kraid(nir, arch)) {
      bool shared = false;
      NIR_PASS(shared, nir, g2_share_limit);
      if (shared)
         NIR_PASS(_, nir, nir_opt_dce);
   }

   /* Backend scheduler is purely local, so do some global optimizations
    * to reduce register pressure. */
   const nir_move_options move =
      (latency & BITFIELD_BIT(4))
         ? nir_move_all & ~(nir_move_load_ubo | nir_move_load_input | nir_move_load_ssbo |
                            nir_move_load_global)
         : nir_move_all | (uniform_select ? nir_move_load_global_constant : 0);
   NIR_PASS(_, nir, nir_opt_sink, move);
   NIR_PASS(_, nir, nir_opt_move, move);

   /* We might lower attribute, varying, and image indirects. Use the
    * gathered info to skip the extra analysis in the happy path. */
   bool any_indirects =
      nir->info.inputs_read_indirectly || nir->info.outputs_read_indirectly ||
      nir->info.outputs_written_indirectly ||
      nir->info.patch_inputs_read_indirectly ||
      nir->info.patch_outputs_read_indirectly ||
      nir->info.patch_outputs_written_indirectly || nir->info.images_used[0];

   if (any_indirects) {
      nir_divergence_analysis(nir);
      NIR_PASS(_, nir, bi_lower_divergent_indirects, pan_subgroup_size(arch));
   }
}

void
bifrost_preprocess_nir(nir_shader *nir, unsigned arch)
{
   MESA_TRACE_FUNC();

   NIR_PASS(_, nir, nir_split_var_copies);

   /* The DISCARD instruction just flags the thread as discarded, but the
    * actual termination only happens when all threads in the quad are
    * discarded, or when an instruction with a .discard flow is
    * encountered (Valhall) or when a clause with a .terminate_discarded_thread
    * is reached (Bifrost).
    * We could do without nir_lower_terminate_to_demote(), but this allows
    * for extra dead-code elimination when code sections are detected as
    * being unused after a termination is crossed.
    */
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      NIR_PASS(_, nir, nir_lower_terminate_to_demote);
   } else if (nir->info.stage == MESA_SHADER_VERTEX) {
      if (arch <= 7)
         NIR_PASS(_, nir, pan_nir_lower_vertex_id);
   }

   /* Ensure that halt are translated to returns and get rid of them */
   NIR_PASS(_, nir, nir_lower_halt_to_return);
   NIR_PASS(_, nir, nir_lower_returns);

   /* Get rid of any global vars before we lower to scratch. */
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);

   bi_optimize_loop(nir, arch, true /* allow_copies */);

   NIR_PASS(_, nir, nir_lower_var_copies);
}

static bool
bi_lower_subgroups(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   unsigned int arch = *(unsigned *)data;

   b->cursor = nir_before_instr(&intr->instr);

   nir_def *val = NULL;
   switch (intr->intrinsic) {
   case nir_intrinsic_vote_any:
      val = nir_ine_imm(b, nir_ballot(b, 1, 32, intr->src[0].ssa), 0);
      break;

   case nir_intrinsic_vote_all:
      val = nir_ieq_imm(b, nir_ballot(b, 1, 32, nir_inot(b, intr->src[0].ssa)), 0);
      break;

   case nir_intrinsic_last_invocation:
      val = nir_ufind_msb(b, nir_ballot(b, 1, 32, nir_imm_true(b)));
      break;

   case nir_intrinsic_load_subgroup_id: {
      nir_def *local_id = nir_load_local_invocation_id(b);
      nir_def *local_size = nir_load_workgroup_size(b);
      /* local_id.x + local_size.x * (local_id.y + local_size.y * local_id.z) */
      nir_def *flat_local_id =
         nir_iadd(b,
            nir_channel(b, local_id, 0),
            nir_imul(b,
               nir_channel(b, local_size, 0),
               nir_iadd(b,
                  nir_channel(b, local_id, 1),
                  nir_imul(b,
                     nir_channel(b, local_size, 1),
                     nir_channel(b, local_id, 2)))));
      /*
       * nir_udiv_imm with a power of two divisor, which pan_subgroup_size is,
       * will construct a right shift instead of an udiv.
       */
      val = nir_udiv_imm(b, flat_local_id, pan_subgroup_size(arch));
      break;
   }

   case nir_intrinsic_load_subgroup_size:
      val = nir_imm_int(b, pan_subgroup_size(arch));
      break;

   case nir_intrinsic_load_num_subgroups: {
      uint32_t subgroup_size = pan_subgroup_size(arch);
      assert(!b->shader->info.workgroup_size_variable);
      uint32_t workgroup_size =
         b->shader->info.workgroup_size[0] *
         b->shader->info.workgroup_size[1] *
         b->shader->info.workgroup_size[2];
      uint32_t num_subgroups = DIV_ROUND_UP(workgroup_size, subgroup_size);
      val = nir_imm_int(b, num_subgroups);
      break;
   }

   default:
      return false;
   }

   nir_def_rewrite_uses(&intr->def, val);
   return true;
}

/* PAN_G2_QUAD_CLPER: quad swaps, quad broadcasts of a constant lane and shuffle_xor by a constant below
 * four stay inside the quad, and CLPER does each of them in one instruction. nir_lower_subgroups
 * would make a loop over the active lanes out of every one. This leaves 32-bit scalar quad
 * intrinsics for the backend. */
static nir_def *
g2_quad_op_32(nir_builder *b, nir_def *x, unsigned lane, bool swap)
{
   if (!swap)
      return nir_quad_broadcast(b, x, nir_imm_int(b, lane));

   return lane == 1   ? nir_quad_swap_horizontal(b, x)
          : lane == 2 ? nir_quad_swap_vertical(b, x)
                      : nir_quad_swap_diagonal(b, x);
}

static bool
g2_lower_quad_ops(nir_builder *b, nir_intrinsic_instr *intr, UNUSED void *data)
{
   unsigned lane;
   bool swap = true;

   switch (intr->intrinsic) {
   case nir_intrinsic_shuffle_xor:
      if (!nir_src_is_const(intr->src[1]) || nir_src_as_uint(intr->src[1]) > 3)
         return false;
      lane = nir_src_as_uint(intr->src[1]);
      break;
   case nir_intrinsic_quad_broadcast:
      if (!nir_src_is_const(intr->src[1]))
         return false;
      lane = nir_src_as_uint(intr->src[1]) & 3;
      swap = false;
      break;
   case nir_intrinsic_quad_swap_horizontal:
      lane = 1;
      break;
   case nir_intrinsic_quad_swap_vertical:
      lane = 2;
      break;
   case nir_intrinsic_quad_swap_diagonal:
      lane = 3;
      break;
   default:
      return false;
   }

   b->cursor = nir_before_instr(&intr->instr);

   nir_def *src = intr->src[0].ssa;
   nir_def *comps[NIR_MAX_VEC_COMPONENTS];

   for (unsigned c = 0; c < src->num_components; ++c) {
      nir_def *x = nir_channel(b, src, c);

      if (swap && lane == 0) {
         comps[c] = x;
      } else if (src->bit_size == 64) {
         comps[c] = nir_pack_64_2x32_split(
            b, g2_quad_op_32(b, nir_unpack_64_2x32_split_x(b, x), lane, swap),
            g2_quad_op_32(b, nir_unpack_64_2x32_split_y(b, x), lane, swap));
      } else if (src->bit_size == 1) {
         comps[c] = nir_i2b(b, g2_quad_op_32(b, nir_b2i32(b, x), lane, swap));
      } else if (src->bit_size == 32) {
         comps[c] = g2_quad_op_32(b, x, lane, swap);
      } else {
         comps[c] = nir_u2uN(b, g2_quad_op_32(b, nir_u2u32(b, x), lane, swap), src->bit_size);
      }
   }

   nir_def_replace(&intr->def, nir_vec(b, comps, src->num_components));
   return true;
}

/* CLPER on v15 takes one lane number for the whole subgroup: with a different one in each lane it uses
 * the OR of them all. The lane operations let each lane still read from another one. */
#define G2_LANES 16

enum g2_lane_op {
   G2_LANE_NONE = 0,   /* the lane B */
   G2_LANE_XOR = 1,    /* the lane id ^ B */
   G2_LANE_ROTATE = 4, /* the lane (id + B) & 15; 3 is the same without the wrap */
};

enum g2_inactive {
   G2_INACTIVE_ZERO = 0,
   G2_INACTIVE_UMAX = 1,
   G2_INACTIVE_ONE = 2,
   G2_INACTIVE_SMIN = 4,
   G2_INACTIVE_SMAX = 5,
   G2_INACTIVE_F1 = 10,
   G2_INACTIVE_NEG_INF = 12,
   G2_INACTIVE_INF = 13,
};

static nir_def *
g2_clper(nir_builder *b, nir_def *x, unsigned lane, enum g2_lane_op op, unsigned inactive)
{
   return nir_clper_pan(b, x, nir_imm_int(b, lane), .base = op | (inactive << 4));
}

/* What an inactive lane has to give so that it does not count, and the same as a value. */
static bool
g2_scan_identity(nir_op op, unsigned *inactive, uint32_t *value)
{
   static const uint32_t values[] = {
      [G2_INACTIVE_ZERO] = 0, [G2_INACTIVE_UMAX] = ~0u, [G2_INACTIVE_ONE] = 1,
      [G2_INACTIVE_SMIN] = 0x80000000, [G2_INACTIVE_SMAX] = 0x7fffffff,
      [G2_INACTIVE_F1] = 0x3f800000, [G2_INACTIVE_NEG_INF] = 0xff800000,
      [G2_INACTIVE_INF] = 0x7f800000,
   };

   switch (op) {
   case nir_op_iadd: case nir_op_umax: case nir_op_ior: case nir_op_ixor:
      *inactive = G2_INACTIVE_ZERO; break;
   case nir_op_umin: case nir_op_iand:
      *inactive = G2_INACTIVE_UMAX; break;
   case nir_op_imul:
      *inactive = G2_INACTIVE_ONE; break;
   case nir_op_imax: case nir_op_fadd: /* -0.0 */
      *inactive = G2_INACTIVE_SMIN; break;
   case nir_op_imin:
      *inactive = G2_INACTIVE_SMAX; break;
   case nir_op_fmul:
      *inactive = G2_INACTIVE_F1; break;
   case nir_op_fmax:
      *inactive = G2_INACTIVE_NEG_INF; break;
   case nir_op_fmin:
      *inactive = G2_INACTIVE_INF; break;
   default:
      return false;
   }
   *value = values[*inactive];
   return true;
}

/* 32-bit reductions and scans over the whole subgroup: log2 steps when every lane is active, else one
 * lane after the other, in which an inactive one gives the identity. */
static bool
g2_lower_scan(nir_builder *b, nir_intrinsic_instr *intr, UNUSED void *data)
{
   if (intr->intrinsic != nir_intrinsic_reduce && intr->intrinsic != nir_intrinsic_inclusive_scan &&
       intr->intrinsic != nir_intrinsic_exclusive_scan)
      return false;

   const nir_op op = nir_intrinsic_reduction_op(intr);
   const bool reduce = intr->intrinsic == nir_intrinsic_reduce;
   const bool inclusive = intr->intrinsic == nir_intrinsic_inclusive_scan;
   const unsigned cluster = reduce ? nir_intrinsic_cluster_size(intr) : 0;
   unsigned inactive;
   uint32_t identity;

   if (intr->def.bit_size != 32 || (cluster && cluster < G2_LANES) ||
       !g2_scan_identity(op, &inactive, &identity))
      return false;

   const unsigned n = intr->def.num_components;
   nir_def *full[NIR_MAX_VEC_COMPONENTS], *part[NIR_MAX_VEC_COMPONENTS];

   b->cursor = nir_before_instr(&intr->instr);
   b->fp_math_ctrl = nir_fp_no_fast_math;
   nir_def *id = nir_load_subgroup_invocation(b);
   nir_def *all = nir_ieq_imm(b, nir_ballot(b, 1, 32, nir_imm_true(b)), BITFIELD_MASK(G2_LANES));

   nir_if *nif = nir_push_if(b, all);
   for (unsigned c = 0; c < n; c++) {
      nir_def *x = nir_channel(b, intr->src[0].ssa, c);

      for (unsigned i = 1; i < G2_LANES; i *= 2) {
         if (reduce) {
            x = nir_build_alu2(b, op, x, g2_clper(b, x, i, G2_LANE_XOR, inactive));
         } else {
            nir_def *y = nir_build_alu2(b, op, nir_shuffle_up(b, x, nir_imm_int(b, i)), x);
            x = nir_bcsel(b, nir_uge_imm(b, id, i), y, x);
         }
      }
      if (!reduce && !inclusive)
         x = nir_bcsel(b, nir_uge_imm(b, id, 1), nir_shuffle_up(b, x, nir_imm_int(b, 1)),
                       nir_imm_int(b, identity));
      full[c] = x;
   }
   nir_push_else(b, nif);
   for (unsigned c = 0; c < n; c++) {
      nir_def *x = nir_channel(b, intr->src[0].ssa, c);
      nir_def *sum = nir_imm_int(b, identity), *res = sum;

      for (unsigned i = 0; i < G2_LANES; i++) {
         nir_def *next = nir_build_alu2(b, op, sum, g2_clper(b, x, i, G2_LANE_NONE, inactive));
         if (!reduce)
            res = nir_bcsel(b, nir_ieq_imm(b, id, i), inclusive ? next : sum, res);
         sum = next;
      }
      part[c] = reduce ? sum : res;
   }
   nir_pop_if(b, nif);

   for (unsigned c = 0; c < n; c++)
      full[c] = nir_if_phi(b, full[c], part[c]);
   nir_def_replace(&intr->def, nir_vec(b, full, n));
   return true;
}

/* Shuffles of scalars, after nir_lower_subgroups. */
static bool
g2_lower_shuffle(nir_builder *b, nir_intrinsic_instr *intr, UNUSED void *data)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_shuffle:
   case nir_intrinsic_shuffle_xor:
   case nir_intrinsic_shuffle_up:
   case nir_intrinsic_shuffle_down:
      break;
   default:
      return false;
   }

   b->cursor = nir_before_instr(&intr->instr);
   assert(intr->def.num_components == 1 && intr->def.bit_size <= 32);

   const unsigned bits = intr->def.bit_size;
   nir_def *x = nir_u2u32(b, intr->src[0].ssa), *lane = intr->src[1].ssa, *res = NULL;
   nir_def *id = nir_load_subgroup_invocation(b);

   if (intr->intrinsic == nir_intrinsic_shuffle_xor && nir_src_is_const(intr->src[1])) {
      res = g2_clper(b, x, nir_src_as_uint(intr->src[1]) & (G2_LANES - 1), G2_LANE_XOR, 0);
   } else if (intr->intrinsic == nir_intrinsic_shuffle_up && nir_src_is_const(intr->src[1])) {
      /* What comes from below lane 0 is undefined. */
      res = g2_clper(b, x, -nir_src_as_uint(intr->src[1]) & (G2_LANES - 1), G2_LANE_ROTATE, 0);
   } else if (intr->intrinsic == nir_intrinsic_shuffle_down && nir_src_is_const(intr->src[1])) {
      res = g2_clper(b, x, nir_src_as_uint(intr->src[1]) & (G2_LANES - 1), G2_LANE_ROTATE, 0);
   } else if (intr->intrinsic == nir_intrinsic_shuffle_xor) {
      lane = nir_ixor(b, id, lane);
   } else if (intr->intrinsic == nir_intrinsic_shuffle_up) {
      lane = nir_isub(b, id, lane);
   } else if (intr->intrinsic == nir_intrinsic_shuffle_down) {
      lane = nir_iadd(b, id, lane);
   } else if (nir_src_is_const(intr->src[1])) {
      res = g2_clper(b, x, nir_src_as_uint(intr->src[1]) & (G2_LANES - 1), G2_LANE_NONE, 0);
   } else {
      /* The usual way to write shuffle_xor in HLSL */
      nir_scalar s = nir_scalar_resolved(lane, 0);
      if (nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == nir_op_ixor) {
         for (unsigned i = 0; i < 2 && !res; i++) {
            nir_scalar k = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, i));
            nir_scalar o = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, !i));
            if (nir_scalar_is_const(k) && nir_scalar_is_intrinsic(o) &&
                nir_scalar_intrinsic_op(o) == nir_intrinsic_load_subgroup_invocation)
               res = g2_clper(b, x, nir_scalar_as_uint(k) & (G2_LANES - 1), G2_LANE_XOR, 0);
         }
      }
   }

   if (!res) {
      /* Any lane from any lane: read them all and keep the right one. */
      res = nir_imm_int(b, 0);
      for (unsigned i = 0; i < G2_LANES; i++)
         res = nir_bcsel(b, nir_ieq_imm(b, lane, i), g2_clper(b, x, i, G2_LANE_NONE, 0), res);
   }

   nir_def_replace(&intr->def, nir_u2uN(b, res, bits));
   return true;
}

/* Workgroups may be merged if the structure of the workgroup is not software
 * visible. This is true if neither shared memory nor BARRIER instructions nor
 * subgroups are used. The hardware may be able to optimize compute shaders
 * that set this flag.
 *
 * From the vulkan spec version 1.4.317 section 9.25.8:
 *
 *    "For shaders that have defined workgroups, each invocation in a subgroup
 *     must be in the same local workgroup."
 */
bool
valhall_can_merge_workgroups(nir_shader *nir)
{
   if (nir->info.shared_size != 0)
      return false;

   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;

            /* We only emit BARRIER instructions for workgroup execution
             * barriers. For subgroup execution barriers, the only consequence
             * of merging workgroups is that the scope may be larger, which is
             * allowed. */
            nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
            if (intrin->intrinsic == nir_intrinsic_barrier &&
                nir_intrinsic_execution_scope(intrin) == SCOPE_WORKGROUP)
               return false;

            /* This is in nir->info.uses_wide_subgroups, but we don't want to
             * force an extra nir_gather_shader_info call. */
            if (nir_intrinsic_has_semantic(intrin, NIR_INTRINSIC_SUBGROUP))
               return false;

            /* load_subgroup_invocation allows observing merged workgroups
             * because the first thread in the workgroup may have a nonzero
             * subgroup invocation and so on. We don't have to care about
             * load_subgroup_id, because we implement it by dividing the local
             * invocation id, so it doesn't care what the actual subgroup
             * layout is in hw.
             *
             * Note that these intrinsics do not have NIR_INTRINSIC_SUBGROUP
             * because they do not perform any communication with other
             * subgroup threads. */
            if (intrin->intrinsic == nir_intrinsic_load_subgroup_invocation)
               return false;
         }
      }
   }

   return true;
}

static bool
bi_lower_load_output(nir_builder *b, nir_intrinsic_instr *intr,
                     UNUSED void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_output)
      return false;

   unsigned loc = nir_intrinsic_io_semantics(intr).location;
   assert(loc >= FRAG_RESULT_DATA0);
   unsigned rt = loc - FRAG_RESULT_DATA0;

   b->cursor = nir_before_instr(&intr->instr);

   nir_def *conversion = nir_load_rt_conversion_pan(
      b, .base = rt, .src_type = nir_intrinsic_dest_type(intr));

   nir_def *lowered = nir_load_tile_pan(
      b, intr->def.num_components, intr->def.bit_size,
      pan_nir_tile_location_sample(b, loc, nir_imm_int(b, 0)),
      pan_nir_tile_default_coverage(b),
      conversion, .dest_type = nir_intrinsic_dest_type(intr),
      .io_semantics = nir_intrinsic_io_semantics(intr));

   nir_def_rewrite_uses(&intr->def, lowered);
   return true;
}

static bool
bifrost_nir_lower_load_output(nir_shader *nir)
{
   assert(nir->info.stage == MESA_SHADER_FRAGMENT);

   return nir_shader_intrinsics_pass(
      nir, bi_lower_load_output,
      nir_metadata_control_flow, NULL);
}

static bool
bytes_can_straddle_boundary(unsigned bytes, unsigned align_mul,
                            unsigned align_off, unsigned boundary)
{
   /* addr = k*align_mul + align_off */
   assert(IS_POT(align_mul));
   assert(align_off < align_mul);
   assert(IS_POT(boundary));

   if (align_mul >= boundary)
      return (align_off % boundary) + bytes > boundary;
   else
      return align_off + bytes > align_mul;
}

static nir_mem_access_size_align
size_align_for_bytes(uint8_t bytes, uint8_t bit_size,
                     uint32_t align_mul, uint32_t align_off)
{
   /* Grab the largest power of two which divides bytes */
   assert(bytes != 0);
   uint8_t bytes_max_bit_size = 8 << (ffs(bytes) - 1);

   /* Clamp the bit size if needed */
   bit_size = MIN3(bit_size, bytes_max_bit_size, 64);

   return (nir_mem_access_size_align) {
      .num_components = (bytes * 8) / bit_size,
      .bit_size = bit_size,
      .align = nir_combined_align(align_mul, align_off),
      .shift = nir_mem_access_shift_method_scalar,
   };
}

static nir_mem_access_size_align
scratch_access_size_align_v9(uint8_t bytes, uint8_t bit_size,
                             uint32_t align_mul, uint32_t align_off)
{
   /* On v9-v10, we must never straddle the 16-byte boundary. */
   while (bytes_can_straddle_boundary(bytes, align_mul, align_off, 16))
      bytes--;

   return size_align_for_bytes(bytes, bit_size, align_mul, align_off);
}

static nir_mem_access_size_align
scratch_access_size_align_v11(uint8_t bytes, uint8_t bit_size,
                              uint32_t align_mul, uint32_t align_off,
                              bool is_store)
{
   assert(align_off < align_mul);

   /* v11+ has complex rules based on how many bytes are accessed, check if the
    * access is legal, otherwise reduce the amount of bytes accessed.
    */
   for (; bytes > 1; bytes--) {
      switch (bytes) {
      case 2:
         /* Must not straddle 4 bytes boundaries */
         if (bytes_can_straddle_boundary(bytes, align_mul, align_off, 4))
            continue;

         return size_align_for_bytes(1, bit_size, align_mul, align_off);

      case 3:
         /* No restrictions for store */
         if (is_store)
            return size_align_for_bytes(3, 8, align_mul, align_off);

         /* We can do 3-byte loads as long as they're aligned to 4 bytes.
          * If align_off == 1, nir_lower_mem_access_bit_sizes() will upgrade
          * to an aligned 4-byte load and shift the result.
          */
         if (align_mul >= 4 && align_off <= 1)
            return size_align_for_bytes(3, 8, 4, 0);

         /* Otherwise, we have to split the load */
         continue;

      case 4:
      case 8:
      case 16:
         /* Must be 4-byte aligned */
         if (nir_combined_align(align_mul, align_off) < 4)
            continue;

         return size_align_for_bytes(bytes, bit_size, align_mul, align_off);

      case 6:
         if (is_store) {
            /* Stores must not straddle 4 bytes boundaries. */
            if (bytes_can_straddle_boundary(bytes, align_mul, align_off, 4))
               continue;

            return size_align_for_bytes(6, bit_size, align_mul, align_off);
         } else {
            /* Loads must be aligned to 4 bytes. */
            if (nir_combined_align(align_mul, align_off) < 4)
               continue;

            return size_align_for_bytes(6, bit_size, 4, 0);
         }

      default: /* 5, 7, 9-15 */
         /* All other sizes have to fall back to a smaller load */
         continue;
      }
   }

   /* 1-byte accesses are always unrestricted */
   assert(bytes == 1);
   return size_align_for_bytes(1, 8, align_mul, align_off);
}

static nir_mem_access_size_align
mem_access_size_align_cb(nir_intrinsic_op intrin, uint8_t bytes,
                         uint8_t bit_size, uint32_t align_mul,
                         uint32_t align_offset, bool offset_is_const,
                         enum gl_access_qualifier access, const void *cb_data)
{
   unsigned arch = *(unsigned *)cb_data;
   uint32_t align = nir_combined_align(align_mul, align_offset);
   assert(util_is_power_of_two_nonzero(align));

   bool is_scratch = intrin == nir_intrinsic_load_scratch ||
                     intrin == nir_intrinsic_store_scratch;

   /* No more than 16 bytes at a time. */
   bytes = MIN2(bytes, 16);

   /* TLS memory requires special alignment, handle it separately */
   if (arch >= 9 && is_scratch) {
      bool is_store = intrin == nir_intrinsic_store_scratch;

      if (arch >= 11)
         return scratch_access_size_align_v11(bytes, bit_size, align_mul,
                                                align_offset, is_store);
      else
         return scratch_access_size_align_v9(bytes, bit_size, align_mul,
                                             align_offset);
   }

   /* All loads must be aligned up to the next power of two of their byte
    * size. If we have insufficient alignment, split into smaller loads.
    *
    * Valhall+ (v9+) supports unaligned global/shared accesses, so we don't
    * split them for alignment there.
    */
   unsigned required_align = util_next_power_of_two(bytes);
   if (arch >= 9) {
      required_align = MIN2(align, required_align);
   } else if (align < required_align) {
      bytes = align;
      required_align = bytes;
   }

   /* If the number of bytes is a multiple of 4, use 32-bit loads. Else if it's
    * a multiple of 2, use 16-bit loads. Else use 8-bit loads.
    *
    * But if we're only aligned to 1 byte, use 8-bit loads. If we're only
    * aligned to 2 bytes, use 16-bit loads, unless we needed 8-bit loads due to
    * the size.
    */
   if ((bytes & 1) || (align == 1))
      bit_size = 8;
   else if ((bytes & 2) || (align == 2))
      bit_size = 16;
   else if (bit_size >= 32)
      bit_size = 32;

   unsigned num_comps = MIN2(bytes / (bit_size / 8), 4);

   /* Push constants require 32-bit loads. */
   if (intrin == nir_intrinsic_load_push_constant) {
      /* We need to read also the "padding" sitting between the 4-byte boundary
       * and the data we require, for align_mul >= 4 that is align_offset
       * directly, otherwise we need to find the worst possible aligned address
       */
      unsigned pad = align_mul >= 4 ? (align_offset % 4) :
                                      (align_offset + 4 - align_mul);
      num_comps = DIV_ROUND_UP(pad + bytes, 4);
      bit_size = MAX2(bit_size, 32);
      required_align = 4;
   }

   return (nir_mem_access_size_align){
      .num_components = num_comps,
      .bit_size = bit_size,
      .align = required_align,
      .shift = nir_mem_access_shift_method_scalar,
   };
}

static bool
nir_shader_has_local_variables(const nir_shader *nir)
{
   nir_foreach_function(func, nir) {
      if (func->impl && !exec_list_is_empty(&func->impl->locals))
         return true;
   }

   return false;
}

static bool pan_nir_lower_buf_image_access(nir_shader *nir, unsigned arch);
static bool bi_should_idvs(nir_shader *nir, const struct pan_compile_inputs *inputs);
static bool bifrost_nir_lower_vs_atomics(nir_shader *nir);

void
bifrost_postprocess_nir(nir_shader *nir,
                        const struct pan_compile_inputs *inputs,
                        struct pan_shader_info *info)
{
   MESA_TRACE_FUNC();

   const unsigned gpu_arch = inputs->arch;

   if (gpu_arch >= 9)
      NIR_PASS(_, nir, pan_nir_lower_image_64bit);

   NIR_PASS(_, nir, nir_lower_image_atomics_to_global, NULL, NULL);

   /* on Bifrost, lower MSAA load/stores to 3D load/stores */
   if (gpu_arch < 9)
      NIR_PASS(_, nir, pan_nir_lower_image_ms);

   NIR_PASS(_, nir, pan_nir_lower_buf_image_access, gpu_arch);

   /* We assume that UBO and SSBO were lowered, let's move things around. */
   NIR_PASS(_, nir, nir_opt_sink, nir_move_all);
   NIR_PASS(_, nir, nir_opt_move, nir_move_all);

   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      NIR_PASS(_, nir, nir_lower_is_helper_invocation);
      NIR_PASS(_, nir, pan_nir_lower_helper_invocation);
      NIR_PASS(_, nir, pan_nir_lower_sample_pos);
      NIR_PASS(_, nir, nir_lower_frag_coord_to_pixel_coord);
      NIR_PASS(_, nir, pan_nir_lower_var_special_pan);
      if (gpu_arch >= 15 && pan_g2_fold_frag_w()) {
         NIR_PASS(_, nir, pan_nir_g2_fold_frag_w);
         NIR_PASS(_, nir, nir_opt_copy_prop);
         NIR_PASS(_, nir, nir_opt_dce);
      }

      NIR_PASS(_, nir, nir_lower_mediump_io, nir_var_shader_out, 0, false);

      NIR_PASS(_, nir, bifrost_nir_lower_load_output);

      /* Collect format varyings */
      pan_varying_collect_formats(&info->varyings.formats, nir, gpu_arch);

      NIR_PASS(_, nir, pan_nir_resize_varying_io, &info->varyings.formats,
               inputs->varying_layout ?: &info->varyings.formats);
      NIR_PASS(_, nir, nir_lower_io_to_scalar, nir_var_shader_in, NULL, NULL);
      NIR_PASS(_, nir, nir_opt_vectorize_io, nir_var_shader_in, false);

      if (!inputs->is_blend)
         NIR_PASS(_, nir, pan_nir_lower_fs_inputs, gpu_arch,
                  inputs->varying_layout, info);

      /* Blit shaders may not need to run ATEST, since ATEST is not needed if
       * early-z is forced, alpha-to-coverage is disabled, and there are no
       * writes to the coverage mask. The latter two are satisfied for all
       * blit shaders, so we just care about early-z, which blit shaders force
       * iff they do not write depth or stencil
       */
      const bool emit_zs =
         nir->info.outputs_written & (BITFIELD_BIT(FRAG_RESULT_DEPTH) |
                                      BITFIELD_BIT(FRAG_RESULT_STENCIL));
      const bool skip_atest = inputs->is_blit && !emit_zs;
      NIR_PASS(_, nir, pan_nir_lower_fs_outputs, skip_atest,
               inputs->fragcolor_nr_cbufs);
   } else if (nir->info.stage == MESA_SHADER_VERTEX) {
      if (!inputs->vs_keep_clip_space)
         NIR_PASS(_, nir, nir_lower_viewport_transform);
      NIR_PASS(_, nir, nir_lower_point_size, 1.0, 0.0);

      /* Copy varying format & Layout */
      assert(inputs->varying_layout);
      memcpy(&info->varyings.formats, inputs->varying_layout,
             sizeof(*inputs->varying_layout));

      NIR_PASS(_, nir, pan_nir_resize_varying_io, &info->varyings.formats,
               &info->varyings.formats);

      info->vs.idvs = bi_should_idvs(nir, inputs);

      if (info->vs.idvs && nir->info.writes_memory)
         NIR_PASS(_, nir, bifrost_nir_lower_vs_atomics);

      /* Needs to run after lower_vs_atomics as it inserts operations between
       * ssbo_atomic and store_output. Only for the stage that feeds the tiler: a
       * geometry stage reads these varyings as they were written. */
      if (!inputs->vs_keep_clip_space)
         NIR_PASS(_, nir, pan_nir_lower_noperspective_vs);
      NIR_PASS(_, nir, pan_nir_lower_vs_inputs);
      NIR_PASS(_, nir, pan_nir_lower_vs_outputs, gpu_arch,
               inputs->varying_layout, info->vs.idvs,
               &info->vs.needs_extended_fifo);
   }

   NIR_PASS(_, nir, pan_nir_lower_tex, gpu_arch);
   NIR_PASS(_, nir, pan_nir_lower_image, gpu_arch);

   /* Remove useless movs left behind from lower_io_to_scalar/vectorize_io */
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_dce);

   if (bi_use_kraid(nir, gpu_arch) && nir->info.stage == MESA_SHADER_FRAGMENT)
      NIR_PASS(_, nir, pan_nir_opt_var_tex, gpu_arch);

   /* CSE helps expose loads from the same resource. load_store_vectorize
    * does not vectorize loads if they are not from the same resource
    * (determined by the SSA value of the source).
    */
   NIR_PASS(_, nir, nir_opt_cse);

   /* Why aren't we vectorizing nir_var_shader_temp?
    * Basically, the current RA doesn't know rematerialization and is still
    * learning spills, if we vectorize temp stores it might create long-lived
    * COLLECTs that make the RA fall off the bicycle and create very scary spills.
    * (spills that are just other temp STORE/LOADs).
    *
    * Really hope that a Metroid boss hears my prayer and saves the day soon!
    * test case: dEQP-VK.subgroups.ballot_broadcast.compute.subgroupbroadcast_u8vec3
    * TODO: Fix RA and re-enable temp vectorization.
    */
   nir_load_store_vectorize_options vectorize_opts = {
      .modes = nir_var_mem_global |
               nir_var_mem_shared |
               nir_var_mem_ubo /* | nir_var_mem_temp */,
      .callback = mem_vectorize_cb,
      .cb_data = (void *)&gpu_arch,
      .robust_modes = inputs->robust_modes,
   };

   /* Only allow vectorization of SSBOs when no robustness2 is configured */
   if (!(inputs->robust_modes & nir_var_mem_ssbo))
      vectorize_opts.modes |= nir_var_mem_ssbo;
   else if (gpu_arch == 15 && (pan_g2_bda_push() & BITFIELD_BIT(10))) {
      /* PAN_G2_BDA_PUSH bit 10: or inside one element of an array of structures. LD_PKA returns 0
       * for every word when the last one is out of bounds (tools/shaders/ssbo_unaligned.comp). */
      vectorize_opts.modes |= nir_var_mem_ssbo;
      vectorize_opts.robust_whole_modes = nir_var_mem_ssbo;
      if (inputs->robust_modes & nir_var_mem_ubo)
         vectorize_opts.callback = g2_mem_vectorize_robust_cb;
   }

   NIR_PASS(_, nir, nir_opt_load_store_vectorize, &vectorize_opts);

   /* Our OpenCL compiler (src/panfrost/clc/pan_compile.c) has a very weird and
    * suboptimal optimization pipeline that results in a lot of unoptimized
    * memcpys and sparse scratch space.  That code is still being used for
    * panlib, so we try to re-optimize it here.
    * TODO: If you want to remove this pass, first optimize clc libpan on v9
    *       until it doesn't emit kilobytes of scratch access.
    */
   NIR_PASS(_, nir, nir_lower_scratch_to_var);

   if (nir_shader_has_local_variables(nir)) {
      /* Lower indirect access on small arrays to if/else trees.  After
       * vars_to_ssa and copy propagation, these will often end up as just a
       * handful of MUX instructions instead of memory access.  The threshold
       * of 8 array elements is chosen fairly arbitrarily.
       */
      NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
               nir_var_function_temp, 8);

      /* Turn the deref loads/stores we just made direct into SSA values */
      NIR_PASS(_, nir, nir_opt_constant_folding);
      NIR_PASS(_, nir, nir_lower_vars_to_ssa);
      NIR_PASS(_, nir, nir_opt_dce);

      /* Get rid of any dead function_temp variables so they don't get
       * assigned scratch space by vars_to_explicit_types().
       */
      NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_function_temp, NULL);

      /* This can create illegal memory accesses for TLS (Ex: struct with
       * four uint32_t + memcpy).  Let nir_lower_mem_access_bit_sizes split it.
       * bandwith is more important than instruction count.
       */
      NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_function_temp,
               glsl_get_natural_size_align_bytes);

      nir_address_format scratch_addr_format =
         nir_get_ptr_bitsize(nir) == 64 ? nir_address_format_32bit_offset_as_64bit
                                        : nir_address_format_32bit_offset;

      NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_function_temp,
               scratch_addr_format);
   }

   nir_lower_mem_access_bit_sizes_options mem_size_options = {
      .modes = nir_var_mem_ubo | nir_var_mem_push_const | nir_var_mem_ssbo |
               nir_var_mem_constant | nir_var_mem_task_payload |
               nir_var_shader_temp | nir_var_function_temp |
               nir_var_mem_global | nir_var_mem_shared,
      .callback = mem_access_size_align_cb,
      .cb_data = (void *) &gpu_arch,
   };
   NIR_PASS(_, nir, nir_lower_mem_access_bit_sizes, &mem_size_options);

   /* PAN_G2_QUAD_CLPER bit 2: an atomic that every thread of a warp does at the same address, the usual
    * way to hand out the slots of an output buffer, is done once for the warp. One per thread
    * queues up at that address: a few thousand threads then take longer than a full screen pass. */
   if (gpu_arch >= 15 && mesa_shader_stage_is_compute(nir->info.stage) &&
       (pan_g2_quad_clper() & 6) == 6) {
      bool progress = false;

      NIR_PASS(progress, nir, nir_opt_uniform_atomics, false);
      if (progress) {
         const nir_lower_subgroups_options opts = {.ballot_bit_size = 32, .ballot_components = 1};

         nir_divergence_analysis(nir);
         NIR_PASS(_, nir, nir_opt_uniform_subgroup, &opts);
      }
   }

   nir_divergence_analysis(nir);

   /* Write the .skip_helpers modifier when possible */
   if (bi_use_kraid(nir, gpu_arch) && nir->info.stage == MESA_SHADER_FRAGMENT) {
      nir_opt_load_skip_helpers_options skip_helper_opts = {
         .no_add_divergence = true,
         .intrinsic_cb = NULL, /* Only tex instrs need .skip (TODO: bifrost) */
         .intrinsic_cb_data = NULL,
      };
      NIR_PASS(_, nir, nir_opt_load_skip_helpers, &skip_helper_opts);
   }

   /* The divergent scratch lowering must come after mem access bit lowering */
   NIR_PASS(_, nir, pan_nir_lower_divergent_scratch, gpu_arch);
   if (bi_use_kraid(nir, gpu_arch))
      NIR_PASS(_, nir, pan_nir_lower_mem_to_global);

   nir_lower_ssbo_options ssbo_opts = {
      .native_loads = gpu_arch >= 9,
      .native_offset = gpu_arch >= 9,
   };
   NIR_PASS(_, nir, nir_lower_ssbo, &ssbo_opts);

   /*
    * Lower subgroups ops before lowering int64: nir_lower_int64 doesn't know
    * how to lower imul reductions and scans.
    *
    * TODO: we can implement certain operations (notably reductions, scans,
    * certain shuffles, etc) more efficiently than nir_lower_subgroups. Moreover
    * we can implement reductions and scans on f16vec2 values without splitting
    * to scalar first.
    */
   const bool g2_quad = gpu_arch >= 15 && (pan_g2_quad_clper() & 1);
   const bool g2_shuffle = gpu_arch >= 15 && (pan_g2_quad_clper() & 2);
   if (g2_quad) {
      bool progress = false;
      NIR_PASS(progress, nir, nir_shader_intrinsics_pass, g2_lower_quad_ops,
               nir_metadata_control_flow, NULL);
      /* shuffle_xor does not count as a quad operation for nir_shader_gather_info(), but at
       * the edge of a triangle it reads the neighbours all the same. */
      if (progress && nir->info.stage == MESA_SHADER_FRAGMENT)
         nir->info.fs.needs_coarse_quad_helper_invocations = true;
   }

   const nir_lower_subgroups_options lower_subgroup_opts = {
      .subgroup_size = pan_subgroup_size(gpu_arch),
      .ballot_bit_size = 32,
      .ballot_components = 1,
      .lower_to_scalar = true,
      .lower_vote_feq = true,
      .lower_vote_ieq = true,
      .lower_vote_bool_eq = true,
      .lower_first_invocation_to_ballot = true,
      .lower_read_first_invocation = true,
      .lower_subgroup_masks = true,
      .lower_relative_shuffle = !g2_shuffle,
      .lower_shuffle = !g2_shuffle,
      .lower_shuffle_to_32bit = g2_shuffle,
      .lower_quad = !g2_quad,
      .lower_quad_broadcast_dynamic = true,
      .lower_quad_vote = true,
      .lower_elect = true,
      .lower_rotate_to_shuffle = true,
      .lower_rotate_clustered_to_shuffle = true,
      .lower_inverse_ballot = true,
      .lower_reduce = true,
      .lower_boolean_reduce = true,
      .lower_boolean_shuffle = true,
   };
   if (g2_shuffle)
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, g2_lower_scan, nir_metadata_none, NULL);

   bool lower_subgroups_progress = false;
   NIR_PASS(lower_subgroups_progress, nir, nir_lower_subgroups,
            &lower_subgroup_opts);
   if (g2_shuffle)
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, g2_lower_shuffle, nir_metadata_control_flow, NULL);

   /* lower_subgroups creates vars, clean them up before lower_64bit_phis */
   if (lower_subgroups_progress)
      NIR_PASS(_, nir, nir_lower_vars_to_ssa);

   NIR_PASS(_, nir, nir_shader_intrinsics_pass, bi_lower_subgroups,
            nir_metadata_control_flow, (void *) &gpu_arch);

   /* Lower constant idiv before we lower 64-bit integers */
   NIR_PASS(_, nir, nir_opt_idiv_const, 8);

   /* Lower 64-bit integers */
   NIR_PASS(_, nir, nir_lower_64bit_phis);
   NIR_PASS(_, nir, nir_lower_int64);

   const nir_lower_idiv_options lower_idiv_opts = {
      .allow_fp16 = true,
   };
   NIR_PASS(_, nir, nir_lower_idiv, &lower_idiv_opts);

   NIR_PASS(_, nir, nir_lower_flrp, 16 | 32 | 64, false /* always_precise */);
   NIR_PASS(_, nir, nir_lower_alu); /* Lower [iu]mul_high */

   /* Lower bit sizes and vector widths */
   NIR_PASS(_, nir, nir_lower_bit_size, bi_lower_bit_size,
            &(struct lower_bit_size_opts) {
               .use_kraid = bi_use_kraid(nir, gpu_arch),
               .arch = gpu_arch,
            });
   NIR_PASS(_, nir, nir_lower_alu_width, bi_vectorize_filter, &gpu_arch);
   NIR_PASS(_, nir, nir_lower_load_const_to_scalar);
   NIR_PASS(_, nir, nir_lower_phis_to_scalar, bi_vectorize_filter, &gpu_arch);

   bi_optimize_loop(nir, gpu_arch, false /* allow_copies */);
}

static bool
lower_buf_image_access(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_image_texel_address:
   case nir_intrinsic_image_load:
   case nir_intrinsic_image_store:
      break;
   default:
      return false;
   }
   enum glsl_sampler_dim dim = nir_intrinsic_image_dim(intr);
   if (dim != GLSL_SAMPLER_DIM_BUF)
      return false;

   unsigned *arch = data;
   b->cursor = nir_before_instr(&intr->instr);

   nir_def *res_handle = intr->src[0].ssa;
   nir_def *buf_index = nir_channel(b, intr->src[1].ssa, 0);
   nir_def *texel_addr, *icd;
   if (*arch >= 9) {
      texel_addr = nir_lea_buf_pan(b, res_handle, buf_index);
      icd = pan_nir_load_va_buf_cvt(b, res_handle);
   } else {
      nir_def *attr = nir_lea_attr_pan(b, res_handle, buf_index,
                                       nir_imm_int(b, 0),
                                       .src_type = 32,
                                       .desc_set = BI_TABLE_ATTRIBUTE_1);
      texel_addr = nir_channels(b, attr, BITFIELD_MASK(2));
      icd = nir_channel(b, attr, 2);
   }
   texel_addr = nir_pack_64_2x32(b, texel_addr);

   switch (intr->intrinsic) {
   case nir_intrinsic_image_texel_address:
      nir_def_replace(&intr->def, texel_addr);
      break;
   case nir_intrinsic_image_load: {
      nir_def *loaded_mem = nir_load_global_cvt_pan(
         b, intr->def.num_components, intr->def.bit_size, texel_addr, icd,
         .dest_type = nir_intrinsic_dest_type(intr));
      nir_def_replace(&intr->def, loaded_mem);
      break;
   }
   case nir_intrinsic_image_store: {
      /* Due to SPIR-V limitations, the source type is not fully reliable: it
       * reports uint32 even for write_imagei. This causes an incorrect
       * u32->s32->u32 roundtrip which incurs an unwanted clamping. Use auto32
       * instead, which will match per the OpenCL spec. Of course this does
       * not work for 16-bit stores, but those are not available in OpenCL.
       */
      ASSERTED nir_alu_type T = nir_intrinsic_src_type(intr);
      assert(nir_alu_type_get_type_size(T) == 32);

      nir_def *value = intr->src[3].ssa;
      nir_store_global_cvt_pan(b, value, texel_addr, icd, .src_type = 32);
      nir_instr_remove(&intr->instr);
      break;
   }
   default:
      UNREACHABLE("Unexpected intrinsic");
   }

   return true;
}

static bool
pan_nir_lower_buf_image_access(nir_shader *shader, unsigned arch)
{
   return nir_shader_intrinsics_pass(shader, lower_buf_image_access,
                                     nir_metadata_control_flow, &arch);
}

/* Decide if Index-Driven Vertex Shading should be used for a given shader */
static bool
bi_should_idvs(nir_shader *nir, const struct pan_compile_inputs *inputs)
{
   /* Opt-out */
   if (inputs->no_idvs || bifrost_debug & BIFROST_DBG_NOIDVS)
      return false;

   /* IDVS splits up vertex shaders, not defined on other shader stages */
   if (nir->info.stage != MESA_SHADER_VERTEX)
      return false;

   /* Bifrost cannot write gl_PointSize during IDVS */
   if ((inputs->arch < 9) &&
       nir->info.outputs_written & VARYING_BIT_PSIZ)
      return false;

   /* Otherwise, IDVS is usually better */
   return true;
}

/* Atomics and memory write on the vertex stage have implementation-defined
 * behaviors on how many invocations will happen. However for some reasons,
 * atomic counters on GL/GLES specs are quite ambigous here and even have tests
 * counting how many invocations have been made on VS.... This pass detects
 * atomics that result in a direct store output of one specific IDVS stage
 * and ensure it's only executed for said stage.
 *
 * This allows
 * "dEQP-GLES31.functional.shaders.opaque_type_indexing.atomic_counter.*" to
 * pass under ANGLE.
 * TODO: We should fix the tests and fix ANGLE too since VS atomics are not yet
 *       enabled for panvk (even though they should be).  This pass is only here
 *       to pass a couple tests and breaks if any operation is inserted between
 *       the atomic operation and the varying store.
 */

static bool
bifrost_nir_lower_vs_atomics_impl(nir_builder *b, nir_intrinsic_instr *intr,
                                  UNUSED void *data)
{
   if (intr->intrinsic != nir_intrinsic_global_atomic &&
       intr->intrinsic != nir_intrinsic_ssbo_atomic)
      return false;

   unsigned output_mask = 0;
   nir_foreach_use(use, &intr->def) {
      nir_instr *parent = nir_src_use_instr(use);
      if (parent->type != nir_instr_type_intrinsic)
         continue;

      nir_intrinsic_instr *parent_intr = nir_instr_as_intrinsic(parent);
      if (parent_intr->intrinsic != nir_intrinsic_store_output &&
          parent_intr->intrinsic != nir_intrinsic_store_per_view_output)
         continue;

      nir_io_semantics sem = nir_intrinsic_io_semantics(parent_intr);
      output_mask |= BITFIELD_BIT(va_shader_output_from_loc(sem.location));
   }

   /* In case they are not written to any outputs, we default to only output in
    * the position stage */
   if (output_mask == 0)
      output_mask |= VA_SHADER_OUTPUT_POSITION_BIT;

   /* In case they are not written to both IDVS stages, we just do not try
    * lowering it */
   if (((output_mask & VA_SHADER_OUTPUT_VARY_BIT) &&
        (output_mask & (VA_SHADER_OUTPUT_POSITION_BIT |
                        VA_SHADER_OUTPUT_ATTRIB_BIT))))
      return false;

   /* In case we know we have only outputs to a certain type, we can make the
    * atomic exclusive to this */
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *res = nir_undef(b, intr->def.num_components, intr->def.bit_size);

   nir_def *shader_output = nir_load_shader_output_pan(b);
   nir_push_if(b, nir_i2b(b, nir_iand_imm(b, shader_output, output_mask)));
   nir_instr *new_instr = nir_instr_clone(b->shader, &intr->instr);
   nir_intrinsic_instr *new_intr = nir_instr_as_intrinsic(new_instr);
   nir_builder_instr_insert(b, new_instr);
   nir_pop_if(b, NULL);

   res = nir_if_phi(b, &new_intr->def, res);
   nir_def_replace(&intr->def, res);

   return true;
}

static bool
bifrost_nir_lower_vs_atomics(nir_shader *shader)
{
   assert(shader->info.stage == MESA_SHADER_VERTEX);
   return nir_shader_intrinsics_pass(shader, bifrost_nir_lower_vs_atomics_impl,
                                     nir_metadata_none, NULL);
}

/* This creates the inital rough shape of a unified IDVS shader:
 *
 * %0 = @load_shader_output_pan
 * if %0 & VA_SHADER_OUTPUT_POSITON_BIT {
 *    <substituted copy of input impl>
 * }
 * if %0 & VA_SHADER_OUTPUT_ATTRIB_BIT {
 *    <substituted copy of input impl>
 * }
 * if %0 & VA_SHADER_OUTPUT_VARY_BIT {
 *    <substituted copy of input impl>
 * }
 *
 * It needs to be followed by other passes for cleaning up.
 */
/* PAN_G2_IDVS_SPEC=1 (default 0): specialise every block of the three copies of a unified IDVS
 * shader, not just the first one. The loop below only visited the first block of each copy, so in
 * a vertex shader with control flow the load_shader_output_pan that guards the output stores (it
 * sits in the last block) stayed a run-time test and each copy kept the whole shader alive: the
 * position copy also computed every varying, the varying copy also the position. */
DEBUG_GET_ONCE_NUM_OPTION(g2_idvs_spec, "PAN_G2_IDVS_SPEC", 1)

unsigned
pan_g2_idvs_spec(void)
{
   return debug_get_option_g2_idvs_spec();
}

/* PAN_G2_IDVS_STORE_POS=1 (debug.mesa.pan.g2.idvs.store.pos, default 1 since chain283): memory stores and
 * atomics whose result is unused stay only in the position copy of a unified IDVS shader. The
 * position copy runs for every vertex the draw shades, and the other copies would store the
 * same values computed from the same inputs (how many times a vertex shader runs per vertex is
 * implementation-defined), so the varying and attribute copies drop them, along with whatever
 * only fed them. */
DEBUG_GET_ONCE_NUM_OPTION(g2_idvs_store_pos, "PAN_G2_IDVS_STORE_POS", 1)

unsigned
pan_g2_idvs_store_pos(void)
{
   return debug_get_option_g2_idvs_store_pos();
}

static bool
g2_idvs_drops_side_effect(nir_intrinsic_instr *intr)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_store_global:
      /* pan_nir_lower_vs_outputs() writes the shader's own outputs this way, tagged with a
       * stream cache hint; those belong to the copy they are in. */
      return !(nir_intrinsic_access(intr) & (ACCESS_ESTREAM_PAN | ACCESS_ISTREAM_PAN));
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_image_store:
   case nir_intrinsic_bindless_image_store:
   case nir_intrinsic_image_deref_store:
      return true;
   case nir_intrinsic_global_atomic:
   case nir_intrinsic_global_atomic_swap:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
   case nir_intrinsic_image_atomic:
   case nir_intrinsic_image_atomic_swap:
   case nir_intrinsic_bindless_image_atomic:
   case nir_intrinsic_bindless_image_atomic_swap:
   case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap:
      return nir_def_is_unused(&intr->def);
   default:
      return false;
   }
}

static bool
bifrost_make_unified_idvs_shader(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);

   nir_cf_list old_blocks;
   nir_cf_extract(&old_blocks, nir_before_impl(impl), nir_after_impl(impl));

   /* Make a new main block. */
   nir_cf_node_insert_begin(&impl->body, &nir_block_create(impl)->cf_node);

   nir_builder builder = nir_builder_create(impl);
   nir_builder *b = &builder;
   b->cursor = nir_before_impl(impl);
   nir_def *shader_output = nir_load_shader_output_pan(b);

   nir_block *out_blocks[VA_SHADER_OUTPUT_COUNT] = {NULL};
   nir_if *out_ifs[VA_SHADER_OUTPUT_COUNT] = {NULL};

   for (enum va_shader_output out = 0; out < VA_SHADER_OUTPUT_COUNT; ++out) {
      nir_def *cond =
         nir_i2b(b, nir_iand_imm(b, shader_output, BITFIELD_BIT(out)));
      nir_if *nif = nir_push_if(b, cond);
      nir_cf_list_clone_and_reinsert(&old_blocks, &nif->cf_node, b->cursor,
                                     NULL);
      nir_pop_if(b, NULL);

      out_blocks[out] = nir_if_first_then_block(nif);
      out_ifs[out] = nif;
   }

   /* After messing around with the CFG, reindex blocks. */
   nir_index_blocks(impl);

   /* This is more or less what nir_inline_sysval does, except that it uses a
    * different constant depending on which of the out_blocks the intrinsic
    * instruction is in.
    */
   for (enum va_shader_output out = 0; out < VA_SHADER_OUTPUT_COUNT; ++out) {
      nir_block *out_block = out_blocks[out];
      assert(out_block);

      /* A block node only spans itself; the copy is the whole then-list of its if (the else
       * side is empty). */
      nir_cf_node *copy = pan_g2_idvs_spec() ? &out_ifs[out]->cf_node
                                              : &out_block->cf_node;

      nir_foreach_block_in_cf_node_safe(block, copy) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;

            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_load_shader_output_pan)
               continue;

            b->cursor = nir_before_instr(&intr->instr);
            nir_def_replace(&intr->def, nir_imm_intN_t(b, BITFIELD_BIT(out),
                                                       intr->def.bit_size));
         }
      }
   }

   if (pan_g2_idvs_store_pos()) {
      for (enum va_shader_output out = 0; out < VA_SHADER_OUTPUT_COUNT; ++out) {
         if (out == VA_SHADER_OUTPUT_POSITION)
            continue;
         nir_foreach_block_in_cf_node_safe(block, &out_ifs[out]->cf_node) {
            nir_foreach_instr_safe(instr, block) {
               if (instr->type == nir_instr_type_intrinsic &&
                   g2_idvs_drops_side_effect(nir_instr_as_intrinsic(instr)))
                  nir_instr_remove(instr);
            }
         }
      }
   }

   nir_progress(true, impl, nir_metadata_none);

   return true;
}

static void
bifrost_handle_unified_idvs_shader(nir_shader *nir, unsigned arch)
{
   if (arch == 15 && (pan_g2_latency() & BITFIELD_BIT(19)) &&
       !nir->info.internal && nir->info.outputs_written == VARYING_BIT_POS &&
       !nir->info.per_view_outputs && !nir->info.writes_memory &&
       !nir->info.uses_memory_barrier && !nir->xfb_info) {
      NIR_PASS(_, nir, nir_inline_sysval, nir_intrinsic_load_shader_output_pan,
               VA_SHADER_OUTPUT_POSITION_BIT);
   } else {
      NIR_PASS(_, nir, bifrost_make_unified_idvs_shader);
   }

   /* Clean up from specializing inside the previous pass. */
   bool progress = true;
   while (progress) {
      progress = false;
      NIR_PASS(progress, nir, nir_opt_constant_folding);
      NIR_PASS(progress, nir, nir_opt_dce);
      NIR_PASS(progress, nir, nir_opt_dead_cf);
      NIR_PASS(progress, nir, nir_opt_cse);
   }

   /* Hoist common values before the predicated blocks. v15 shades deferred, so an invocation
    * runs only one of the blocks and the hoisted values just stay live across both: on Lost
    * Odyssey's vertex shaders that took register spilling from ~6 KB to ~62 KB over 64 shaders. */
   if (arch < 15)
      NIR_PASS(_, nir, nir_opt_gcm, true);
}

static const char *
idvs_variant_suffix(enum bi_idvs_mode idvs)
{
   switch (idvs) {
   case BI_IDVS_VARYING:
      return "_var";
   case BI_IDVS_POSITION:
      return "_pos";
   case BI_IDVS_ALL:
      return "_all";
   case BI_IDVS_NONE:
      return "";
   default:
      return "invalid";
   }
}

static void
bifrost_dump_shader(nir_shader *nir, struct util_dynarray *binary,
                    enum bi_idvs_mode idvs, uint32_t offset, uint32_t size)
{
   const char *dump_dir = os_get_option_secure("BIFROST_MESA_DUMP_DIR");
   if (dump_dir == NULL)
      return;

   bool has_src_blake3 = false;
   for (uint32_t i = 0; i < BLAKE3_OUT_LEN && !has_src_blake3; ++i)
      has_src_blake3 |= nir->info.source_blake3[i] != 0;

   /* Only shaders with a unique source identifier can be dumped. */
   if (!has_src_blake3) {
      fprintf(
         stderr,
         "Warning: Skip dump of shader %s (stage=%s) without source hash\n",
         nir->info.name ?: "<unnamed>",
         _mesa_shader_stage_to_abbrev(nir->info.stage));
      return;
   }

   const char *id = NULL;
   char blake3_str[BLAKE3_HEX_LEN] = {0};
   _mesa_blake3_format(blake3_str, nir->info.source_blake3);
   id = &blake3_str[0];

   char path[PATH_MAX + 1] = {0};
   snprintf(path, sizeof(path), "%s/%s.%s%s.bin", dump_dir, id,
            _mesa_shader_stage_to_file_ext(nir->info.stage),
            idvs_variant_suffix(idvs));

   FILE *dump_stream = fopen(path, "w");

   unsigned written = 0;
   if (dump_stream) {
      char* ptr = ((char*)binary->data) + offset;
      written = fwrite(ptr, sizeof(char), size, dump_stream);
   }

   if (written == size) {
      fprintf(stderr, "PAN: Dumped shader %s to %s\n",
              nir->info.name ?: "<unnamed>", path);
   } else {
      fprintf(stderr, "PAN: Failed to dump %s to %s\n",
              nir->info.name ?: "<unnamed>", path);
   }

   if (dump_stream)
      fclose(dump_stream);
}

static void
kraid_compile_variant(nir_shader *nir,
                      const struct pan_compile_inputs *inputs,
                      struct util_dynarray *binary,
                      struct pan_shader_info *info,
                      enum kraid_idvs_mode idvs)
{
   unsigned offset = binary->size;
   if ((offset == 0) && (idvs == KRAID_IDVS_VARYING))
      return;

   nir_shader *clone = NULL;

   /* Specialize IDVS variant */
   if (idvs == KRAID_IDVS_POSITION || idvs == KRAID_IDVS_VARYING) {
      /* Specializing shaders for IDVS is destructive, so we need to clone.
       * However, the last (second) IDVS shader does not need to be preserved so
       * we can skip cloning that one.
       */
      if (offset == 0)
         clone = nir = nir_shader_clone(NULL, nir);

      uint64_t position = VA_SHADER_OUTPUT_POSITION_BIT |
                          VA_SHADER_OUTPUT_ATTRIB_BIT;

      NIR_PASS(_, nir, nir_inline_sysval, nir_intrinsic_load_shader_output_pan,
               (idvs == KRAID_IDVS_POSITION) ? position : VA_SHADER_OUTPUT_VARY_BIT);

      /* After specializing, clean up the mess */
      bool progress = true;
      while (progress) {
         progress = false;

         NIR_PASS(progress, nir, nir_opt_constant_folding);
         NIR_PASS(progress, nir, nir_opt_dce);
         NIR_PASS(progress, nir, nir_opt_dead_cf);
         NIR_PASS(progress, nir, nir_opt_cse);
      }
   }

#ifdef WITH_PANFROST_RUST
      kraid_compile_nir(nir, inputs, binary, info, idvs);
#else
      UNREACHABLE("Must have rust enabled");
#endif

   if (idvs == KRAID_IDVS_VARYING) {
      info->vs.secondary_enable = (binary->size > offset);
      info->vs.secondary_offset = offset;
   } else {
      assert(offset == 0);
   }

   ralloc_free(clone);
}

static void
g2_copy_store_coord(nir_builder *b, struct hash_table *map, nir_block *block,
                    nir_def *def, unsigned depth)
{
   nir_alu_instr *alu = nir_def_as_alu_or_null(def);
   if (!alu || alu->instr.block != block || !depth ||
       _mesa_hash_table_search(map, def))
      return;

   switch (alu->op) {
   case nir_op_vec2:
   case nir_op_pack_32_2x16_split:
   case nir_op_unpack_32_2x16_split_x:
   case nir_op_unpack_32_2x16_split_y:
   case nir_op_ior:
   case nir_op_iadd:
      break;
   default:
      return;
   }

   for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++)
      g2_copy_store_coord(b, map, block, alu->src[i].src.ssa, depth - 1);
   nir_builder_instr_insert(b, nir_instr_clone_deep(b->shader, &alu->instr, map));
}

static bool
g2_store_pair(nir_alu_instr *pack, nir_block **arms, nir_intrinsic_instr **pair)
{
   nir_intrinsic_instr *lea = nir_src_as_intrinsic(pack->src[0].src);
   if (!lea || lea->intrinsic != nir_intrinsic_lea_tex_pan ||
       lea->instr.block != pack->instr.block || !nir_src_is_const(lea->src[1]))
      return false;

   unsigned uses = 0;
   nir_foreach_use_including_if(use, &lea->def) {
      if (++uses > 3)
         return false;
   }

   pair[0] = pair[1] = NULL;
   nir_foreach_use_including_if(use, &pack->def) {
      if (nir_src_is_if(use))
         return false;
      nir_instr *instr = nir_src_use_instr(use);
      if (instr->type != nir_instr_type_intrinsic)
         return false;
      nir_intrinsic_instr *store = nir_instr_as_intrinsic(instr);
      if (store->intrinsic != nir_intrinsic_store_global_cvt_pan ||
          use != &store->src[1])
         return false;
      unsigned side = instr->block == arms[1];
      nir_alu_instr *mov = nir_src_as_alu(store->src[2]);
      if (instr->block != arms[side] || pair[side] || !mov ||
          mov->op != nir_op_mov || mov->instr.block != arms[side] ||
          mov->src[0].src.ssa != &lea->def || !list_is_singular(&mov->def.uses))
         return false;
      pair[side] = store;
   }
   return pair[0] && pair[1];
}

static bool
g2_sink_store_lea(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool progress = false;
   nir_foreach_block(block, impl) {
      nir_if *nif = nir_block_get_following_if(block);
      if (!nif)
         continue;
      nir_block *arms[] = {nir_if_last_then_block(nif), nir_if_last_else_block(nif)};
      if (arms[0] == nir_if_first_then_block(nif) &&
          arms[1] == nir_if_first_else_block(nif))
         continue;

      nir_intrinsic_instr *pairs[17][2];
      unsigned count = 0;
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *pack = nir_instr_as_alu(instr);
         if (pack->op != nir_op_pack_64_2x32 ||
             !g2_store_pair(pack, arms, pairs[count]))
            continue;
         if (++count == ARRAY_SIZE(pairs))
            break;
      }
      if (count < 4 || count == ARRAY_SIZE(pairs))
         continue;

      for (unsigned side = 0; side < 2; side++) {
         struct hash_table map;
         _mesa_pointer_hash_table_init(&map, NULL);
         nir_foreach_instr(instr, arms[side]) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *store = nir_instr_as_intrinsic(instr);
            if (store->intrinsic != nir_intrinsic_store_global_cvt_pan)
               continue;
            unsigned i = 0;
            while (i < count && store != pairs[i][side])
               i++;
            if (i == count)
               continue;

            nir_builder b = nir_builder_at(nir_before_instr(instr));
            nir_alu_instr *pack = nir_src_as_alu(store->src[1]);
            nir_intrinsic_instr *lea = nir_src_as_intrinsic(pack->src[0].src);
            nir_alu_instr *mov = nir_src_as_alu(store->src[2]);
            g2_copy_store_coord(&b, &map, block, lea->src[0].ssa, 5);
            nir_builder_instr_insert(&b, nir_instr_clone_deep(nir, &lea->instr, &map));
            nir_instr *addr = nir_instr_clone_deep(nir, &pack->instr, &map);
            nir_builder_instr_insert(&b, addr);
            nir_instr *fmt = nir_instr_clone_deep(nir, &mov->instr, &map);
            nir_builder_instr_insert(&b, fmt);
            nir_src_rewrite(&store->src[1], &nir_instr_as_alu(addr)->def);
            nir_src_rewrite(&store->src[2], &nir_instr_as_alu(fmt)->def);
         }
         _mesa_hash_table_fini(&map, NULL);
      }
      progress = true;
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

static bool
g2_collect_cases(nir_def *d, nir_def **cases, unsigned *count, unsigned depth)
{
   nir_alu_instr *a = nir_def_as_alu_or_null(d);
   if (!a || !depth || d->bit_size != 32 || d->num_components != 1)
      return false;
   if (a->op == nir_op_ior) {
      return g2_collect_cases(a->src[0].src.ssa, cases, count, depth - 1) &&
             g2_collect_cases(a->src[1].src.ssa, cases, count, depth - 1);
   }
   if (a->op != nir_op_ieq_pan || *count == 128)
      return false;
   cases[(*count)++] = d;
   return true;
}

static bool
g2_narrow_default(nir_alu_instr *merge, unsigned side)
{
   nir_alu_instr *inv = nir_src_as_alu(merge->src[side].src);
   if (!inv || inv->op != nir_op_inot || inv->def.num_components != 1 ||
       merge->def.num_components != 1 || merge->def.bit_size != 32 ||
       merge->src[1 - side].src.ssa->num_components != 1)
      return false;

   nir_def *cases[128];
   unsigned count = 0;
   if (!g2_collect_cases(inv->src[0].src.ssa, cases, &count, 128) || count < 8)
      return false;
   nir_metadata_require(merge->instr.block->impl, nir_metadata_dominance);
   nir_src *fallback = NULL;
   nir_def *last = NULL;
   unsigned matched = 0;
   nir_foreach_use_including_if(use, &merge->def) {
      if (nir_src_is_if(use) || nir_src_use_instr(use)->type != nir_instr_type_phi)
         return false;
      nir_block *pred = nir_src_get_block(use);
      if (nir_block_is_unreachable(pred))
         return false;
      bool excluded[128] = {false};
      bool hit = false;
      for (nir_cf_node *node = pred->cf_node.parent; node && node->type == nir_cf_node_if;
           node = node->parent) {
         nir_if *nif = nir_cf_node_as_if(node);
         nir_def *cond = nif->condition.ssa;
         nir_alu_instr *neg = nir_def_as_alu_or_null(cond);
         bool invert = neg && neg->op == nir_op_inot;
         if (invert)
            cond = neg->src[0].src.ssa;
         nir_def *terms[128];
         unsigned n = 0;
         if (!g2_collect_cases(cond, terms, &n, 8))
            continue;
         bool all = true;
         bool yes = nir_block_dominates(nir_if_first_then_block(nif), pred);
         if (!yes && !nir_block_dominates(nir_if_first_else_block(nif), pred))
            return false;
         for (unsigned j = 0; j < n; j++) {
            bool found = false;
            for (unsigned i = 0; i < count; i++) {
               if (terms[j] != cases[i])
                  continue;
               excluded[i] = true;
               found = true;
            }
            all &= found;
         }
         if (yes != invert) {
            if (!all)
               return false;
            hit = true;
            break;
         }
      }
      if (hit) {
         matched++;
         continue;
      }
      if (fallback)
         return false;
      fallback = use;
      for (unsigned i = 0; i < count; i++) {
         if (!excluded[i]) {
            if (last)
               return false;
            last = cases[i];
         }
      }
   }
   if (!fallback || !last || matched < 4)
      return false;

   nir_def *old = merge->src[1 - side].src.ssa;
   nir_builder b =
      nir_builder_at(nir_after_block_before_jump(nir_src_get_block(fallback)));
   nir_src_rewrite(fallback, nir_ior(&b, nir_inot(&b, last), old));
   nir_def_rewrite_uses(&merge->def, old);
   return true;
}

static bool
g2_simplify_cases(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool progress = false;
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         if (alu->op == nir_op_ior)
            progress |= g2_narrow_default(alu, 0) || g2_narrow_default(alu, 1);
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

static bool
g2_delay_masks(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool progress = false;
   nir_foreach_block(block, impl) {
      if (!nir_block_get_following_if(block))
         continue;
      unsigned count = 0;
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         if ((alu->op == nir_op_ior || alu->op == nir_op_iand) &&
             alu->def.num_components == 1 && alu->def.bit_size == 32 &&
             nir_def_used_by_if(&alu->def) && ++count >= 4)
            break;
      }
      if (count < 4)
         continue;
      nir_metadata_require(impl, nir_metadata_block_index | nir_metadata_dominance |
                           nir_metadata_dominance_lca);
      nir_foreach_instr_reverse_safe(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         if (alu->def.num_components != 1 || alu->def.bit_size != 32)
            continue;
         if (alu->op != nir_op_ior && alu->op != nir_op_iand &&
             alu->op != nir_op_inot && alu->op != nir_op_ieq_pan &&
             alu->op != nir_op_ine_pan)
            continue;
         nir_block *use_block = NULL;
         nir_foreach_use_including_if(use, &alu->def)
            use_block = nir_dominance_lca(use_block, nir_src_get_block(use));
         if (use_block && use_block != block &&
             use_block->cf_node.parent == block->cf_node.parent &&
             nir_block_dominates(block, use_block)) {
            nir_instr_move(nir_after_phis(use_block), instr);
            progress = true;
         }
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* Lower constants to scalar but then immediately fold so we get minimum-
 * width vectors instead of scalars
 */
static void
bi_scalarize_consts_and_phis(nir_shader *nir, unsigned arch)
{
   NIR_PASS(_, nir, nir_lower_load_const_to_scalar);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_lower_phis_to_scalar, bi_vectorize_filter, &arch);
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_dce);

   if (arch == 15 && nir->info.stage == MESA_SHADER_COMPUTE &&
       !nir->info.internal && (pan_g2_gcm_vn() & BITFIELD_BIT(12)) &&
       !bi_use_kraid(nir, arch)) {
      bool split = false;
      NIR_PASS(split, nir, g2_sink_store_lea);
      if (split)
         NIR_PASS(_, nir, nir_opt_dce);
   }

   if (arch == 15 && !nir->info.internal && !bi_use_kraid(nir, arch)) {
      const unsigned mask = pan_g2_gcm_vn();
      if (nir->info.stage == MESA_SHADER_COMPUTE && (mask & BITFIELD_BIT(14)))
         NIR_PASS(_, nir, g2_delay_masks);
      if (nir->info.stage == MESA_SHADER_FRAGMENT && (mask & BITFIELD_BIT(13))) {
         bool changed = false;
         NIR_PASS(changed, nir, g2_simplify_cases);
         if (changed) {
            NIR_PASS(_, nir, nir_opt_dce);
            NIR_PASS(_, nir, nir_opt_sink, nir_move_alu | nir_move_comparisons);
            NIR_PASS(_, nir, nir_opt_move, nir_move_alu | nir_move_comparisons);
         }
      }
   }
}

static unsigned
bi_count_nir_instrs(nir_shader *nir)
{
   unsigned count = 0;

   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl)
         count += exec_list_length(&block->instr_list);
   }
   return count;
}

static bool
bi_try_compute_gcm(nir_shader *nir, unsigned arch, unsigned gcm_vn)
{
   if (arch != 15 || nir->info.stage != MESA_SHADER_COMPUTE ||
       !(gcm_vn & BITFIELD_BIT(4)))
      return false;

   nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
      if (block->successors[1])
         return true;
   }
   return false;
}

static unsigned
bi_single_loop_alu(nir_shader *nir, bool check_trip_count)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_loop *loop = NULL;
   nir_foreach_block(block, impl) {
      nir_loop *next = nir_block_get_following_loop(block);
      if (next) {
         if (loop)
            return 0;
         loop = next;
      }
   }
   if (!loop)
      return 0;

   unsigned alu = 0;
   nir_foreach_block_in_cf_node(block, &loop->cf_node) {
      nir_foreach_instr(instr, block)
         alu += instr->type == nir_instr_type_alu;
   }
   if (check_trip_count) {
      if (alu < 100)
         return 0;
      nir_metadata_require(impl, nir_metadata_loop_analysis,
                           nir->options->force_indirect_unrolling,
                           nir->options->force_indirect_unrolling_sampler);
      if (!loop->info || !loop->info->exact_trip_count_known || loop->info->max_trip_count < 4)
         return 0;
   }
   return alu;
}

void
bifrost_compile_shader_nir(nir_shader *nir,
                           const struct pan_compile_inputs *inputs,
                           struct util_dynarray *binary,
                           struct pan_shader_info *info)
{
   MESA_TRACE_FUNC();

   bifrost_init_debug_options();

   unsigned arch = inputs->arch;

   /* Apply special transformation to IDVS_ALL shaders before late
    * optimization loop. */
   if (nir->info.stage == MESA_SHADER_VERTEX && info->vs.idvs &&
       (arch >= 12)) {
      bifrost_handle_unified_idvs_shader(nir, arch);
   }

   /* PAN_G2_CBUF_ADDR: here rather than in bifrost_postprocess_nir() so that it runs after the
    * driver's UBO promotion and so that replay_nir, which starts from this point, sees it. */
   const unsigned cbuf_addr = arch >= 15 ? pan_g2_cbuf_addr() : 0;
   const bool selective = cbuf_addr == 2 || cbuf_addr == 3;
   if (cbuf_addr && (!selective || (arch == 15 && nir->info.stage == MESA_SHADER_VERTEX &&
                                   !nir->info.internal))) {
      bool cb_progress = false;
      NIR_PASS(cb_progress, nir, g2_opt_cbuf_addr, selective, cbuf_addr == 3);
      if (cb_progress) {
         NIR_PASS(_, nir, nir_opt_constant_folding);
         NIR_PASS(_, nir, nir_opt_algebraic);
         NIR_PASS(_, nir, nir_opt_cse);
         NIR_PASS(_, nir, nir_opt_dce);
         nir_load_store_vectorize_options vectorize_opts = {
            .modes = nir_var_mem_ubo,
            .callback = mem_vectorize_cb,
            .cb_data = (void *)&arch,
            .robust_modes = inputs->robust_modes,
         };
         NIR_PASS(_, nir, nir_opt_load_store_vectorize, &vectorize_opts);
         NIR_PASS(_, nir, nir_opt_copy_prop);
         NIR_PASS(_, nir, nir_opt_dce);
      }
   }

   bi_optimize_late(nir, arch, info);

   /* PAN_G2_GCM_VN: bit 0 (fragment) and bit 1 (other stages) turn value numbering on for every
    * shader. Bit 2 without bit 0 prepares a value-numbered copy of a fragment shader next to the
    * normal one and lets bi_compile_variant_gcm pick; the copy is dropped here already when
    * value numbering removes less than 5% of the NIR instructions. */
   const unsigned gcm_vn = arch >= 15 ? pan_g2_gcm_vn() : 0;
   const bool is_fs = nir->info.stage == MESA_SHADER_FRAGMENT;
   const bool force_vn = gcm_vn & (is_fs ? 1 : 2);
   nir_shader *gcm_nir = NULL;
   bool loop_hoist = false;

   if (!force_vn && !inputs->is_blend && !bi_use_kraid(nir, arch)) {
      if ((is_fs && (gcm_vn & 4)) || bi_try_compute_gcm(nir, arch, gcm_vn)) {
         gcm_nir = nir_shader_clone(NULL, nir);
      } else if (arch == 15 && nir->info.stage == MESA_SHADER_COMPUTE &&
                 (gcm_vn & BITFIELD_BIT(7)) && !nir->info.internal &&
                 !nir->info.uses_control_barrier && bi_single_loop_alu(nir, true)) {
         loop_hoist = true;
         gcm_nir = nir_shader_clone(NULL, nir);
      }
   }

   bi_optimize_late_gcm(nir, arch, force_vn);

   /* PAN_G2_ISEL bit 20: TEX_DUAL. After GCM has placed the texture ops, before the
    * constant handles are scalarized. */
   const bool scalar_dual = nir->info.stage == MESA_SHADER_VERTEX ||
                            nir->info.stage == MESA_SHADER_COMPUTE;
   const bool tex_dual = arch >= 15 && (is_fs || scalar_dual) &&
                         !bi_use_kraid(nir, arch) &&
                         (pan_g2_isel() & BITFIELD_BIT(is_fs ? 20 : 25));
   if (tex_dual)
      NIR_PASS(_, nir, pan_nir_g2_fuse_tex_dual);
   bi_scalarize_consts_and_phis(nir, arch);

   if (gcm_nir) {
      if (loop_hoist) {
         const nir_shader_compiler_options *saved = gcm_nir->options;
         nir_shader_compiler_options options = *saved;
         options.max_gcm_loop_pressure = 3 * BI_MAX_REGS;
         gcm_nir->options = &options;
         bi_optimize_late_gcm(gcm_nir, arch, false);
         gcm_nir->options = saved;
      } else {
         bi_optimize_late_gcm(gcm_nir, arch, true);
      }
      if (tex_dual)
         NIR_PASS(_, gcm_nir, pan_nir_g2_fuse_tex_dual);
      bi_scalarize_consts_and_phis(gcm_nir, arch);

      unsigned orig = bi_count_nir_instrs(nir);
      unsigned alt = bi_count_nir_instrs(gcm_nir);
      bool discard = is_fs ? alt * 20 > orig * 19 : alt >= orig;
      if (loop_hoist) {
         unsigned before = bi_single_loop_alu(nir, false);
         unsigned after = bi_single_loop_alu(gcm_nir, false);
         discard = !after || after + 8 > before || alt > orig;
      }
      if (discard) {
         ralloc_free(gcm_nir);
         gcm_nir = NULL;
      }
   }

   info->tls_size = nir->scratch_size;
   info->stage = nir->info.stage;
   info->fau.max = pan_g2_fau_slots() * 2;
   info->fau.reserved = inputs->fau.reserved;
   info->fau.count = inputs->fau.reserved;

   if (bi_use_kraid(nir, arch)) {
      if (inputs->fau.pushable_ubos) {
         /* We can't push if there's a driver-reserved range */
         assert(inputs->fau.reserved == 0);
         NIR_PASS(_, nir, pan_nir_opt_push_ubo, inputs->fau.pushable_ubos,
                  &info->fau, &info->ubo_mask);
      }

      if (nir->info.stage == MESA_SHADER_VERTEX && info->vs.idvs) {
         /* On 5th Gen, IDVS is only in one binary */
         if (arch >= 12)
            kraid_compile_variant(nir, inputs, binary, info, KRAID_IDVS_ALL);
         else {
            kraid_compile_variant(nir, inputs, binary, info, KRAID_IDVS_POSITION);
            kraid_compile_variant(nir, inputs, binary, info, KRAID_IDVS_VARYING);
         }
      } else {
         kraid_compile_variant(nir, inputs, binary, info, KRAID_IDVS_NONE);
      }
   } else if (nir->info.stage == MESA_SHADER_VERTEX && info->vs.idvs) {
      /* On 5th Gen, IDVS is only in one binary */
      if (arch >= 12)
         bi_compile_variant(nir, inputs, binary, info, BI_IDVS_ALL);
      else {
         bi_compile_variant(nir, inputs, binary, info, BI_IDVS_POSITION);
         bi_compile_variant(nir, inputs, binary, info, BI_IDVS_VARYING);
      }
   } else {
      bi_compile_variant_gcm(nir, gcm_nir, loop_hoist, inputs, binary, info, BI_IDVS_NONE);
   }

   /* Based on the provided info, dump the binary/-ies. */
   if (info->stage == MESA_SHADER_VERTEX && info->vs.idvs) {
      enum bi_idvs_mode mode =
         arch >= 12 ? BI_IDVS_ALL : BI_IDVS_POSITION;
      uint32_t size_prim = info->vs.secondary_offset ?: binary->size;
      bifrost_dump_shader(nir, binary, mode, 0, size_prim);
      if (info->vs.secondary_enable && mode != BI_IDVS_ALL) {
         uint32_t offs = info->vs.secondary_offset;
         uint32_t size_sec = binary->size - offs;
         bifrost_dump_shader(nir, binary, BI_IDVS_VARYING, offs, size_sec);
      }
   } else {
      bifrost_dump_shader(nir, binary, BI_IDVS_NONE, 0, binary->size);
   }

   info->ubo_mask &= (1 << nir->info.num_ubos) - 1;
   ralloc_free(gcm_nir);
}
