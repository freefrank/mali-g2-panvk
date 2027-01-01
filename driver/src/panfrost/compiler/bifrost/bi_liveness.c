/*
 * Copyright (C) 2020 Collabora, Ltd.
 * Copyright (C) 2018-2019 Alyssa Rosenzweig
 * Copyright © 2014 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#include "util/u_memory.h"
#include "compiler.h"

/* Returns how many more values are live before the instruction than after it */
signed
bi_liveness_ins_update_ssa(BITSET_WORD *live, const bi_instr *I)
{
   signed change = 0;

   bi_foreach_dest(I, d) {
      change -= BITSET_TEST(live, I->dest[d].value);
      BITSET_CLEAR(live, I->dest[d].value);
   }

   bi_foreach_ssa_src(I, s) {
      /* If the source is not live after this instruction, but becomes live
       * at this instruction, this is the use that kills the source
       */
      I->src[s].kill_ssa = !BITSET_TEST(live, I->src[s].value);
      change += I->src[s].kill_ssa;
      BITSET_SET(live, I->src[s].value);
   }

   return change;
}

void
bi_compute_liveness_ssa(bi_context *ctx)
{
   /* Blocks whose live out set grew since they were last looked at. Going backwards
    * over the shader until none is left, a block comes after what it branches to,
    * except at the end of a loop: that takes fewer visits than a queue.
    */
   BITSET_WORD *pending = BITSET_CALLOC(ctx->num_blocks);

   /* One array for all sets, which takes the place of any previous liveness */
   unsigned words = BITSET_WORDS(ctx->ssa_alloc);
   BITSET_WORD *restrict live = malloc(words * sizeof(BITSET_WORD));

   const size_t size = (size_t)ctx->num_blocks * words * 2 * sizeof(BITSET_WORD);
   if (ctx->live_sets.size < size) {
      bi_scratch_give(ctx->scratch, ctx->live_sets);
      ctx->live_sets = bi_scratch_take(ctx->scratch, size);
   }

   BITSET_WORD *sets = ctx->live_sets.mem;
   bi_foreach_block(ctx, block) {
      /* live_in is written first thing below */
      block->ssa_live_in = sets;
      block->ssa_live_out = sets + words;
      sets += 2 * words;
      memset(block->ssa_live_out, 0, words * sizeof(BITSET_WORD));

      BITSET_SET(pending, block->index);
   }

   while (!__bitset_is_empty(pending, BITSET_WORDS(ctx->num_blocks))) {
      bi_foreach_block_rev(ctx, blk) {
         if (!BITSET_TEST(pending, blk->index))
            continue;

         BITSET_CLEAR(pending, blk->index);

         /* Update its liveness information */
         __bitset_copy(blk->ssa_live_in, blk->ssa_live_out, words);
         signed count = __bitset_count(blk->ssa_live_in, words);

         bi_foreach_instr_in_block_rev(blk, I) {
            /* Phi nodes are handled separately, so we skip them. As phi nodes are
             * at the beginning and we're iterating backwards, we stop as soon as
             * we hit a phi node.
             */
            if (I->op == BI_OPCODE_PHI)
               break;

            assert(count == __bitset_count(blk->ssa_live_in, words));
            blk->ssa_max_live = MAX2(count, blk->ssa_max_live);
            count += bi_liveness_ins_update_ssa(blk->ssa_live_in, I);
         }

         /* Propagate the live in of the successor (blk) to the live out of
          * predecessors.
          *
          * Phi nodes are logically on the control flow edge and act in parallel.
          * To handle when propagating, we kill writes from phis and make live the
          * corresponding sources.
          */
         bi_foreach_predecessor(blk, pred) {
            __bitset_copy(live, blk->ssa_live_in, words);

            /* Kill write */
            bi_foreach_phi_in_block(blk, I) {
               BITSET_CLEAR(live, I->dest[0].value);
            }

            /* Make live the corresponding source */
            bi_foreach_phi_in_block(blk, I) {
               bi_index operand = I->src[bi_predecessor_index(blk, *pred)];
               if (bi_is_ssa(operand)) {
                  BITSET_SET(live, operand.value);
                  I->src[bi_predecessor_index(blk, *pred)].kill_ssa = false;
               }
            }

            BITSET_WORD progress = 0;
            BITSET_WORD *restrict live_out = (*pred)->ssa_live_out;

            for (unsigned i = 0; i < words; ++i) {
               progress |= live[i] & ~live_out[i];
               live_out[i] |= live[i];
            }

            if (progress != 0)
               BITSET_SET(pending, (*pred)->index);
         }
      }
   }

   free(pending);
   free(live);
}

/* For when nobody asks for it any more */
void
bi_drop_liveness_ssa(bi_context *ctx)
{
   bi_scratch_give(ctx->scratch, ctx->live_sets);
   ctx->live_sets = (struct bi_scratch_block){0};

   bi_foreach_block(ctx, block)
      block->ssa_live_in = block->ssa_live_out = NULL;
}
