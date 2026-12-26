/*
 * Copyright (C) 2020,2025 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#include <stdlib.h>
#include "util/u_memory.h"
#include "bi_debug.h"
#include "bi_builder.h"
#include "compiler.h"
#include "nodearray.h"
#include "valhall.h"
#include "valhall/va_compiler.h"

struct lcra_state {
   unsigned node_count;
   uint64_t *affinity;

   /* Linear constraints imposed. For each node there there is a
    * 'nodearray' structure, which changes between a sparse and dense
    * array depending on the number of elements.
    *
    * Each element is itself a bit field denoting whether (c_j - c_i) bias
    * is present or not, including negative biases.
    *
    * We support up to 8 components so the bias is in range
    * [-7, 7] encoded by a 16-bit field
    */
   nodearray *linear;

   /* Before solving, forced registers; after solving, solutions. */
   unsigned *solutions;

   /** Node which caused register allocation to fail */
   unsigned spill_node;

   /* Move hints: for node i, hints[hint_start[i] .. hint_start[i + 1]] are
    * (partner, delta) pairs asking for solutions[i] == solutions[partner] +
    * delta, so that the move between them becomes a self-move. NULL when
    * there are none. */
   unsigned *hint_start;
   bool hint_affinity;

   /* PAN_G2_ISEL bit 9: the register each node should get so that the value it feeds, down
    * to a fixed register, never has to be moved; -1 for none. */
   int8_t *pref;
   struct lcra_hint {
      unsigned partner;
      signed delta;
   } *hints;
};

/* This module is an implementation of "Linearly Constrained
 * Register Allocation". The paper is available in PDF form
 * (https://people.collabora.com/~alyssa/LCRA.pdf) as well as Markdown+LaTeX
 * (https://gitlab.freedesktop.org/alyssa/lcra/blob/master/LCRA.md)
 */

static struct lcra_state *
lcra_alloc_equations(unsigned node_count)
{
   struct lcra_state *l = calloc(1, sizeof(*l));

   l->node_count = node_count;

   l->linear = calloc(sizeof(l->linear[0]), node_count);
   l->solutions = calloc(sizeof(l->solutions[0]), node_count);
   l->affinity = calloc(sizeof(l->affinity[0]), node_count);

   memset(l->solutions, ~0, sizeof(l->solutions[0]) * node_count);

   return l;
}

static void
lcra_free(struct lcra_state *l)
{
   for (unsigned i = 0; i < l->node_count; ++i)
      nodearray_reset(&l->linear[i]);

   free(l->linear);
   free(l->affinity);
   free(l->solutions);
   free(l->hint_start);
   free(l->hints);
   free(l->pref);
   free(l);
}

static void
lcra_add_node_interference(struct lcra_state *l, unsigned i, unsigned cmask_i,
                           unsigned j, unsigned cmask_j)
{
   if (i == j)
      return;

   nodearray_value constraint_fw = 0;
   nodearray_value constraint_bw = 0;

   /* The constraint bits are reversed from lcra.c so that register
    * allocation can be done in parallel for every possible solution,
    * with lower-order bits representing smaller registers. */

   for (unsigned D = 0; D < 8; ++D) {
      if (cmask_i & (cmask_j << D)) {
         constraint_fw |= (1 << (7 + D));
         constraint_bw |= (1 << (7 - D));
      }

      if (cmask_i & (cmask_j >> D)) {
         constraint_bw |= (1 << (7 + D));
         constraint_fw |= (1 << (7 - D));
      }
   }

   /* Use dense arrays after adding 256 elements */
   nodearray_orr(&l->linear[j], i, constraint_fw, 256, l->node_count);
   nodearray_orr(&l->linear[i], j, constraint_bw, 256, l->node_count);
}

static inline uint64_t
lcra_blocked(nodearray_value constraint, unsigned reg)
{
   if (reg == ~0u)
      return 0;

   return reg < 7 ? constraint >> (7 - reg)
                  : (uint64_t)constraint << (reg - 7);
}

static uint64_t
lcra_noninterfering(const struct lcra_state *l, unsigned node)
{
   nodearray *row = &l->linear[node];
   uint64_t blocked = 0;

   if (nodearray_is_sparse(row)) {
      nodearray_sparse_foreach(row, elem) {
         unsigned j = nodearray_sparse_key(elem);
         blocked |= lcra_blocked(nodearray_sparse_value(elem), l->solutions[j]);
      }
   } else {
      for (unsigned j = 0; j < l->node_count; ++j)
         blocked |= lcra_blocked(row->dense[j], l->solutions[j]);
   }

   return ~blocked;
}

static bool
lcra_try_hint(struct lcra_state *l, unsigned node, uint64_t available, signed reg)
{
   if (reg < 0 || reg >= 64 || !(available & BITFIELD64_BIT(reg)))
      return false;

   l->solutions[node] = reg;
   return true;
}

/* Try registers that turn a move touching this node into a self-move, which
 * bi_opt_post_ra deletes. First partners that already have a register, then
 * partners reached through one unsolved node. The second case is what lets the
 * scalar sources of a collected vector (staging registers for texturing,
 * loads, stores, blending) land next to each other before the vector itself
 * is placed. */
static bool
lcra_solve_hinted(struct lcra_state *l, unsigned node, uint64_t available)
{
   for (unsigned h = l->hint_start[node]; h < l->hint_start[node + 1]; ++h) {
      unsigned p = l->hints[h].partner;
      if (l->solutions[p] != ~0 &&
          lcra_try_hint(l, node, available, l->solutions[p] + l->hints[h].delta))
         return true;
   }

   for (unsigned h = l->hint_start[node]; h < l->hint_start[node + 1]; ++h) {
      unsigned p = l->hints[h].partner;
      if (l->solutions[p] != ~0)
         continue;

      unsigned end = MIN2(l->hint_start[p + 1], l->hint_start[p] + 16);
      for (unsigned g = l->hint_start[p]; g < end; ++g) {
         unsigned q = l->hints[g].partner;
         if (q == node || l->solutions[q] == ~0)
            continue;

         if (lcra_try_hint(l, node, available, l->solutions[q] + l->hints[g].delta +
                                       l->hints[h].delta))
            return true;
      }
   }

   /* PAN_G2_ISEL bit 6: nothing around this node has a register yet. Take the first
    * register its partner could follow: the low word of an address pair then starts on an
    * even register, and the pair (allocated later, it must be aligned) lands on it instead
    * of needing a move. */
   if (l->hint_affinity) {
      for (unsigned h = l->hint_start[node]; h < l->hint_start[node + 1]; ++h) {
         unsigned p = l->hints[h].partner;
         if (l->solutions[p] != ~0 || l->affinity[p] == l->affinity[node])
            continue;

         u_foreach_bit64(r, available) {
            signed preg = (signed)r - l->hints[h].delta;
            if (preg < 0 || preg >= 64 ||
                !(l->affinity[p] & BITFIELD64_BIT(preg)))
               continue;
            l->solutions[node] = r;
            return true;
         }
      }
   }

   return false;
}

static bool
lcra_solve(struct lcra_state *l, bool hinted)
{
   for (unsigned step = 0; step < l->node_count; ++step) {
      if (l->solutions[step] != ~0)
         continue;
      if (l->affinity[step] == 0)
         continue;

      uint64_t available = l->affinity[step] & lcra_noninterfering(l, step);
      if (!available) {
         l->spill_node = step;
         return false;
      }

      if (hinted && l->pref && l->pref[step] >= 0 &&
          lcra_try_hint(l, step, available, l->pref[step]))
         continue;

      if (hinted && l->hint_start && lcra_solve_hinted(l, step, available))
         continue;

      l->solutions[step] = ffsll(available) - 1;
   }

   return true;
}

/* Register spilling is implemented with a cost-benefit system. Costs are set
 * by the user. Benefits are calculated from the constraints. */

static unsigned
lcra_count_constraints(struct lcra_state *l, unsigned i)
{
   unsigned count = 0;
   nodearray *constraints = &l->linear[i];

   if (nodearray_is_sparse(constraints)) {
      nodearray_sparse_foreach(constraints, elem)
         count += util_bitcount(nodearray_sparse_value(elem));
   } else {
      nodearray_dense_foreach_64(constraints, elem)
         count += util_bitcount64(*elem);
   }

   return count;
}

/* Liveness analysis is a backwards-may dataflow analysis pass. Within a block,
 * we compute live_out from live_in. The intrablock pass is linear-time. It
 * returns whether progress was made. */

static void
bi_liveness_ins_update_ra(uint8_t *live, bi_instr *ins)
{
   /* live_in[s] = GEN[s] + (live_out[s] - KILL[s]) */

   bi_foreach_dest(ins, d) {
      live[ins->dest[d].value] &= ~bi_writemask(ins, d);
   }

   bi_foreach_ssa_src(ins, src) {
      unsigned count = bi_count_read_registers(ins, src);
      unsigned rmask = BITFIELD_MASK(count);

      live[ins->src[src].value] |= (rmask << ins->src[src].offset);
   }
}

static bool
liveness_block_update(bi_block *blk, unsigned temp_count)
{
   bool progress = false;

   /* live_out[s] = sum { p in succ[s] } ( live_in[p] ) */
   bi_foreach_successor(blk, succ) {
      for (unsigned i = 0; i < temp_count; ++i)
         blk->live_out[i] |= succ->live_in[i];
   }

   uint8_t *live = ralloc_array(blk, uint8_t, temp_count);
   memcpy(live, blk->live_out, temp_count);

   bi_foreach_instr_in_block_rev(blk, ins)
      bi_liveness_ins_update_ra(live, ins);

   /* To figure out progress, diff live_in */

   for (unsigned i = 0; (i < temp_count) && !progress; ++i)
      progress |= (blk->live_in[i] != live[i]);

   ralloc_free(blk->live_in);
   blk->live_in = live;

   return progress;
}

/* Globally, liveness analysis uses a fixed-point algorithm based on a
 * worklist. We initialize a work list with the exit block. We iterate the work
 * list to compute live_in from live_out for each block on the work list,
 * adding the predecessors of the block to the work list if we made progress.
 */

static void
bi_compute_liveness_ra(bi_context *ctx)
{
   u_worklist worklist;
   bi_worklist_init(ctx, &worklist);

   bi_foreach_block(ctx, block) {
      ralloc_free(block->live_in);
      ralloc_free(block->live_out);

      block->live_in = rzalloc_array(block, uint8_t, ctx->ssa_alloc);
      block->live_out = rzalloc_array(block, uint8_t, ctx->ssa_alloc);

      bi_worklist_push_tail(&worklist, block);
   }

   while (!u_worklist_is_empty(&worklist)) {
      /* Pop off in reverse order since liveness is backwards */
      bi_block *blk = bi_worklist_pop_tail(&worklist);

      /* Update liveness information. If we made progress, we need to
       * reprocess the predecessors
       */
      if (liveness_block_update(blk, ctx->ssa_alloc)) {
         bi_foreach_predecessor(blk, pred)
            bi_worklist_push_head(&worklist, *pred);
      }
   }

   u_worklist_fini(&worklist);
}

/* Construct an affinity mask such that the vector with `count` elements does
 * not intersect any of the registers in the bitset `clobber`. In other words,
 * an allocated register r needs to satisfy for each i < count: a + i != b.
 * Equivalently that's a != b - i, so we need a \ne { b - i : i < n }. For the
 * entire clobber set B, we need a \ne union b \in B { b - i : i < n }, where
 * that union is the desired clobber set. That may be written equivalently as
 * the union over i < n of (B - i), where subtraction is defined elementwise
 * and corresponds to a shift of the entire bitset.
 *
 * EVEN_BITS_MASK is an affinity mask for aligned register pairs. Interpreted
 * as a bit set, it is { x : 0 <= x < 64 if x is even }
 */

#define EVEN_BITS_MASK (0x5555555555555555ull)

static uint64_t
bi_make_affinity(uint64_t clobber, unsigned count, bool split_file, unsigned arch,
                 unsigned reg_end)
{
   uint64_t clobbered = 0;

   for (unsigned i = 0; i < count; ++i)
      clobbered |= (clobber >> i);

   if (split_file && arch >= 15) {
      if (count > 1)
         clobbered |= BITFIELD64_MASK(count - 1) << (32 - (count - 1));
      return ~(clobbered | (BITFIELD64_MASK(32) << 32));
   }

   /* A vector built one word at a time comes with count 1 and its offset shifted in by the
    * caller: the registers past a smaller limit have to be taken, or it hangs over the end. */
   if (reg_end < 64)
      clobbered |= ~BITFIELD64_MASK(reg_end);

   /* Don't allocate past the end of the register file */
   if (count > 1) {
      unsigned excess = count - 1;
      uint64_t mask = BITFIELD_MASK(excess);
      clobbered |= mask << (reg_end - excess);

      if (split_file)
         clobbered |= mask << (16 - excess);
   }

   /* Don't allocate the middle if we split out the middle */
   if (split_file)
      clobbered |= BITFIELD64_MASK(32) << 16;

   /* We can use a register iff it's not clobberred */
   return ~clobbered;
}

/* PAN_G2_PRELOAD_DIRECT: a fragment shader leaves its sample ID in r1 for the blend shader */
static bool
g2_keeps_sample_id(const bi_context *ctx)
{
   return ctx->arch >= 15 && ctx->stage == MESA_SHADER_FRAGMENT && !ctx->inputs->is_blend &&
          pan_g2_preload_direct();
}

static void
bi_mark_interference(bi_block *block, struct lcra_state *l, uint8_t *live,
                     uint64_t preload_live, unsigned node_count, bool is_blend,
                     bool split_file, unsigned arch,
                     unsigned reg_end, uint64_t reserved)
{
   bool aligned_sr = arch >= 9;
   bi_foreach_instr_in_block_rev(block, ins) {
      /* Mark all registers live after the instruction as
       * interfering with the destination */

      bi_foreach_dest(ins, d) {
         unsigned node = ins->dest[d].value;

         /* Don't allocate to anything that's read later as a
          * preloaded register. The affinity is the intersection
          * of affinity masks for each write. Since writes have
          * offsets, but the affinity is for the whole node, we
          * need to offset the affinity opposite the write
          * offset, so we shift right. */
         unsigned count = bi_count_write_registers(ins, d);
         unsigned offset = ins->dest[d].offset;
         uint64_t affinity =
            bi_make_affinity(preload_live | reserved, count, split_file, arch, reg_end) >> offset;
         /* Valhall needs >= 64-bit staging writes to be pair-aligned */
         if (aligned_sr && (count >= 2 || offset))
            affinity &= EVEN_BITS_MASK;

         l->affinity[node] &= affinity;

         /* Nodes only interfere if they occupy
          * /different values/ at the same time
          * (Boissinot). In particular, sources of
          * moves do not interfere with their
          * destinations. This enables a limited form of
          * coalescing.
          */
         const bool mov = ins->op == BI_OPCODE_MOV_I32 && bi_is_ssa(ins->src[0]);
         const unsigned mov_src = mov ? ins->src[0].value : ~0u;
         const unsigned wmask = bi_writemask(ins, d);

         /* Few nodes are live at a time: skip eight dead ones per load. Same
          * order and the same calls as testing every node. */
         for (unsigned base = 0; base < node_count; base += 8) {
            if (base + 8 <= node_count) {
               uint64_t word;
               memcpy(&word, live + base, sizeof(word));
               if (!word)
                  continue;
            }

            const unsigned end = MIN2(base + 8, node_count);
            for (unsigned i = base; i < end; ++i) {
               uint8_t r = live[i];

               if (i == mov_src)
                  r &= ~BITFIELD_BIT(ins->src[0].offset);

               if (r)
                  lcra_add_node_interference(l, node, wmask, i, r);
            }
         }

         unsigned node_first = ins->dest[0].value;
         if (d == 1) {
            lcra_add_node_interference(l, node, bi_writemask(ins, 1),
                                       node_first, bi_writemask(ins, 0));
         }
      }

      /* MMUL must not write its result into a multiply operand, but the
       * accumulator (src2) may be reused.
       */
      if (ins->op == BI_OPCODE_MMUL_F32 ||
          ins->op == BI_OPCODE_MMUL_V2F16 ||
          ins->op == BI_OPCODE_MMUL_V4S8 ||
          ins->op == BI_OPCODE_MMUL_V4U8) {
         const unsigned dnode = ins->dest[0].value;
         const unsigned dmask = bi_writemask(ins, 0);

         for (unsigned s = 0; s < 2; ++s) {
            if (bi_is_ssa(ins->src[s]))
               lcra_add_node_interference(l, dnode, dmask, ins->src[s].value,
                                          dmask);
         }
      }

      /* Valhall needs >= 64-bit reads to be pair-aligned */
      if (aligned_sr) {
         bi_foreach_ssa_src(ins, s) {
            if (bi_count_read_registers(ins, s) >= 2)
               l->affinity[ins->src[s].value] &= EVEN_BITS_MASK;
            else if (s < valhall_opcodes[ins->op].nr_srcs &&
                     va_src_info(ins->op, s).size > VA_SIZE_32)
               l->affinity[ins->src[s].value] &= EVEN_BITS_MASK;
         }
      }

      if (!is_blend && ins->op == BI_OPCODE_BLEND) {
         /* Blend shaders might clobber r0-r15, blend link reg. */
         uint64_t clobber =
            BITFIELD64_MASK(16) |
            BITFIELD64_BIT(bi_preload_reg(BI_PRELOAD_BLEND_LINK, arch));

         /* With PAN_G2_PRELOAD_DIRECT the coverage and sample registers are r0 and r1,
          * and blend shaders leave them alone (see bi_allocate_registers). */
         if (arch >= 15 && pan_g2_preload_direct())
            clobber &= ~BITFIELD64_MASK(2);

         for (unsigned i = 0; i < node_count; ++i) {
            if (live[i])
               l->affinity[i] &= ~clobber;
         }
      }

      /* Update live_in */
      preload_live = bi_postra_liveness_ins(preload_live, ins);
      bi_liveness_ins_update_ra(live, ins);
   }

   block->reg_live_in = preload_live;
}

static void
bi_compute_interference(bi_context *ctx, struct lcra_state *l,
                        unsigned reg_limit)
{
   bi_compute_liveness_ra(ctx);
   bi_postra_liveness(ctx);

   /* The default affinity keeps nodes from starting at r1. A vector that starts at r0, or a
    * word written at an offset, has to stay off it too. */
   const uint64_t reserved = g2_keeps_sample_id(ctx) ? BITFIELD64_BIT(1) : 0;

   bi_foreach_block_rev(ctx, blk) {
      uint8_t *live = mem_dup(blk->live_out, ctx->ssa_alloc);

      bi_mark_interference(blk, l, live, blk->reg_live_out, ctx->ssa_alloc,
                           ctx->inputs->is_blend, reg_limit == 32, ctx->arch,
                           reg_limit == 32 ? 64 : reg_limit, reserved);

      free(live);
   }
}

static struct lcra_state *
bi_allocate_registers(bi_context *ctx, bool *success, unsigned reg_limit)
{
   struct lcra_state *l = lcra_alloc_equations(ctx->ssa_alloc);

   /* Blend shaders are restricted to R0-R15. Other shaders at full
    * occupancy also can access R48-R63. At half occupancy they can access
    * the whole file. */

   uint64_t default_affinity =
      ctx->inputs->is_blend ? BITFIELD64_MASK(16)
      : reg_limit != 32     ? BITFIELD64_MASK(reg_limit)
      : ctx->arch >= 15     ? BITFIELD64_MASK(32)
                  : (BITFIELD64_MASK(16) | (BITFIELD64_MASK(16) << 48));

   /* PAN_G2_PRELOAD_DIRECT: a blend shader may run after any BLEND and reads the coverage
    * from r0 and the sample ID from r1. Blend shaders never write either, and fragment
    * shaders keep r1 for the whole shader. r0 is held by the coverage value, which is
    * pinned there below. */
   const bool g2_direct = ctx->arch >= 15 && ctx->stage == MESA_SHADER_FRAGMENT &&
                          pan_g2_preload_direct();
   if (g2_direct)
      default_affinity &= ctx->inputs->is_blend ? ~BITFIELD64_MASK(2)
                                                : ~BITFIELD64_BIT(1);

   /* To test spilling, mimic a small register file */
   if (bifrost_debug & BIFROST_DBG_SPILL && !ctx->inputs->is_blend && (bifrost_debug & BIFROST_DBG_NOSSARA))
      default_affinity &= BITFIELD64_MASK(48) << 8;

   bi_foreach_instr_global(ctx, ins) {
      bi_foreach_dest(ins, d)
         l->affinity[ins->dest[d].value] = default_affinity;

      /* Blend shaders expect the src colour to be in blend_src0_c0
       * through c3 */
      if (ins->op == BI_OPCODE_BLEND && !ctx->inputs->is_blend) {
         assert(bi_is_ssa(ins->src[0]));
         l->solutions[ins->src[0].value] =
            bi_preload_reg(BI_PRELOAD_BLEND_SRC0_C0, ctx->arch);

         /* The blend shader finds the coverage in r0 */
         if (g2_direct && bi_is_ssa(ins->src[1]))
            l->solutions[ins->src[1].value] =
               bi_preload_reg(BI_PRELOAD_CUMULATIVE_COVERAGE, ctx->arch);

         /* Dual source blend input in blend_src1_c0 through c3 */
         if (bi_is_ssa(ins->src[4]))
            l->solutions[ins->src[4].value] =
               bi_preload_reg(BI_PRELOAD_BLEND_SRC1_C0, ctx->arch);

         /* Writes to blend link */
         if (!bi_is_null(ins->dest[0]))
            l->solutions[ins->dest[0].value] =
               bi_preload_reg(BI_PRELOAD_BLEND_LINK, ctx->arch);
      }

      /* Coverage mask writes stay in the cumulative coverage reg */
      if ((ins->op == BI_OPCODE_ATEST || ins->op == BI_OPCODE_ZS_EMIT) &&
          !bi_is_null(ins->dest[0])) {
         l->solutions[ins->dest[0].value] =
            bi_preload_reg(BI_PRELOAD_CUMULATIVE_COVERAGE, ctx->arch);
      }

      /* Experimentally, it seems coverage masks inputs to ATEST must
       * be in the cumulative coverage reg. Otherwise coverage mask
       * writes do not work with early-ZS with pixel-frequency-shading
       * (this combination of settings is legal if depth/stencil
       * writes are disabled). Allowing a FAU index also seems to
       * work on Valhall, at least.
       */
      if (ins->op == BI_OPCODE_ATEST) {
         assert(bi_is_ssa(ins->src[0]) || ins->src[0].type == BI_INDEX_FAU);
         if (bi_is_ssa(ins->src[0]))
            l->solutions[ins->src[0].value] =
               bi_preload_reg(BI_PRELOAD_CUMULATIVE_COVERAGE, ctx->arch);
      }
   }

   bi_compute_interference(ctx, l, reg_limit);

   /* Coalesce register moves if we're allowed. We need to be careful due
    * to the restricted affinity induced by the blend shader ABI.
    */
   bi_foreach_instr_global(ctx, I) {
      if (I->op != BI_OPCODE_MOV_I32)
         continue;
      if (I->src[0].type != BI_INDEX_REGISTER)
         continue;

      unsigned reg = I->src[0].value;
      unsigned node = I->dest[0].value;

      if (l->solutions[node] != ~0)
         continue;

      uint64_t affinity = l->affinity[node];

      if (ctx->inputs->is_blend) {
         /* We're allowed to coalesce the moves to these */
         affinity |=
            BITFIELD64_BIT(bi_preload_reg(BI_PRELOAD_BLEND_LINK, ctx->arch));
         affinity |= BITFIELD64_BIT(
            bi_preload_reg(BI_PRELOAD_CUMULATIVE_COVERAGE, ctx->arch));
      }

      /* Try to coalesce */
      if ((affinity & BITFIELD64_BIT(reg)) &&
          (lcra_noninterfering(l, node) & BITFIELD64_BIT(reg)))
         l->solutions[node] = reg;
   }

   /* Collect move hints between register-allocated nodes */
   bool hinted = !(bifrost_debug & BIFROST_DBG_NOMOVBIAS) &&
                 !ctx->inputs->is_blend;
   unsigned hint_count = 0;

   if (hinted) {
      l->hint_start = calloc(l->node_count + 2, sizeof(unsigned));

      bi_foreach_instr_global(ctx, I) {
         if (I->op == BI_OPCODE_MOV_I32 && bi_is_ssa(I->dest[0]) &&
             bi_is_ssa(I->src[0]) && I->dest[0].value != I->src[0].value) {
            l->hint_start[I->dest[0].value + 2]++;
            l->hint_start[I->src[0].value + 2]++;
            hint_count += 2;
         }
      }
   }

   l->hint_affinity = ctx->arch >= 15 && (pan_g2_isel() & 64);

   if (hint_count) {
      for (unsigned i = 2; i < l->node_count + 2; ++i)
         l->hint_start[i] += l->hint_start[i - 1];

      l->hints = malloc(hint_count * sizeof(l->hints[0]));

      /* hint_start[i + 1] is the fill cursor for node i; once filled it is
       * the end of node i's range, as lcra_solve_hinted expects. */
      bi_foreach_instr_global(ctx, I) {
         if (I->op == BI_OPCODE_MOV_I32 && bi_is_ssa(I->dest[0]) &&
             bi_is_ssa(I->src[0]) && I->dest[0].value != I->src[0].value) {
            unsigned d = I->dest[0].value, s = I->src[0].value;
            signed delta = (signed)I->src[0].offset - (signed)I->dest[0].offset;

            l->hints[l->hint_start[d + 1]++] =
               (struct lcra_hint){.partner = s, .delta = delta};
            l->hints[l->hint_start[s + 1]++] =
               (struct lcra_hint){.partner = d, .delta = -delta};
         }
      }
   } else {
      free(l->hint_start);
      l->hint_start = NULL;
   }

   /* PAN_G2_ISEL bit 9. A value that ends in a fixed register (the colour a BLEND reads,
    * a staging register) usually gets there through a chain of instructions that each
    * replace it: FCLAMP, CSEL, a copy into the vector. Walk backwards from the fixed
    * register and ask for the same register all along the chain, so that it is free when
    * the next link is written and the final copy is a self-move. */
   if (hinted && ctx->arch >= 15 && (pan_g2_isel() & 512)) {
      l->pref = malloc(l->node_count);
      memset(l->pref, -1, l->node_count);

      for (unsigned i = 0; i < l->node_count; ++i) {
         if (l->solutions[i] != ~0)
            l->pref[i] = l->solutions[i];
      }

      bi_foreach_instr_global_rev(ctx, I) {
         if (I->nr_dests < 1 || bi_is_null(I->dest[0]))
            continue;

         bi_index d = I->dest[0];
         int p = l->pref[d.value];
         if (p < 0)
            continue;

         if (I->op == BI_OPCODE_MOV_I32) {
            bi_index src = I->src[0];
            int q = p + (int)d.offset - (int)src.offset;

            if (bi_is_ssa(src) && l->pref[src.value] < 0 && q >= 0 && q < 64)
               l->pref[src.value] = q;
            continue;
         }

         if (I->nr_dests != 1 || d.offset || bi_count_write_registers(I, 0) != 1)
            continue;

         /* Prefer a source that dies here: its register is free for the result */
         for (unsigned pass = 0; pass < 2; pass++) {
            bool done = false;

            bi_foreach_ssa_src(I, s) {
               bi_index src = I->src[s];

               if (bi_is_staging_src(I, s) || src.offset ||
                   bi_count_read_registers(I, s) != 1 ||
                   l->pref[src.value] >= 0 || (pass == 0 && !src.kill_ssa))
                  continue;

               l->pref[src.value] = p;
               done = true;
               break;
            }
            if (done)
               break;
         }
      }
   }

   /* The hints only reorder the registers tried, but a different choice
    * can still pack worse. Never let them cost a register class or a spill:
    * fall back to the plain first-fit solve on failure. */
   unsigned *initial = NULL;
   if (l->hint_start || l->pref) {
      initial = malloc(l->node_count * sizeof(unsigned));
      memcpy(initial, l->solutions, l->node_count * sizeof(unsigned));
   }

   *success = lcra_solve(l, l->hint_start != NULL || l->pref != NULL);

   if (!*success && initial) {
      memcpy(l->solutions, initial, l->node_count * sizeof(unsigned));
      *success = lcra_solve(l, false);
   }

   free(initial);

   return l;
}

static bi_index
bi_reg_from_index(bi_context *ctx, struct lcra_state *l, bi_index index)
{
   /* Offsets can only be applied when we register allocated an index, or
    * alternatively for FAU's encoding */

   ASSERTED bool is_offset = (index.offset > 0) && (index.type != BI_INDEX_FAU);

   /* Did we run RA for this index at all */
   if (!bi_is_ssa(index)) {
      assert(!is_offset);
      return index;
   }

   /* LCRA didn't bother solving this index (how lazy!) */
   signed solution = l->solutions[index.value];
   if (solution < 0) {
      assert(0 && "no solution for index");
      return index;
   }

   /* todo: do we want to compose with the subword swizzle? */
   bi_index new_index = bi_register(solution + index.offset);
   new_index.swizzle = index.swizzle;
   new_index.abs = index.abs;
   new_index.neg = index.neg;
   return new_index;
}

/* Dual texture instructions write to two sets of staging registers, modeled as
 * two destinations in the IR. The first set is communicated with the usual
 * staging register mechanism. The second set is encoded in the texture
 * operation descriptor. This is quite unusual, and requires the following late
 * fixup.
 */
static void
bi_fixup_dual_tex_register(bi_instr *I)
{
   assert(I->dest[1].type == BI_INDEX_REGISTER);
   assert(I->src[3].type == BI_INDEX_CONSTANT);

   struct bifrost_dual_texture_operation desc = {
      .secondary_register = I->dest[1].value,
   };

   I->src[3].value |= bi_dual_tex_as_u32(desc);
}

static void
bi_install_registers(bi_context *ctx, struct lcra_state *l)
{
   bi_foreach_instr_global(ctx, ins) {
      bi_foreach_dest(ins, d)
         ins->dest[d] = bi_reg_from_index(ctx, l, ins->dest[d]);

      bi_foreach_src(ins, s)
         ins->src[s] = bi_reg_from_index(ctx, l, ins->src[s]);

      if (ins->op == BI_OPCODE_TEXC_DUAL)
         bi_fixup_dual_tex_register(ins);
   }
}

static void
bi_rewrite_index_src_single(bi_instr *ins, bi_index old, bi_index new)
{
   bi_foreach_src(ins, i) {
      if (bi_is_equiv(ins->src[i], old)) {
         ins->src[i].type = new.type;
         ins->src[i].value = new.value;
      }
   }
}

/* If register allocation fails, find the best spill node */

static signed
bi_choose_spill_node(bi_context *ctx, struct lcra_state *l)
{
   /* Pick a node satisfying bi_spill_register's preconditions */
   BITSET_WORD *no_spill = BITSET_CALLOC(l->node_count);

   /* This check does not look at the stage, so outside fragment shaders it also catches
    * whatever shares the register number (the vertex ID). Keep that as it is: only
    * fragment shaders follow PAN_G2_PRELOAD_DIRECT. */
   const unsigned coverage_reg =
      ctx->stage == MESA_SHADER_FRAGMENT
         ? bi_preload_reg(BI_PRELOAD_CUMULATIVE_COVERAGE, ctx->arch)
         : bi_preload_reg_v14_layout(BI_PRELOAD_CUMULATIVE_COVERAGE, ctx->arch);

   bi_foreach_instr_global(ctx, ins) {
      bi_foreach_dest(ins, d) {
         /* Don't allow spilling coverage mask writes because the
          * register preload logic assumes it will stay in the
          * cumulative coverage reg. This could be optimized.
          */
         if (ins->no_spill || ins->op == BI_OPCODE_ATEST ||
             ins->op == BI_OPCODE_ZS_EMIT ||
             (ins->op == BI_OPCODE_MOV_I32 &&
              ins->src[0].type == BI_INDEX_REGISTER &&
              ins->src[0].value == coverage_reg)) {
            BITSET_SET(no_spill, ins->dest[d].value);
         }
      }
   }

   unsigned best_benefit = 0;
   signed best_node = -1;

   /* consider spilling the node that we're trying to allocate,
    * rather the ones interfering with it, if that would be
    * better
    */
   if (!BITSET_TEST(no_spill, l->spill_node)) {
      best_node = l->spill_node;
      best_benefit = lcra_count_constraints(l, best_node);
   }

   if (nodearray_is_sparse(&l->linear[l->spill_node])) {
      nodearray_sparse_foreach(&l->linear[l->spill_node], elem) {
         unsigned i = nodearray_sparse_key(elem);
         unsigned constraint = nodearray_sparse_value(elem);

         /* Only spill nodes that interfere with the node failing
          * register allocation. It's pointless to spill anything else */
         if (!constraint)
            continue;

         if (BITSET_TEST(no_spill, i))
            continue;

         unsigned benefit = lcra_count_constraints(l, i);

         if (benefit > best_benefit) {
            best_benefit = benefit;
            best_node = i;
         }
      }
   } else {
      nodearray_value *row = l->linear[l->spill_node].dense;

      for (unsigned i = 0; i < l->node_count; ++i) {
         /* Only spill nodes that interfere with the node failing
          * register allocation. It's pointless to spill anything else */
         if (!row[i])
            continue;

         if (BITSET_TEST(no_spill, i))
            continue;

         unsigned benefit = lcra_count_constraints(l, i);

         if (benefit > best_benefit) {
            best_benefit = benefit;
            best_node = i;
         }
      }
   }

   free(no_spill);
   return best_node;
}

static unsigned
bi_count_read_index(bi_instr *I, bi_index index)
{
   unsigned max = 0;

   bi_foreach_src(I, s) {
      if (bi_is_equiv(I->src[s], index)) {
         unsigned count = bi_count_read_registers(I, s);
         max = MAX2(max, count + I->src[s].offset);
      }
   }

   return max;
}

/*
 * Wrappers to emit loads/stores to thread-local storage in an appropriate way
 * for the target, so the spill/fill code becomes architecture-independent.
 */

static bi_index
bi_tls_ptr(bool hi)
{
   return bi_fau(BIR_FAU_TLS_PTR, hi);
}

bi_instr *
bi_load_tl(bi_builder *b, unsigned bits, bi_index dst, unsigned offset)
{
   bi_instr *I;
   if (b->shader->arch >= 9) {
      assert(offset < 0x8000);  /* valhall has 16 bit signed offset */
      I = bi_load_to(b, bits, dst, bi_tls_ptr(false), bi_tls_ptr(true),
                     BI_SEG_TL, offset);
   } else {
      I = bi_load_to(b, bits, dst, bi_imm_u32(offset), bi_zero(), BI_SEG_TL, 0);
   }
   I->mem_access = VA_MEMORY_ACCESS_FORCE;

   return I;
}

void
bi_store_tl(bi_builder *b, unsigned bits, bi_index src, unsigned offset)
{
   bi_instr *I;
   if (b->shader->arch >= 9) {
      assert(offset < 0x8000);  /* valhall has 16 bit signed offset */
      I = bi_store(b, bits, src, bi_tls_ptr(false), bi_tls_ptr(true), BI_SEG_TL,
                   offset);
   } else {
      I = bi_store(b, bits, src, bi_imm_u32(offset), bi_zero(), BI_SEG_TL, 0);
   }
   I->mem_access = VA_MEMORY_ACCESS_FORCE;
}

static void
bi_compute_reg_alignment(bi_context *ctx)
{
   unsigned idx;
   unsigned count;
   ctx->reg_alignment = rzalloc_array(ctx, uint8_t, ctx->ssa_alloc);
   bi_foreach_instr_global(ctx, I) {
      bi_foreach_ssa_dest(I, d) {
         idx = I->dest[d].value;
         count = bi_count_write_registers(I, d) + I->dest[d].offset;
         /* 5-7 for a TEX_DUAL result */
         if (count == 3) count = 4;
         else if (count > 4) count = 8;
         assert(idx < ctx->ssa_alloc);
         ctx->reg_alignment[idx] = MAX2(count*4, ctx->reg_alignment[idx]);
      }
      bi_foreach_ssa_src(I, s) {
         idx = I->src[s].value;
         count = bi_count_read_index(I, I->src[s]);
         /* 5-7 for a TEX_DUAL result */
         if (count == 3) count = 4;
         else if (count > 4) count = 8;
         assert(idx < ctx->ssa_alloc);
         ctx->reg_alignment[idx] = MAX2(count*4, ctx->reg_alignment[idx]);
      }
   }
}

/* Once we've chosen a spill node, spill it and return new (aligned) offset */

static unsigned
bi_spill_register(bi_context *ctx, bi_index index, uint32_t offset,
                  bi_index spill_point)
{
   bi_builder b = {.shader = ctx};
   if (!ctx->reg_alignment)
      bi_compute_reg_alignment(ctx);
   assert(index.value < ctx->ssa_alloc);
   unsigned channels = ctx->reg_alignment[index.value] / 4;
   assert(channels > 0);
   unsigned alignment = (ctx->arch >= 9) ? ctx->reg_alignment[index.value] : 4;

   /* first figure out the alignment we will need, based on the
    * maximum count we see
    */
   offset = ALIGN_POT(offset, alignment);

   /* Spill after every store, fill before every load */
   bi_foreach_block(ctx, block) {
      bool fill = true;
      bool found_spill_point = false;
      bi_foreach_instr_in_block_safe(block, I) {
         bi_foreach_dest(I, d) {
            if (bi_is_equiv(I->dest[d], spill_point)) {
               found_spill_point = true;
               fill = true;
            }
            if (!bi_is_equiv(I->dest[d], index))
               continue;

            I->no_spill = true;
            unsigned count = bi_count_write_registers(I, d);
            unsigned extra = I->dest[d].offset;
            b.cursor = bi_after_instr(I);

            /* A STORE takes at most four registers; a TEX_DUAL writes up to eight. */
            for (unsigned c = 0; c < count; c += 4) {
               bi_index src = index;
               src.offset = extra + c;
               bi_store_tl(&b, MIN2(count - c, 4) * 32, src,
                           offset + ((extra + c) * 4));
            }

            /* Don't disable filling if spill_point is before index. */
            fill = found_spill_point;
         }

         if (bi_has_arg(I, index) && fill &&
             bi_count_read_index(I, index) > 4) {
            /* Only a TEX_DUAL result is this wide, and a LOAD takes at most four
             * registers: fill each source that reads it on its own. */
            b.cursor = bi_before_instr(I);
            bi_foreach_src(I, s) {
               if (!bi_is_equiv(I->src[s], index))
                  continue;

               unsigned n = bi_count_read_registers(I, s);
               unsigned at = offset + I->src[s].offset * 4;
               bi_index tmp = bi_temp(ctx);
               I->src[s].type = tmp.type;
               I->src[s].value = tmp.value;
               I->src[s].offset = 0;

               bi_instr *ld = bi_load_tl(&b, n * 32, tmp, at);
               ld->no_spill = true;
            }
         } else if (bi_has_arg(I, index) && fill) {
            b.cursor = bi_before_instr(I);
            bi_index tmp = bi_temp(ctx);

            unsigned bits = bi_count_read_index(I, index) * 32;
            bi_rewrite_index_src_single(I, index, tmp);

            bi_instr *ld = bi_load_tl(&b, bits, tmp, offset);
            ld->no_spill = true;
         }
      }
   }

   return offset + (channels * 4);
}

/*
 * For transition, lower collects and splits before RA, rather than after RA.
 * LCRA knows how to deal with offsets (broken SSA), but not how to coalesce
 * these vector moves.
 */
static void
bi_lower_vector(bi_context *ctx, unsigned first_reg)
{
   bi_index *remap = calloc(ctx->ssa_alloc, sizeof(bi_index));

   bi_foreach_instr_global_safe(ctx, I) {
      bi_builder b = bi_init_builder(ctx, bi_after_instr(I));

      if (I->op == BI_OPCODE_SPLIT_I32) {
         bi_index src = I->src[0];
         assert(src.offset == 0);

         bi_foreach_dest(I, i) {
            src.offset = i;
            bi_mov_i32_to(&b, I->dest[i], src);

            if (I->dest[i].value < first_reg)
               remap[I->dest[i].value] = src;
         }

         bi_remove_instruction(I);
      } else if (I->op == BI_OPCODE_COLLECT_I32) {
         bi_index dest = I->dest[0];
         assert(dest.offset == 0);
         assert(((dest.value < first_reg) || I->nr_srcs == 1) &&
                "nir_lower_phis_to_scalar");

         bi_foreach_src(I, i) {
            if (bi_is_null(I->src[i]))
               continue;

            dest.offset = i;
            bi_mov_i32_to(&b, dest, I->src[i]);
         }

         bi_remove_instruction(I);
      }
   }

   bi_foreach_instr_global(ctx, I) {
      bi_foreach_ssa_src(I, s) {
         if (I->src[s].value < first_reg && !bi_is_null(remap[I->src[s].value]))
            bi_replace_src(I, s, remap[I->src[s].value]);
      }
   }

   free(remap);

   /* After generating a pile of moves, clean up */
   bi_compute_liveness_ra(ctx);

   bi_foreach_block_rev(ctx, block) {
      uint8_t *live = rzalloc_array(block, uint8_t, ctx->ssa_alloc);

      bi_foreach_successor(block, succ) {
         for (unsigned i = 0; i < ctx->ssa_alloc; ++i)
            live[i] |= succ->live_in[i];
      }

      bi_foreach_instr_in_block_safe_rev(block, ins) {
         bool all_null = true;

         bi_foreach_dest(ins, d) {
            if (live[ins->dest[d].value] & bi_writemask(ins, d))
               all_null = false;
         }

         if (all_null && !bi_side_effects(ins))
            bi_remove_instruction(ins);
         else
            bi_liveness_ins_update_ra(live, ins);
      }

      ralloc_free(block->live_in);
      block->live_in = live;
   }
}

/*
 * Check if the instruction requires a "tied" operand. Such instructions MUST
 * allocate their source and destination to the same register. This is a
 * constraint on RA, and may require extra moves.
 *
 * In particular, this is the case for Bifrost instructions that both read and
 * write with the staging register mechanism.
 */
static bool
bi_is_tied(const bi_instr *I)
{
   return (I->op == BI_OPCODE_TEXC || I->op == BI_OPCODE_TEXC_DUAL ||
           I->op == BI_OPCODE_ATOM_RETURN_I32 || I->op == BI_OPCODE_AXCHG_I32 ||
           I->op == BI_OPCODE_ACMPXCHG_I32 || I->op == BI_OPCODE_AXCHG_I64 ||
           I->op == BI_OPCODE_ACMPXCHG_I64) &&
          !bi_is_null(I->src[0]);
}

/*
 * For transition, coalesce tied operands together, as LCRA knows how to handle
 * non-SSA operands but doesn't know about tied operands.
 *
 * This breaks the SSA form of the program, but that doesn't matter for LCRA.
 */
static void
bi_coalesce_tied(bi_context *ctx)
{
   if (ctx->reg_alignment) {
      ralloc_free(ctx->reg_alignment);
      ctx->reg_alignment = NULL;
   }
   bi_foreach_instr_global(ctx, I) {
      if (!bi_is_tied(I))
         continue;

      bi_builder b = bi_init_builder(ctx, bi_before_instr(I));
      unsigned n = bi_count_read_registers(I, 0);

      bi_index dst = I->dest[0], src = I->src[0];
      assert(dst.offset == 0);
      for (unsigned i = 0; i < n; ++i) {
         bi_mov_i32_to(&b, dst, src);
         dst.offset++;
         src.offset++;
      }

      bi_replace_src(I, 0, I->dest[0]);
   }
}

static unsigned
find_or_allocate_temp(unsigned *map, unsigned value, unsigned *alloc)
{
   if (!map[value])
      map[value] = ++(*alloc);

   assert(map[value]);
   return map[value] - 1;
}

/* Reassigns numbering to get rid of gaps in the indices and to prioritize
 * smaller register classes */

static void
squeeze_index(bi_context *ctx)
{
   unsigned *map = rzalloc_array(ctx, unsigned, ctx->ssa_alloc);
   ctx->ssa_alloc = 0;

   bi_foreach_instr_global(ctx, I) {
      bi_foreach_dest(I, d)
         I->dest[d].value =
            find_or_allocate_temp(map, I->dest[d].value, &ctx->ssa_alloc);

      bi_foreach_ssa_src(I, s)
         I->src[s].value =
            find_or_allocate_temp(map, I->src[s].value, &ctx->ssa_alloc);
   }

   ralloc_free(map);
}

static void
bi_mov_words_to(bi_builder *b, bi_index dst, bi_index src, unsigned words)
{
   assert(words >= 1 && words <= 4);

   for (unsigned i = 0; i < words; ++i) {
      bi_index word_dst = dst, word_src = src;
      word_dst.offset += i;
      word_src.offset += i;

      bi_mov_i32_to(b, word_dst, word_src);
   }
}

/*
 * Brainless out-of-SSA pass. The eventual goal is to go out-of-SSA after RA and
 * coalesce implicitly with biased colouring in a tree scan allocator. For now,
 * this should be good enough for LCRA.
 */
/* A spilled phi is stored straight into its slot at the end of each predecessor when every
 * predecessor has the phi's block as its only successor and no source is a slot that another
 * phi of the block writes on the same edge. */
static bool
g2_direct_mem_phi(bi_context *ctx, bi_instr *I, bi_block *block)
{
   if (ctx->arch < 9 || !I->dest[0].memory)
      return false;

   unsigned words = I->table ? I->table : 1;

   bi_foreach_predecessor(block, pred) {
      if ((*pred)->successors[1])
         return false;

      bi_index src = I->src[bi_predecessor_index(block, *pred)];
      if (src.type != BI_INDEX_NORMAL && src.type != BI_INDEX_CONSTANT)
         return false;
      if (!src.memory)
         continue;

      bi_foreach_instr_in_block(block, P) {
         if (P->op != BI_OPCODE_PHI || P == I || !P->dest[0].memory)
            continue;
         const bi_index own = P->src[bi_predecessor_index(block, *pred)];
         if (own.memory && own.value == P->dest[0].value)
            continue;

         unsigned pw = P->table ? P->table : 1;
         if (src.value < P->dest[0].value + pw * 4 &&
             P->dest[0].value < src.value + words * 4)
            return false;
      }
   }
   return true;
}

/* How the edges of spilled phis were lowered, for PAN_G2_RA_STATS. */
struct g2_phi_stats {
   unsigned same, mem, reg, imm, via_mem, via_reg, via_imm;
};

static unsigned
bi_out_of_ssa(bi_context *ctx, struct g2_phi_stats *stats)
{
   bi_index zero = bi_fau(BIR_FAU_IMMEDIATE | 0, false);
   unsigned first_reg = ctx->ssa_alloc;
   bool allow_propagate;

   /* Trivially lower phis */
   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block_safe(block, I) {
         if (I->op != BI_OPCODE_PHI)
            break;

         unsigned words = I->table ? I->table : 1;
         assert(words >= 1 && words <= 4);

         if (g2_direct_mem_phi(ctx, I, block))
            continue;

         /* Assign a register for the phi */
         bi_index reg = bi_temp(ctx);
         assert(reg.value >= first_reg);

         /* Lower to a move in each predecessor. The destinations
          * cannot interfere so these can be sequentialized
          * in arbitrary order.
          */
         bi_foreach_predecessor(block, pred) {
            bi_builder b = bi_init_builder(ctx, bi_after_block_logical(*pred));
            unsigned i = bi_predecessor_index(block, *pred);

            assert(!I->src[i].abs);
            assert(!I->src[i].neg);
            assert(I->src[i].swizzle == BI_SWIZZLE_H01);

            if (I->dest[0].memory) {
               if (I->src[i].memory)
                  stats->via_mem++;
               else if (I->src[i].type == BI_INDEX_CONSTANT)
                  stats->via_imm++;
               else
                  stats->via_reg++;
            }

            if (I->src[i].memory)
               /* spilled register, need to un-spill */
               bi_load_tl(&b, words * 32, reg, I->src[i].value);
            else if (ctx->arch >= 9 && I->src[i].type == BI_INDEX_CONSTANT) {
               /* MOV of immediate needs lowering on Valhall */
               for (unsigned w = 0; w < words; ++w) {
                  bi_index word_reg = reg;
                  word_reg.offset += w;
                  bi_iadd_imm_i32_to(&b, word_reg, zero,
                                     w == 0 ? I->src[i].value : 0);
               }
            } else
               bi_mov_words_to(&b, reg, I->src[i], words);
         }

         /* Replace the phi with a move */
         allow_propagate = true;
         bi_builder b = bi_init_builder(ctx, bi_before_instr(I));
         if (I->dest[0].memory) {
            /* dest was spilled to memory */
            bi_store_tl(&b, words * 32, reg, I->dest[0].value);
            allow_propagate = false;
         } else if (ctx->arch >= 9 && reg.type == BI_INDEX_CONSTANT)
            /* MOV of immediate needs lowering on Valhall */
            bi_iadd_imm_i32_to(&b, I->dest[0], zero, reg.value);
         else
            bi_mov_words_to(&b, I->dest[0], reg, words);
         bi_remove_instruction(I);

         /* Propagate that move within the block. The destination
          * is SSA and the source is not written in this block,
          * so this is legal. The move itself will be DCE'd if
          * possible in the next pass.
          */
         bi_foreach_instr_in_block_rev(block, prop) {
            if (prop->op == BI_OPCODE_PHI || !allow_propagate)
               break;

            bi_foreach_src(prop, s) {
               if (bi_is_equiv(prop->src[s], I->dest[0])) {
                  bi_replace_src(prop, s, reg);
               }
            }
         }
      }

      /* Routing a spilled phi through a register keeps one register per phi live across the
       * edge, which for a loop resetting many spilled accumulators is more than the whole
       * file. These stores come after the loads emitted above for the other phis, so they
       * cannot clobber a slot still to be read. The moves for those phis now sit between
       * the remaining ones. */
      bi_foreach_instr_in_block_safe(block, I) {
         if (I->op != BI_OPCODE_PHI)
            continue;

         unsigned words = I->table ? I->table : 1;

         bi_foreach_predecessor(block, pred) {
            bi_builder b = bi_init_builder(ctx, bi_after_block_logical(*pred));
            bi_index src = I->src[bi_predecessor_index(block, *pred)];

            if (src.memory && src.value == I->dest[0].value)
               stats->same++;
            else if (src.memory)
               stats->mem++;
            else if (src.type == BI_INDEX_CONSTANT)
               stats->imm++;
            else
               stats->reg++;

            if (src.memory) {
               if (src.value != I->dest[0].value) {
                  bi_index tmp = bi_temp(ctx);
                  bi_load_tl(&b, words * 32, tmp, src.value);
                  bi_store_tl(&b, words * 32, tmp, I->dest[0].value);
               }
            } else if (src.type == BI_INDEX_CONSTANT) {
               bi_index tmp = bi_temp(ctx);
               for (unsigned w = 0; w < words; ++w) {
                  bi_index word_reg = tmp;
                  word_reg.offset += w;
                  bi_iadd_imm_i32_to(&b, word_reg, zero, w == 0 ? src.value : 0);
               }
               bi_store_tl(&b, words * 32, tmp, I->dest[0].value);
            } else {
               bi_store_tl(&b, words * 32, src, I->dest[0].value);
            }
         }

         bi_remove_instruction(I);
      }
   }

   /* Try to locally propagate the moves we created. We need to be extra
    * careful because we're not in SSA at this point, as such this
    * algorithm is quadratic. This will go away when we go out of SSA after
    * RA.
    */
   BITSET_WORD *used = BITSET_CALLOC(ctx->ssa_alloc);
   BITSET_WORD *multiple_uses = BITSET_CALLOC(ctx->ssa_alloc);

   bi_foreach_instr_global(ctx, I) {
      bi_foreach_ssa_src(I, s) {
         if (BITSET_TEST(used, I->src[s].value))
            BITSET_SET(multiple_uses, I->src[s].value);
         else
            BITSET_SET(used, I->src[s].value);
      }
   }

   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block_safe_rev(block, mov) {
         /* Match "reg = ssa" */
         if (mov->op != BI_OPCODE_MOV_I32)
            continue;
         if (mov->dest[0].type != BI_INDEX_NORMAL)
            continue;
         if (mov->dest[0].value < first_reg)
            continue;
         if (!bi_is_ssa(mov->src[0]))
            continue;
         if (mov->src[0].value >= first_reg)
            continue;
         if (BITSET_TEST(multiple_uses, mov->src[0].value))
            continue;

         bool found = false;

         /* Look locally for the write of the SSA */
         bi_foreach_instr_in_block_rev(block, I) {
            bool bail = false;

            bi_foreach_src(I, s) {
               /* Bail: write-after-read */
               if (bi_is_equiv(I->src[s], mov->dest[0]))
                  bail = true;
            }

            if (bail)
               break;

            bi_foreach_dest(I, d) {
               /* Bail: write-after-write */
               if (bi_is_equiv(I->dest[d], mov->dest[0]))
                  break;

               if (!bi_is_equiv(I->dest[d], mov->src[0]))
                  continue;

               /* We found it, replace */
               I->dest[d] = bi_replace_index(I->dest[d], mov->dest[0]);
               found = true;
               break;
            }

            if (found)
               break;
         }

         if (found)
            bi_remove_instruction(mov);
      }
   }

   free(used);
   free(multiple_uses);
   return first_reg;
}

static bool
op_is_load(enum bi_opcode op)
{
   switch (op) {
   case BI_OPCODE_LOAD_I8:
   case BI_OPCODE_LOAD_I16:
   case BI_OPCODE_LOAD_I24:
   case BI_OPCODE_LOAD_I32:
   case BI_OPCODE_LOAD_I48:
   case BI_OPCODE_LOAD_I64:
   case BI_OPCODE_LOAD_I96:
   case BI_OPCODE_LOAD_I128:
      return true;
   default:
      return false;
   }
}

static bool
op_is_store(enum bi_opcode op)
{
   switch (op) {
   case BI_OPCODE_STORE_I8:
   case BI_OPCODE_STORE_I16:
   case BI_OPCODE_STORE_I24:
   case BI_OPCODE_STORE_I32:
   case BI_OPCODE_STORE_I48:
   case BI_OPCODE_STORE_I64:
   case BI_OPCODE_STORE_I96:
   case BI_OPCODE_STORE_I128:
      return true;
   default:
      return false;
   }
}

static bool
g2_forward_saved_fill(bi_block *block, bi_instr *load, unsigned reg)
{
   const unsigned dst = load->dest[0].value;
   const uint64_t bit = BITFIELD64_BIT(dst);
   bi_index *uses[8];
   unsigned count = 0, distance = 0;

   bi_foreach_instr_in_block_from(block, I, bi_next_op(load)) {
      if (++distance > 32 || bi_is_branch(I))
         return false;

      if (bi_instr_read_mask(I, false) & bit) {
         const struct va_opcode_info *info = &valhall_opcodes[I->op];
         if (info->unit > VA_UNIT_SFU || !info->has_dest ||
             info->nr_staging_srcs || info->nr_staging_dests ||
             info->nr_srcs != I->nr_srcs || bi_get_opcode_props(I)->message ||
             bi_side_effects(I))
            return false;

         bi_foreach_src(I, s) {
            if (I->src[s].type != BI_INDEX_REGISTER)
               continue;
            if (bi_count_read_registers(I, s) != 1 ||
                va_src_info(I->op, s).size == VA_SIZE_64)
               return false;
            if (I->src[s].value == dst) {
               if (count == ARRAY_SIZE(uses))
                  return false;
               uses[count++] = &I->src[s];
            }
         }
      }

      if (!(bi_instr_write_mask(I) & bit))
         continue;

      if (!count || I->nr_dests != 1 || I->dest[0].type != BI_INDEX_REGISTER ||
          I->dest[0].swizzle != BI_SWIZZLE_H01)
         return false;

      for (unsigned i = 0; i < count; ++i)
         uses[i]->value = reg;
      return true;
   }

   return false;
}

struct g2_slot_live {
   uint64_t use, def, in, out;
};

static uint64_t
g2_slot_registers(bi_context *ctx, uint64_t slots, uint64_t available[64])
{
   struct g2_slot_live *live = calloc(ctx->num_blocks, sizeof(*live));
   if (!live)
      return 0;

   u_worklist worklist;
   bi_worklist_init(ctx, &worklist);
   bi_foreach_block(ctx, block) {
      struct g2_slot_live *b = &live[block->index];
      bi_foreach_instr_in_block(block, I) {
         if (va_direct_tls_words(I) != 1)
            continue;
         uint64_t slot = BITFIELD64_BIT(I->byte_offset / 4) & slots;
         if (I->nr_dests)
            b->use |= slot & ~b->def;
         else
            b->def |= slot;
      }
      bi_worklist_push_tail(&worklist, block);
   }

   while (!u_worklist_is_empty(&worklist)) {
      bi_block *block = bi_worklist_pop_tail(&worklist);
      struct g2_slot_live *b = &live[block->index];
      bi_foreach_successor(block, succ)
         b->out |= live[succ->index].in;
      uint64_t in = b->use | (b->out & ~b->def);
      if (in != b->in) {
         b->in = in;
         bi_foreach_predecessor(block, pred)
            bi_worklist_push_head(&worklist, *pred);
      }
   }
   u_worklist_fini(&worklist);

   slots &= ~live[bi_start_block(&ctx->blocks)->index].in;
   bi_postra_liveness(ctx);
   bi_foreach_block(ctx, block) {
      uint64_t active = live[block->index].out & slots;
      uint64_t regs = block->reg_live_out;
      bi_foreach_instr_in_block_rev(block, I) {
         uint64_t slot = va_direct_tls_words(I) == 1 ?
                            (BITFIELD64_BIT(I->byte_offset / 4) & slots) : 0;
         uint64_t busy = regs | bi_instr_read_mask(I, false) | bi_instr_write_mask(I);
         u_foreach_bit64(s, active | slot)
            available[s] &= ~busy;
         regs = bi_postra_liveness_ins(regs, I);
         active = I->nr_dests ? active | slot : active & ~slot;
      }
   }
   free(live);
   return slots;
}

static bool
g2_keep_spills_in_registers(bi_context *ctx, unsigned bytes)
{
   bi_block *entry = bi_start_block(&ctx->blocks);
   const bool local = pan_g2_spill() & BITFIELD_BIT(4);
   uint64_t free_regs = UINT64_MAX << 48;
   uint64_t available[64];
   uint64_t stored = 0, blocked = 0;
   unsigned reads[64] = {0};
   unsigned regs[64] = {0};

   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block(block, I) {
         if (!local) {
            free_regs &= ~(bi_instr_read_mask(I, false) | bi_instr_write_mask(I));
         } else {
            bi_foreach_dest(I, d) {
               if (I->dest[d].type == BI_INDEX_REGISTER && I->dest[d].swizzle != BI_SWIZZLE_H01)
                  free_regs &= ~bi_instr_write_mask(I);
            }
         }
         if (!free_regs)
            return false;

         unsigned words = va_direct_tls_words(I);
         if (!words) {
            if ((op_is_load(I->op) || op_is_store(I->op)) && I->seg == BI_SEG_TL)
               return false;
            bi_foreach_src(I, s) {
               if (I->src[s].type == BI_INDEX_FAU && I->src[s].value == BIR_FAU_TLS_PTR)
                  return false;
            }
            continue;
         }

         unsigned slot = I->byte_offset / 4;
         if (slot + words > ARRAY_SIZE(reads) || (slot + words) * 4 > bytes)
            return false;
         uint64_t mask = BITFIELD64_MASK(words) << slot;
         bool load = I->nr_dests != 0;
         bi_index r = load ? I->dest[0] : I->src[0];
         if (words != 1 || r.type != BI_INDEX_REGISTER ||
             !bi_is_value_equiv(r, bi_register(r.value))) {
            blocked |= mask;
         } else if (load) {
            if (!local && !(stored & mask))
               blocked |= mask;
            reads[slot]++;
         } else {
            if (!local && (block != entry || (stored & mask)))
               blocked |= mask;
            stored |= mask;
         }
      }
   }

   uint64_t slots = stored & ~blocked;
   if (!slots)
      return false;
   u_foreach_bit64(s, slots)
      available[s] = free_regs;
   if (local)
      slots = g2_slot_registers(ctx, slots, available);
   bool changed = false;
   while (free_regs && slots) {
      unsigned best = 0, score = 0;
      u_foreach_bit64(slot, slots) {
         if (reads[slot] > score && (available[slot] & free_regs)) {
            best = slot;
            score = reads[slot];
         }
      }
      if (!score)
         break;
      regs[best] = ffsll(available[best] & free_regs) - 1;
      free_regs &= ~BITFIELD64_BIT(regs[best]);
      changed = true;
      slots &= ~BITFIELD64_BIT(best);
   }

   if (!changed)
      return false;

   const bool forward = !local && (pan_g2_spill() & BITFIELD_BIT(3));
   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block_safe(block, I) {
         if (va_direct_tls_words(I) != 1 || !regs[I->byte_offset / 4])
            continue;
         bi_index saved = bi_register(regs[I->byte_offset / 4]);
         bi_builder b = bi_init_builder(ctx, bi_before_instr(I));
         if (I->nr_dests) {
            if (!forward || !g2_forward_saved_fill(block, I, saved.value))
               bi_mov_i32_to(&b, I->dest[0], saved);
         } else {
            bi_mov_i32_to(&b, saved, I->src[0]);
         }
         bi_remove_instruction(I);
      }
   }
   return true;
}

static void
compute_spill_cost(bi_context *ctx)
{
   void *mctx = ralloc_context(NULL);

   /* Required for finding blocks belonging to loops. */
   bi_calc_dominance(ctx);

   /* The cost of a spill/fill is just 10*block_depth for now. */

   uint32_t *block_depth = rzalloc_array(mctx, uint32_t, ctx->num_blocks);
   BITSET_WORD *loop_block = BITSET_RZALLOC(mctx, ctx->num_blocks);

   bi_foreach_block(ctx, block) {
      if (!block->loop_header)
         continue;

      bi_find_loop_blocks(ctx, block, loop_block);

      for (uint32_t b = 0; b < ctx->num_blocks; ++b) {
         if (BITSET_TEST(loop_block, b))
            block_depth[b] += 1;
      }
   }

   unsigned spills = 0, fills = 0;
   uint64_t cost = 0;
   bi_foreach_block(ctx, block) {
      uint64_t per_spill_cost = 10 * (block_depth[block->index] + 1);
      bi_foreach_instr_in_block(block, I) {
         if (op_is_load(I->op) && I->seg == BI_SEG_TL) {
            fills++;
            cost += per_spill_cost;
         } else if (op_is_store(I->op) && I->seg == BI_SEG_TL) {
            spills++;
            cost += per_spill_cost;
         }
      }
   }

   ctx->spills = spills;
   ctx->fills = fills;
   ctx->spill_cost = cost;

   ralloc_free(mctx);
}

void
bi_register_allocate(bi_context *ctx)
{
   struct lcra_state *l = NULL;
   bool success = false;

   unsigned iter_count = 0;
   unsigned max_iters = 2000;
   /* Number of bytes of memory we've spilled into */
   unsigned spill_count = ctx->info.tls_size;
   unsigned g2_ssa_spill_bytes = 0;
   unsigned g2_pre_spills = 0, g2_pre_fills = 0;
   unsigned g2_demand = 0;

   if (ctx->arch >= 9)
      va_lower_split_64bit(ctx);

   /* get estimate of register demand (must be done in SSA form)
    * and do a preliminary spill; this doesn't have to be perfect,
    * since register allocation can spill too, but RA is really slow
    * so the closer we get to having enough registers free, the better
    */
   if (!(bifrost_debug & BIFROST_DBG_NOSSARA)) {
      unsigned regs_to_use =
         ((bifrost_debug & BIFROST_DBG_SPILL) && !ctx->inputs->is_blend) ? 16 :
         ctx->g2_reg_cap ? ctx->g2_reg_cap : BI_MAX_REGS;
      bool verbose = bifrost_debug & BIFROST_DBG_VERBOSE;

      bi_compute_liveness_ssa(ctx);
      if (verbose) {
         bi_print_shader(ctx, stderr);
      }
      unsigned register_demand = bi_calc_register_demand(ctx);
      g2_demand = register_demand;
      ctx->g2_demand = register_demand;
      if (register_demand > regs_to_use) {
         /* spill registers if we can */
         if (ctx->inputs->is_blend)
            UNREACHABLE("Blend shaders may not spill");

         /* g2_try_slack() goes up to 30; a register cap can be as low as 16. */
         bi_spill_ssa(ctx, regs_to_use - MIN2(ctx->g2_ssa_slack, regs_to_use / 2));
         spill_count += bi_lower_spill(ctx, spill_count);

         /* By default, we use packed TLS addressing on Valhall.
          * We cannot cross 16 byte boundaries with packed TLS
          * addressing. Align to ensure this doesn't happen. This
          * could be optimized a bit.
          */
         if (ctx->arch >= 9)
            spill_count = ALIGN_POT(spill_count, 16);
         g2_ssa_spill_bytes = spill_count;
         if (verbose) {
            fprintf(stderr, "\nspill_registers=%d\n", spill_count);
            bi_print_shader(ctx, stderr);
         }
      }
   }

   /* Lower tied operands. SSA is broken from here on. */
   struct g2_phi_stats phi_stats = {0};
   unsigned first_reg = bi_out_of_ssa(ctx, &phi_stats);
   bi_lower_vector(ctx, first_reg);
   bi_coalesce_tied(ctx);
   squeeze_index(ctx);

   if (getenv("PAN_G2_RA_STATS")) {
      compute_spill_cost(ctx);
      g2_pre_spills = ctx->spills;
      g2_pre_fills = ctx->fills;
   }

   /* Try with reduced register pressure to improve thread count */
   if (ctx->arch >= 7) {
      l = bi_allocate_registers(ctx, &success, 32);

      if (success) {
         ctx->info.work_reg_count = 32;
      } else {
         lcra_free(l);
         l = NULL;
      }
   }

   /* v15 can allocate registers in steps of 16 per thread; try an
    * intermediate size before using the whole register file. */
   if (!success && ctx->arch >= 15 && !ctx->inputs->is_blend &&
       ctx->g2_reg_cap != 32) {
      l = bi_allocate_registers(ctx, &success, 48);

      if (success) {
         ctx->info.work_reg_count = 48;
      } else {
         lcra_free(l);
         l = NULL;
      }
   }

   /* Otherwise, use the register file and spill until we succeed */
   const unsigned reg_limit = ctx->g2_reg_cap ? ctx->g2_reg_cap : BI_MAX_REGS;
   while (!success && ((iter_count++) < max_iters)) {
      l = bi_allocate_registers(ctx, &success, reg_limit);

      if (success) {
         ctx->info.work_reg_count = reg_limit;
      } else if (ctx->g2_lcra_cap && iter_count >= ctx->g2_lcra_cap) {
         /* The caller compiles the shader again the default way. */
         ctx->g2_lcra_gave_up = true;
         lcra_free(l);
         return;
      } else {
         signed spill_node = bi_choose_spill_node(ctx, l);

         if (spill_node == -1)
            UNREACHABLE("Failed to choose spill node\n");

         if (ctx->inputs->is_blend)
            UNREACHABLE("Blend shaders may not spill");

         spill_count =
            bi_spill_register(ctx, bi_get_index(spill_node), spill_count,
                              bi_get_index(l->spill_node));

         lcra_free(l);
         l = NULL;
         /* In case the spill affected an instruction with tied
          * operands, we need to fix up.
          */
         bi_coalesce_tied(ctx);
      }
   }

   compute_spill_cost(ctx);
   ctx->g2_lcra_iters = iter_count;

   if (getenv("PAN_G2_RA_STATS"))
      fprintf(stderr, "RA_STATS demand=%u ssa_spill_bytes=%u lcra_iters=%u final_bytes=%u spills=%u fills=%u ssa_spills=%u ssa_fills=%u\n",
              g2_demand, g2_ssa_spill_bytes, iter_count, spill_count, ctx->spills,
              ctx->fills, g2_pre_spills, g2_pre_fills);
   if (getenv("PAN_G2_RA_STATS") && spill_count)
      fprintf(stderr, "PHI_STATS same=%u mem=%u reg=%u imm=%u via_mem=%u via_reg=%u via_imm=%u\n",
              phi_stats.same, phi_stats.mem, phi_stats.reg, phi_stats.imm, phi_stats.via_mem,
              phi_stats.via_reg, phi_stats.via_imm);

   assert(success);
   assert(l != NULL);

   const bool no_scratch = !ctx->info.tls_size;
   if (ctx->arch >= 9)
      spill_count = ALIGN_POT(spill_count, 16);
   ctx->info.tls_size = spill_count;
   bi_install_registers(ctx, l);
   bool reduced = false;
   if (ctx->arch == 15 && !ctx->nir->info.internal && no_scratch && spill_count) {
      if (ctx->stage == MESA_SHADER_COMPUTE && ctx->info.work_reg_count == BI_MAX_REGS &&
          spill_count <= 256 && (pan_g2_spill() & (BITFIELD_BIT(2) | BITFIELD_BIT(4))))
         reduced = g2_keep_spills_in_registers(ctx, spill_count);
      else if (ctx->stage == MESA_SHADER_FRAGMENT && !ctx->inputs->is_blend &&
               (pan_g2_spill() & BITFIELD_BIT(10)))
         reduced = bi_opt_reuse_tls_fills(ctx);
   }
   if (reduced) {
      const unsigned spills = ctx->spills, fills = ctx->fills;
      const uint64_t cost = ctx->spill_cost;
      compute_spill_cost(ctx);
      ctx->g2_saved_spills = spills - ctx->spills;
      ctx->g2_saved_fills = fills - ctx->fills;
      ctx->g2_saved_spill_cost = cost - ctx->spill_cost;
      if (getenv("PAN_G2_RA_STATS"))
         fprintf(stderr, "RA_TLS remaining_spills=%u remaining_fills=%u\n",
                 ctx->spills, ctx->fills);
      ctx->spills = spills;
      ctx->fills = fills;
      ctx->spill_cost = cost;
   }

   lcra_free(l);
}
