/*
 * Copyright (C) 2026 Mali G2 PanVK contributors
 * SPDX-License-Identifier: MIT
 */

#include "compiler.h"

static size_t
instr_size(const bi_instr *I)
{
   return sizeof(*I) + (I->nr_dests + I->nr_srcs) * sizeof(bi_index);
}

/* Destructor of a context that has memory from ctx->scratch */
void
bi_context_fini(void *data)
{
   bi_context *ctx = data;

   bi_pool_fini(&ctx->instrs);
   bi_scratch_give(ctx->scratch, ctx->live_sets);
   bi_scratch_give(ctx->scratch, ctx->copied);
   ctx->live_sets = ctx->copied = (struct bi_scratch_block){0};
}

/* A copy of a shader that has no registers yet, to allocate it in more than one way. It shares the
 * NIR with the original. Liveness and dominance are left out, the passes that need them compute them
 * first, and so is what only the translation from NIR uses. */
bi_context *
bi_clone_context(const bi_context *from)
{
   bi_context *ctx = ralloc(NULL, bi_context);
   bi_block **blocks = calloc(from->num_blocks, sizeof(*blocks));
   size_t size = from->num_blocks * sizeof(bi_block);

   bi_foreach_instr_global(from, I)
      size += instr_size(I);

   *ctx = *from;
   bi_pool_init(&ctx->instrs, ctx->scratch);
   ctx->live_sets = (struct bi_scratch_block){0};
   ctx->allocated_vec = NULL;
   ctx->indexed_nir_blocks = NULL;
   ctx->current_block = ctx->after_block = NULL;
   ctx->break_block = ctx->continue_block = NULL;
   ctx->reg_alignment = NULL;
   list_inithead(&ctx->blocks);

   ctx->copied = bi_scratch_take(ctx->scratch, size);
   ralloc_set_destructor(ctx, bi_context_fini);

   bi_block *next_block = ctx->copied.mem;
   uint8_t *next = (uint8_t *)(next_block + from->num_blocks);

   bi_foreach_block(from, old) {
      bi_block *block = next_block++;

      assert(old->index < from->num_blocks && !blocks[old->index]);
      assert(!old->scheduled);
      blocks[old->index] = block;

      *block = *old;
      list_inithead(&block->instructions);
      list_addtail(&block->link, &ctx->blocks);
      util_dynarray_init(&block->predecessors, ctx);

      block->ssa_live_in = block->ssa_live_out = NULL;
      block->imm_dom = NULL;
      block->num_dom_children = 0;
      block->dom_children = NULL;
   }

   bi_foreach_block(from, old) {
      bi_block *block = blocks[old->index];

      for (unsigned i = 0; i < ARRAY_SIZE(block->successors); ++i) {
         if (old->successors[i])
            block->successors[i] = blocks[old->successors[i]->index];
      }

      bi_foreach_predecessor(old, pred)
         util_dynarray_append(&block->predecessors, blocks[(*pred)->index]);

      bi_foreach_instr_in_block(old, I) {
         bi_instr *copy = (bi_instr *)next;
         next += instr_size(I);

         *copy = *I;
         copy->dest = (bi_index *)(&copy[1]);
         copy->src = copy->dest + I->nr_dests;
         memcpy(copy->dest, I->dest, I->nr_dests * sizeof(bi_index));
         memcpy(copy->src, I->src, I->nr_srcs * sizeof(bi_index));

         /* A phi has something else in its place */
         if (I->op != BI_OPCODE_PHI && I->branch_target)
            copy->branch_target = blocks[I->branch_target->index];

         list_addtail(&copy->link, &block->instructions);
      }
   }

   free(blocks);
   return ctx;
}
