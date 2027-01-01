/*
 * SPDX-License-Identifier: MIT
 */

#include "util/bitset.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"
#include "bi_builder.h"
#include "compiler.h"

/*
 * PAN_G2_SPILL bit 14: move spill stores towards their reloads.
 *
 * bi_spill_ssa() stores a value right after its definition, also for the threads that leave before
 * a reload. This runs between the spiller and bi_lower_spill(), where stack values are still in
 * SSA form. A store moves down the dominator tree, and splits where its readers are in blocks that
 * cannot reach each other, as long as
 *
 *    - no path stores the value more often than before: a new place is not in a loop the store was
 *      outside of, and no new place reaches another without passing the old one,
 *    - some path stores it less often,
 *    - the stored register is still live there, or can be kept without exceeding the register
 *      limit of the spiller. An immediate or a uniform is loaded again instead.
 *
 * Otherwise the store stays.
 */

struct use {
   bi_instr *I;
   unsigned src;
   bi_block *block; /* for a phi, the predecessor */
};

struct sink_ctx {
   bi_context *shader;
   void *mem;
   unsigned limit, nr_blocks, nr_ssa, words, nr_loops;
   uint32_t *sizes;
   bi_block **blocks;
   BITSET_WORD **loops;
   unsigned *pressure; /* highest in the block */
   unsigned *live_in;  /* count_live() of ssa_live_in, UINT_MAX where that has changed */
   unsigned *uses;     /* of each register value */
   bi_instr **defs;

   /* The store at hand */
   bi_block *from;
   bi_index reg;
   unsigned size;
   bool reload; /* its source is an immediate or uniform */
};

static unsigned
live_size(struct sink_ctx *c, bi_index idx)
{
   return bi_is_ssa(idx) && !idx.memory && idx.value < c->nr_ssa ? c->sizes[idx.value] : 0;
}

/* A register this pass added to load an immediate: one definition, one use right after it */
static bool
is_added(struct sink_ctx *c, bi_index idx)
{
   return bi_is_ssa(idx) && !idx.memory && idx.value >= c->nr_ssa;
}

static unsigned
count_live(struct sink_ctx *c, const BITSET_WORD *live, const BITSET_WORD *is_mem)
{
   unsigned n = 0, v;
   BITSET_FOREACH_SET(v, live, c->words * BITSET_WORDBITS) {
      if (!BITSET_TEST(is_mem, v))
         n += c->sizes[v];
   }
   return n;
}

/* Highest pressure of a block, or only from the last access of reg to the end. */
static unsigned
block_pressure(struct sink_ctx *c, bi_block *block, const BITSET_WORD *is_mem, bi_index reg)
{
   BITSET_WORD *live = ralloc_memdup(c->mem, block->ssa_live_out, c->words * sizeof(BITSET_WORD));
   unsigned now = count_live(c, live, is_mem), max = now;

   bi_foreach_instr_in_block_rev(block, I) {
      if (I->op == BI_OPCODE_PHI)
         break;

      unsigned dead = 0;
      bool stop = false;
      bi_foreach_ssa_dest(I, d) {
         const unsigned size = live_size(c, I->dest[d]);
         stop |= size && !bi_is_null(reg) && I->dest[d].value == reg.value;
         if (is_added(c, I->dest[d])) {
            now--;
            dead++;
         } else if (size) {
            if (BITSET_TEST(live, I->dest[d].value)) {
               BITSET_CLEAR(live, I->dest[d].value);
               now -= size;
            }
            dead += size;
         }
      }
      max = MAX2(max, now + dead);

      bi_foreach_ssa_src(I, s) {
         const unsigned size = live_size(c, I->src[s]);
         stop |= size && !bi_is_null(reg) && I->src[s].value == reg.value;
         if (size && !BITSET_TEST(live, I->src[s].value)) {
            BITSET_SET(live, I->src[s].value);
            now += size;
         } else if (is_added(c, I->src[s])) {
            now++;
         }
      }
      if (stop)
         break;
      max = MAX2(max, now);
   }

   ralloc_free(live);
   return max;
}

static unsigned
count_live_in(struct sink_ctx *c, bi_block *block, const BITSET_WORD *is_mem)
{
   if (c->live_in[block->index] == UINT_MAX)
      c->live_in[block->index] = count_live(c, block->ssa_live_in, is_mem);
   return c->live_in[block->index];
}

/* Is the register available at the start of the block? Collects the blocks whose live-out sets
 * grow in out and those whose live-in sets grow in in. */
static bool
can_extend(struct sink_ctx *c, bi_block *to, const BITSET_WORD *is_mem, BITSET_WORD *in,
           BITSET_WORD *out)
{
   const unsigned r = c->reg.value;

   if (c->reload)
      return count_live_in(c, to, is_mem) + c->size <= c->limit;
   if (BITSET_TEST(to->ssa_live_in, r))
      return true;
   if (count_live_in(c, to, is_mem) + c->size > c->limit)
      return false;

   bi_block **stack = ralloc_array(c->mem, bi_block *, c->nr_blocks + 1);
   BITSET_WORD *seen = BITSET_RZALLOC(c->mem, c->nr_blocks);
   unsigned n = 0;
   bool ok = true;

   stack[n++] = to;
   while (n && ok) {
      bi_block *b = stack[--n];
      bi_foreach_predecessor(b, p) {
         bi_block *pred = *p;
         if (BITSET_TEST(pred->ssa_live_out, r) || BITSET_TEST(seen, pred->index))
            continue;

         BITSET_SET(seen, pred->index);
         BITSET_SET(out, pred->index);

         if (pred == c->from || BITSET_TEST(pred->ssa_live_in, r)) {
            ok &= block_pressure(c, pred, is_mem, c->reg) + c->size <= c->limit;
         } else {
            ok &= c->pressure[pred->index] + c->size <= c->limit;
            BITSET_SET(in, pred->index);
            stack[n++] = pred;
         }
      }
   }

   ralloc_free(stack);
   ralloc_free(seen);
   return ok;
}

/* Is there a path from one block to another, or to an exit if to is NULL, or back to the store,
 * that avoids the given blocks and does not pass the store? */
static bool
reaches(struct sink_ctx *c, bi_block *start, bi_block *to, const BITSET_WORD *avoid)
{
   bi_block **stack = ralloc_array(c->mem, bi_block *, c->nr_blocks + 1);
   BITSET_WORD *seen = BITSET_RZALLOC(c->mem, c->nr_blocks);
   unsigned n = 0;
   bool found = false;

   stack[n++] = start;
   while (n && !found) {
      bi_block *b = stack[--n];
      if (!to && !b->successors[0])
         found = true;
      bi_foreach_successor(b, s) {
         if (s == to || (!to && s == c->from)) {
            found = true;
            break;
         }
         if (s == c->from || BITSET_TEST(seen, s->index) || (avoid && BITSET_TEST(avoid, s->index)))
            continue;
         BITSET_SET(seen, s->index);
         stack[n++] = s;
      }
   }

   ralloc_free(stack);
   ralloc_free(seen);
   return found;
}

static bool
same_loops(struct sink_ctx *c, bi_block *to)
{
   for (unsigned l = 0; l < c->nr_loops; ++l) {
      if (BITSET_TEST(c->loops[l], to->index) && !BITSET_TEST(c->loops[l], c->from->index))
         return false;
   }
   return true;
}

/* Find the lowest legal places for the uses, all dominated by block. */
static bool
place(struct sink_ctx *c, bi_block *block, const struct use *uses, unsigned n,
      const BITSET_WORD *is_mem, struct util_dynarray *out)
{
   const unsigned first = util_dynarray_num_elements(out, bi_block *);
   bool here = false;

   for (unsigned i = 0; i < n; ++i)
      here |= uses[i].block == block;

   if (!here) {
      struct use *part = ralloc_array(c->mem, struct use, n);
      bool ok = true;

      for (unsigned i = 0; i < block->num_dom_children && ok; ++i) {
         bi_block *child = block->dom_children[i];
         unsigned m = 0;
         for (unsigned u = 0; u < n; ++u) {
            if (bi_block_dominates(child, uses[u].block))
               part[m++] = uses[u];
         }
         if (m)
            ok = place(c, child, part, m, is_mem, out);
      }

      const unsigned end = util_dynarray_num_elements(out, bi_block *);
      for (unsigned i = first; i < end && ok; ++i) {
         for (unsigned j = first; j < end && ok; ++j) {
            ok = i == j || !reaches(c, *util_dynarray_element(out, bi_block *, i),
                                    *util_dynarray_element(out, bi_block *, j), NULL);
         }
      }
      ralloc_free(part);
      if (ok)
         return true;
      out->size = first * sizeof(bi_block *);
   }

   if (block == c->from || !same_loops(c, block))
      return false;

   BITSET_WORD *in = BITSET_RZALLOC(c->mem, c->nr_blocks);
   BITSET_WORD *ext = BITSET_RZALLOC(c->mem, c->nr_blocks);
   const bool ok = can_extend(c, block, is_mem, in, ext);
   if (ok)
      util_dynarray_append(out, block);
   ralloc_free(in);
   ralloc_free(ext);
   return ok;
}

static bi_cursor
after_phis(bi_block *block)
{
   bi_foreach_instr_in_block(block, I) {
      if (I->op != BI_OPCODE_PHI)
         return bi_before_instr(I);
   }
   return bi_after_block(block);
}

unsigned
bi_sink_spills(bi_context *ctx, unsigned limit)
{
   void *mem = ralloc_context(NULL);
   struct sink_ctx c = {.shader = ctx, .mem = mem, .limit = limit, .nr_blocks = ctx->num_blocks,
                        .nr_ssa = ctx->ssa_alloc};
   const unsigned nr_ssa = ctx->ssa_alloc;
   unsigned stores = 0, moved = 0, added = 0, unread = 0, local = 0;

   bi_compute_liveness_ssa(ctx);
   bi_calc_dominance(ctx);

   c.words = BITSET_WORDS(nr_ssa);
   c.sizes = rzalloc_array(mem, uint32_t, nr_ssa);
   bi_record_sizes(ctx, c.sizes);
   c.pressure = rzalloc_array(mem, unsigned, ctx->num_blocks);
   c.live_in = ralloc_array(mem, unsigned, ctx->num_blocks);
   memset(c.live_in, 0xff, ctx->num_blocks * sizeof(unsigned));
   c.uses = rzalloc_array(mem, unsigned, nr_ssa);
   c.defs = rzalloc_array(mem, bi_instr *, nr_ssa);

   BITSET_WORD *is_mem = BITSET_RZALLOC(mem, nr_ssa);
   struct util_dynarray *mem_uses = rzalloc_array(mem, struct util_dynarray, nr_ssa);
   for (unsigned v = 0; v < nr_ssa; ++v)
      mem_uses[v] = UTIL_DYNARRAY_INIT;

   c.loops = rzalloc_array(mem, BITSET_WORD *, ctx->num_blocks);
   struct util_dynarray work = UTIL_DYNARRAY_INIT, places = UTIL_DYNARRAY_INIT;

   bi_foreach_block(ctx, block) {
      if (block->loop_header) {
         c.loops[c.nr_loops] = BITSET_RZALLOC(mem, ctx->num_blocks);
         bi_find_loop_blocks(ctx, block, c.loops[c.nr_loops++]);
      }

      bi_foreach_instr_in_block(block, I) {
         bi_foreach_ssa_dest(I, d) {
            c.defs[I->dest[d].value] = I;
            if (I->dest[d].memory)
               BITSET_SET(is_mem, I->dest[d].value);
         }
         bi_foreach_ssa_src(I, s) {
            if (!I->src[s].memory) {
               c.uses[I->src[s].value]++;
               continue;
            }
            struct use u = {I, s, block};
            if (I->op == BI_OPCODE_PHI)
               u.block = *util_dynarray_element(&block->predecessors, bi_block *, s);
            util_dynarray_append(&mem_uses[I->src[s].value], u);
         }
         if (I->op == BI_OPCODE_MEMMOV && I->dest[0].memory) {
            struct use u = {I, 0, block};
            util_dynarray_append(&work, u);
         }
      }
   }

   bi_foreach_block(ctx, block)
      c.pressure[block->index] = block_pressure(&c, block, is_mem, bi_null());

   util_dynarray_foreach(&work, struct use, w) {
      bi_instr *I = w->I;
      const bi_index slot = I->dest[0];
      struct util_dynarray *u = &mem_uses[slot.value];
      const unsigned n = util_dynarray_num_elements(u, struct use);
      const struct use *uses = util_dynarray_begin(u);

      stores++;
      if (I->src[0].type != BI_INDEX_NORMAL || I->src[0].memory)
         continue;

      if (!n) {
         c.uses[I->src[0].value]--;
         bi_remove_instruction(I);
         unread++;
         continue;
      }

      c.from = w->block;
      c.reg = I->src[0];
      c.size = c.sizes[c.reg.value];

      bi_instr *def = c.defs[c.reg.value];
      c.reload = def && c.size == 1 &&
                 (def->op == BI_OPCODE_MOV_I32 || def->op == BI_OPCODE_IADD_IMM_I32) &&
                 (def->src[0].type == BI_INDEX_CONSTANT || def->src[0].type == BI_INDEX_FAU);

      bool here = false;
      for (unsigned i = 0; i < n; ++i)
         here |= uses[i].block == c.from;
      if (here) {
         local++;
         continue;
      }

      util_dynarray_clear(&places);
      if (!place(&c, c.from, uses, n, is_mem, &places))
         continue;

      BITSET_WORD *at = BITSET_RZALLOC(mem, ctx->num_blocks);
      util_dynarray_foreach(&places, bi_block *, b)
         BITSET_SET(at, (*b)->index);
      const bool gain = reaches(&c, c.from, NULL, at);
      ralloc_free(at);
      if (!gain)
         continue;

      /* Live ranges first, while the store still marks where the register was last read */
      BITSET_WORD *in = BITSET_RZALLOC(mem, ctx->num_blocks);
      BITSET_WORD *ext = BITSET_RZALLOC(mem, ctx->num_blocks);
      if (!c.reload) {
         util_dynarray_foreach(&places, bi_block *, b) {
            ASSERTED const bool ok = can_extend(&c, *b, is_mem, in, ext);
            assert(ok);
            BITSET_SET(in, (*b)->index);
         }
      }

      bool reused = false;
      util_dynarray_foreach(&places, bi_block *, b) {
         bi_builder b_ = bi_init_builder(ctx, after_phis(*b));
         bi_index to = slot, from = c.reg;

         if (reused) {
            to = bi_temp(ctx);
            to.memory = true;
            added++;
         }
         reused = true;

         if (c.reload) {
            from = bi_temp(ctx);
            bi_instr *copy = def->op == BI_OPCODE_MOV_I32
                                ? bi_mov_i32_to(&b_, from, def->src[0])
                                : bi_iadd_imm_i32_to(&b_, from, def->src[0], def->index);
            copy->patch_imm_const_offset = def->patch_imm_const_offset;
         }
         bi_memmov_to(&b_, to, from);

         for (unsigned i = 0; i < n; ++i) {
            if (bi_block_dominates(*b, uses[i].block))
               uses[i].I->src[uses[i].src].value = to.value;
         }
      }
      bi_remove_instruction(I);
      moved++;

      if (c.reload) {
         if (!--c.uses[c.reg.value])
            bi_remove_instruction(def);
      } else {
         bi_foreach_block(ctx, block) {
            if (BITSET_TEST(in, block->index)) {
               BITSET_SET(block->ssa_live_in, c.reg.value);
               c.live_in[block->index] = UINT_MAX;
            }
            if (BITSET_TEST(ext, block->index))
               BITSET_SET(block->ssa_live_out, c.reg.value);
         }
         bi_foreach_block(ctx, block) {
            if (BITSET_TEST(in, block->index) || BITSET_TEST(ext, block->index))
               c.pressure[block->index] = block_pressure(&c, block, is_mem, bi_null());
         }
      }
      ralloc_free(in);
      ralloc_free(ext);
   }

   if (getenv("PAN_G2_RA_STATS"))
      fprintf(stderr, "SINK stores=%u moved=%u added=%u unread=%u local=%u\n", stores, moved, added,
              unread, local);

   for (unsigned v = 0; v < nr_ssa; ++v)
      util_dynarray_fini(&mem_uses[v]);
   util_dynarray_fini(&work);
   util_dynarray_fini(&places);
   ralloc_free(mem);
   return moved;
}
