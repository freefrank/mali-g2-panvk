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

/* The nodes live at one point of the program: a mask of 32-bit words for each
 * node, and a list of the nodes where the mask is not zero. */
struct bi_live_set {
   uint8_t *mask;
   unsigned *nodes, *position;
   unsigned count;
};

/* The nodes live at the start of each block, and which of their words. Of the thousands a big shader
 * has only as many are live at once as there are registers. */
struct bi_ra_liveness {
   struct bi_ra_live {
      unsigned node;
      uint8_t mask;
   } *live;

   /* Where the nodes of a block are in there */
   unsigned *first, *count;

   struct bi_scratch *scratch;
   struct bi_scratch_block mem;
};

/* What register allocation needs to know that does not depend on the register
 * limit, so that a failed attempt does not have to work it out again. */
struct lcra_graph {
   /* The arrays have room for `capacity` nodes, as spilling adds some */
   unsigned node_count, capacity;

   struct bi_ra_liveness liveness;

   /* Empty between passes */
   struct bi_live_set live;

   /* While the graph is brought up to date after a spill, only the rows of the
    * nodes that changed get new constraints. */
   bool updating;
   bool *changed;

   /* Nodes that are live across a BLEND */
   bool *live_at_blend;

   /* Number of constraints on each node, -1 where nobody asked yet */
   int *constraint_count;

   /* All zeroes between passes */
   nodearray_value *scratch;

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
   struct bi_pool pool;
};

struct lcra_state {
   unsigned node_count;
   bi_regmask *affinity;
   struct lcra_graph *graph;

   /* The nodes with a solution are the ones below `solved` and these */
   unsigned solved;
   unsigned *fixed;
   unsigned fixed_count;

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
   /* For tests (PAN_G2_MAX_REGS bit 0): r64 and up first */
   bool high_first;
   bool hint_room;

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
lcra_alloc_equations(struct lcra_graph *graph)
{
   struct lcra_state *l = calloc(1, sizeof(*l));
   const unsigned node_count = graph->node_count;

   l->node_count = node_count;
   l->graph = graph;

   l->solutions = calloc(sizeof(l->solutions[0]), node_count);
   l->affinity = calloc(sizeof(l->affinity[0]), node_count);
   l->fixed = calloc(sizeof(l->fixed[0]), node_count);

   memset(l->solutions, ~0, sizeof(l->solutions[0]) * node_count);

   return l;
}

static void
lcra_free(struct lcra_state *l)
{
   free(l->affinity);
   free(l->solutions);
   free(l->fixed);
   free(l->hint_start);
   free(l->hints);
   free(l->pref);
   free(l);
}

/* The constraint on a node with the words cmask_j from one with the words
 * cmask_i. The bits are reversed from lcra.c so that register allocation can
 * be done in parallel for every possible solution, with lower-order bits
 * representing smaller registers. */
static inline nodearray_value
lcra_constraint(unsigned cmask_i, unsigned cmask_j)
{
   unsigned constraint = 0;

   /* By far the most common */
   if (cmask_i == 1 && cmask_j == 1)
      return BITFIELD_BIT(7);

   u_foreach_bit(c, cmask_j)
      constraint |= (cmask_i << 7) >> c;

   return constraint & BITFIELD_MASK(15);
}

static inline void
lcra_add_constraint(struct lcra_graph *g, unsigned node, unsigned from,
                    nodearray_value constraint)
{
   /* Use dense arrays after adding 256 elements */
   nodearray_orr(&g->pool, &g->linear[node], from, constraint, 256, g->capacity);
}

static void
lcra_add_node_interference(struct lcra_graph *g, unsigned i, unsigned cmask_i,
                           unsigned j, unsigned cmask_j)
{
   if (i == j)
      return;

   if (!g->updating || g->changed[j])
      lcra_add_constraint(g, j, i, lcra_constraint(cmask_i, cmask_j));
   if (!g->updating || g->changed[i])
      lcra_add_constraint(g, i, j, lcra_constraint(cmask_j, cmask_i));
}

/* The registers a node cannot have because of one in `reg`, 7 bits up. ~0, a node without a
 * register, blocks nothing; whether it has one is a coin toss, so no branch. */
static inline bi_regmask
lcra_blocked(nodearray_value constraint, unsigned reg)
{
   static_assert(BI_NUM_REGS + 15 <= 128, "fits");
   return (bi_regmask)(constraint * (unsigned)(reg != ~0u)) << (reg & 127);
}

static void
lcra_fix(struct lcra_state *l, unsigned node, unsigned reg)
{
   if (l->solutions[node] == ~0)
      l->fixed[l->fixed_count++] = node;

   l->solutions[node] = reg;
}

static bi_regmask
lcra_noninterfering(const struct lcra_state *l, unsigned node)
{
   const nodearray *row = &l->graph->linear[node];
   const unsigned *solutions = l->solutions;
   bi_regmask blocked = 0;

   if (nodearray_is_sparse(row)) {
      nodearray_sparse_foreach(row, elem) {
         unsigned j = nodearray_sparse_key(elem);
         blocked |= lcra_blocked(nodearray_sparse_value(elem), solutions[j]);
      }
   } else {
      for (unsigned first = 0; first < l->solved; first += NODEARRAY_PAGE) {
         const nodearray_value *page = row->pages[first / NODEARRAY_PAGE];
         const unsigned count = MIN2(l->solved - first, NODEARRAY_PAGE);

         for (unsigned e = 0; page && e < count; ++e) {
            /* Many are zero */
            if (e % 4 == 0) {
               uint64_t next;
               memcpy(&next, &page[e], sizeof(next));
               if (!next) {
                  e += 3;
                  continue;
               }
            }

            blocked |= lcra_blocked(page[e], solutions[first + e]);
         }
      }

      for (unsigned f = 0; f < l->fixed_count; ++f) {
         unsigned j = l->fixed[f];
         blocked |= lcra_blocked(nodearray_dense_get(row, j), solutions[j]);
      }
   }

   return ~(blocked >> 7);
}

/* Would node i in the register delta after node j's overlap it? */
static bool
lcra_interferes_at(const struct lcra_state *l, unsigned i, unsigned j, signed delta)
{
   const nodearray *row = &l->graph->linear[i];
   nodearray_value constraint = 0;

   if (nodearray_is_sparse(row)) {
      nodearray_sparse_foreach(row, elem) {
         if (nodearray_sparse_key(elem) == j)
            constraint |= nodearray_sparse_value(elem);
      }
   } else {
      constraint = nodearray_dense_get(row, j);
   }

   return delta >= -7 && delta <= 7 && (constraint & BITFIELD_BIT(7 + delta));
}

static bool
lcra_try_hint(struct lcra_state *l, unsigned node, bi_regmask available, signed reg)
{
   if (reg < 0 || reg >= BI_NUM_REGS || !(available & BI_REG_BIT(reg)))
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
lcra_solve_hinted(struct lcra_state *l, unsigned node, bi_regmask available)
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

   /* PAN_G2_ISEL2 bit 15: nothing around this node has a register yet. Take the first one
    * where its partner, as things stand, has room as well. A node that is the first element of
    * a vector and only looks for a free register of its own often gets one whose neighbours are
    * taken, and then every element of the vector is moved. */
   if (l->hint_room) {
      for (unsigned h = l->hint_start[node]; h < l->hint_start[node + 1]; ++h) {
         unsigned p = l->hints[h].partner;
         const signed delta = l->hints[h].delta;
         /* A partner that is written elsewhere too, a phi for instance, while this node is still
          * live can never be in the same place */
         if (l->solutions[p] != ~0 || !l->affinity[p] || lcra_interferes_at(l, node, p, delta))
            continue;

         const bi_regmask room = l->affinity[p] & lcra_noninterfering(l, p);
         const bi_regmask regs =
            available & (delta >= 0 ? room << delta : room >> -delta);

         if (regs) {
            l->solutions[node] = bi_regs_ffs(regs) - 1;
            return true;
         }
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

         bi_foreach_reg(r, available) {
            signed preg = (signed)r - l->hints[h].delta;
            if (preg < 0 || preg >= BI_NUM_REGS ||
                !(l->affinity[p] & BI_REG_BIT(preg)))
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
   /* Pairs and vectors while there is room for them, a different place each */
   for (unsigned node = 0, n = 0; l->high_first && node < l->node_count; ++node) {
      if (l->solutions[node] != ~0 || (l->affinity[node] & ~BI_REGS_EVEN))
         continue;

      const bi_regmask high =
         l->affinity[node] & lcra_noninterfering(l, node) & ~bi_reg_mask(64);
      const bi_regmask later = high & ~bi_reg_mask(64 + n * 4 % 32);
      if (high) {
         lcra_fix(l, node, bi_regs_ffs(later ? later : high) - 1);
         n++;
      }
   }

   for (unsigned step = 0; step < l->node_count; ++step) {
      l->solved = step;

      if (l->solutions[step] != ~0)
         continue;
      if (l->affinity[step] == 0)
         continue;

      bi_regmask available = l->affinity[step] & lcra_noninterfering(l, step);
      if (!available) {
         l->spill_node = step;
         return false;
      }

      if (l->high_first && available >> 64)
         available &= ~bi_reg_mask(64);

      if (hinted && l->pref && l->pref[step] >= 0 &&
          lcra_try_hint(l, step, available, l->pref[step]))
         continue;

      if (hinted && l->hint_start && lcra_solve_hinted(l, step, available))
         continue;

      l->solutions[step] = bi_regs_ffs(available) - 1;
   }

   return true;
}

/* Register spilling is implemented with a cost-benefit system. Costs are set
 * by the user. Benefits are calculated from the constraints. */

static unsigned
lcra_count_constraints(struct lcra_graph *g, unsigned i)
{
   if (g->constraint_count[i] >= 0)
      return g->constraint_count[i];

   unsigned count = 0;
   nodearray *constraints = &g->linear[i];

   if (nodearray_is_sparse(constraints)) {
      /* A node can be there more than once */
      nodearray_sparse_foreach(constraints, elem) {
         nodearray_value *seen = &g->scratch[nodearray_sparse_key(elem)];
         count += util_bitcount(nodearray_sparse_value(elem) & ~*seen);
         *seen |= nodearray_sparse_value(elem);
      }

      nodearray_sparse_foreach(constraints, elem)
         g->scratch[nodearray_sparse_key(elem)] = 0;
   } else {
      nodearray_dense_foreach_page(constraints, p, page) {
         for (unsigned e = 0; e < NODEARRAY_PAGE; e += 4) {
            uint64_t next;
            memcpy(&next, &page[e], sizeof(next));
            count += util_bitcount64(next);
         }
      }
   }

   g->constraint_count[i] = count;
   return count;
}

static void
bi_live_set_init(struct bi_live_set *live, unsigned node_count)
{
   live->mask = calloc(node_count, sizeof(live->mask[0]));
   live->nodes = malloc(node_count * sizeof(live->nodes[0]));
   live->position = malloc(node_count * sizeof(live->position[0]));
   live->count = 0;
}

static void
bi_live_set_fini(struct bi_live_set *live)
{
   free(live->mask);
   free(live->nodes);
   free(live->position);
}

static inline void
bi_live_set_write(struct bi_live_set *live, unsigned node, uint8_t mask)
{
   const uint8_t old = live->mask[node];

   if (!old && mask) {
      live->position[node] = live->count;
      live->nodes[live->count++] = node;
   } else if (old && !mask) {
      const unsigned last = live->nodes[--live->count];
      live->nodes[live->position[node]] = last;
      live->position[last] = live->position[node];
   }

   live->mask[node] = mask;
}

static void
bi_live_set_clear(struct bi_live_set *live)
{
   for (unsigned i = 0; i < live->count; ++i)
      live->mask[live->nodes[i]] = 0;

   live->count = 0;
}

static void
bi_live_set_add(struct bi_live_set *live, const struct bi_ra_liveness *liveness,
                const bi_block *block)
{
   const struct bi_ra_live *in = &liveness->live[liveness->first[block->index]];

   for (unsigned i = 0; i < liveness->count[block->index]; ++i)
      bi_live_set_write(live, in[i].node, live->mask[in[i].node] | in[i].mask);
}

static void
bi_liveness_ins_update_ra(struct bi_live_set *live, bi_instr *ins)
{
   /* live_in[s] = GEN[s] + (live_out[s] - KILL[s]) */

   bi_foreach_dest(ins, d) {
      const unsigned node = ins->dest[d].value;
      bi_live_set_write(live, node, live->mask[node] & ~bi_writemask(ins, d));
   }

   bi_foreach_ssa_src(ins, src) {
      const unsigned node = ins->src[src].value;
      unsigned count = bi_count_read_registers(ins, src);
      unsigned rmask = BITFIELD_MASK(count);

      bi_live_set_write(live, node,
                        live->mask[node] | (rmask << ins->src[src].offset));
   }
}

static void
bi_ra_liveness_fini(struct bi_ra_liveness *liveness)
{
   bi_scratch_give(liveness->scratch, liveness->mem);
   free(liveness->first);
   free(liveness->count);
   memset(liveness, 0, sizeof(*liveness));
}

/* What a block does to a node: live_in = gen | (live_out & ~kill). `next` is the place + 1 of what
 * another block does to it, 0 for none. */
struct bi_ra_transfer {
   bi_block *block;
   unsigned next;
   uint8_t gen, kill;
};

/* `last` has the place of the latest one of each node among the transfers + 1, 0 for none */
static struct bi_ra_transfer *
bi_ra_get_transfer(struct bi_scratch *scratch, struct bi_scratch_block *transfers,
                   unsigned *count, unsigned *last, bi_block *block, unsigned node)
{
   struct bi_ra_transfer *t = transfers->mem;

   if (!last[node] || t[last[node] - 1].block != block) {
      if ((*count + 1) * sizeof(*t) > transfers->size) {
         bi_scratch_grow(scratch, transfers);
         t = transfers->mem;
      }

      t[*count] = (struct bi_ra_transfer){.block = block, .next = last[node]};
      last[node] = ++*count;
   }

   return &t[last[node] - 1];
}

/* For one node: the words found to be live at the start of each block, those of them the
 * predecessors do not know of yet, and the blocks that have any */
struct bi_ra_walk {
   uint8_t *live, *todo;
   bi_block **blocks, **stack;
   unsigned nr_blocks, nr_stack;
};

static void
bi_ra_walk_add(struct bi_ra_walk *w, bi_block *block, uint8_t mask)
{
   const unsigned b = block->index;

   mask &= ~w->live[b];
   if (!mask)
      return;
   if (!w->live[b])
      w->blocks[w->nr_blocks++] = block;
   if (!w->todo[b])
      w->stack[w->nr_stack++] = block;

   w->live[b] |= mask;
   w->todo[b] |= mask;
}

/* Liveness analysis. The instructions are read once, for the effect of each block. From each block
 * that reads a node before it writes it, the node is then live in every block on the way back to
 * where it is written. That touches just the blocks where it is live, while sets of all nodes for
 * every block are nearly empty.
 */
static void
bi_compute_liveness_ra(bi_context *ctx, struct bi_ra_liveness *liveness)
{
   /* Mostly there is one block for a node */
   struct bi_scratch_block transfers = bi_scratch_take(
      ctx->scratch, ctx->ssa_alloc * 5 / 4 * sizeof(struct bi_ra_transfer));
   unsigned nr_transfers = 0;
   unsigned *last = calloc(ctx->ssa_alloc, sizeof(*last));

   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block_rev(block, ins) {
         bi_foreach_dest(ins, d) {
            struct bi_ra_transfer *t =
               bi_ra_get_transfer(ctx->scratch, &transfers, &nr_transfers, last, block,
                                  ins->dest[d].value);
            const uint8_t mask = bi_writemask(ins, d);

            t->gen &= ~mask;
            t->kill |= mask;
         }

         bi_foreach_ssa_src(ins, s) {
            struct bi_ra_transfer *t =
               bi_ra_get_transfer(ctx->scratch, &transfers, &nr_transfers, last, block,
                                  ins->src[s].value);
            const unsigned count = bi_count_read_registers(ins, s);

            t->gen |= BITFIELD_MASK(count) << ins->src[s].offset;
         }
      }
   }

   struct found {
      unsigned block;
      struct bi_ra_live live;
   };
   struct bi_scratch_block all = {0};
   unsigned nr_all = 0;
   struct bi_ra_walk w = {
      .live = calloc(ctx->num_blocks, 1),
      .todo = calloc(ctx->num_blocks, 1),
      .blocks = malloc(ctx->num_blocks * sizeof(bi_block *)),
      .stack = malloc(ctx->num_blocks * sizeof(bi_block *)),
   };
   uint8_t *kill = calloc(ctx->num_blocks, 1);

   liveness->first = calloc(ctx->num_blocks, sizeof(unsigned));
   liveness->count = calloc(ctx->num_blocks, sizeof(unsigned));

   for (unsigned node = 0; node < ctx->ssa_alloc; ++node) {
      const struct bi_ra_transfer *t;

      for (unsigned i = last[node]; i; i = t->next) {
         t = (const struct bi_ra_transfer *)transfers.mem + i - 1;
         kill[t->block->index] = t->kill;
         bi_ra_walk_add(&w, t->block, t->gen);
      }

      while (w.nr_stack) {
         bi_block *block = w.stack[--w.nr_stack];
         const uint8_t mask = w.todo[block->index];

         w.todo[block->index] = 0;
         bi_foreach_predecessor(block, pred)
            bi_ra_walk_add(&w, *pred, mask & ~kill[(*pred)->index]);
      }

      for (unsigned i = last[node]; i; i = t->next) {
         t = (const struct bi_ra_transfer *)transfers.mem + i - 1;
         kill[t->block->index] = 0;
      }

      for (unsigned i = 0; i < w.nr_blocks; ++i) {
         const unsigned b = w.blocks[i]->index;

         if ((nr_all + 1) * sizeof(struct found) > all.size)
            bi_scratch_grow(ctx->scratch, &all);
         ((struct found *)all.mem)[nr_all++] = (struct found){b, {node, w.live[b]}};
         liveness->count[b]++;
         w.live[b] = 0;
      }
      w.nr_blocks = 0;
   }

   /* By block */
   unsigned total = 0;
   for (unsigned b = 0; b < ctx->num_blocks; ++b) {
      liveness->first[b] = total;
      total += liveness->count[b];
      liveness->count[b] = 0;
   }

   liveness->scratch = ctx->scratch;
   liveness->mem = bi_scratch_take(ctx->scratch, total * sizeof(liveness->live[0]));
   liveness->live = liveness->mem.mem;
   for (unsigned i = 0; i < nr_all; ++i) {
      const struct found *f = (const struct found *)all.mem + i;
      liveness->live[liveness->first[f->block] + liveness->count[f->block]++] = f->live;
   }

   bi_scratch_give(ctx->scratch, all);
   bi_scratch_give(ctx->scratch, transfers);
   free(last);
   free(kill);
   free(w.live);
   free(w.todo);
   free(w.blocks);
   free(w.stack);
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
 * BI_REGS_EVEN is an affinity mask for aligned register pairs. Interpreted
 * as a bit set, it is { x : x is even }
 */

static bi_regmask
bi_make_affinity(bi_regmask clobber, unsigned count, bool split_file, unsigned arch,
                 unsigned reg_end)
{
   bi_regmask clobbered = 0;

   for (unsigned i = 0; i < count; ++i)
      clobbered |= (clobber >> i);

   if (split_file && arch >= 15) {
      if (count > 1)
         clobbered |= bi_reg_mask(count - 1) << (32 - (count - 1));
      return ~clobbered & bi_reg_mask(32);
   }

   /* A vector built one word at a time comes with count 1 and its offset shifted in by the
    * caller: the registers past a smaller limit have to be taken, or it hangs over the end. */
   clobbered |= ~bi_reg_mask(reg_end);

   /* Don't allocate past the end of the register file */
   if (count > 1) {
      unsigned excess = count - 1;
      bi_regmask mask = BITFIELD_MASK(excess);
      clobbered |= mask << (reg_end - excess);

      if (split_file)
         clobbered |= mask << (16 - excess);
   }

   /* Don't allocate the middle if we split out the middle */
   if (split_file)
      clobbered |= bi_reg_mask(32) << 16;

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

/* Mark all nodes live after the instruction as interfering with what it
 * writes, and a few more the encoding asks for. */
static void
bi_mark_interference(struct lcra_graph *g, const struct bi_live_set *live,
                     bi_instr *ins)
{
   bi_foreach_dest(ins, d) {
      const unsigned node = ins->dest[d].value;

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

      for (unsigned n = 0; n < live->count; ++n) {
         const unsigned i = live->nodes[n];
         uint8_t r = live->mask[i];

         if (i == mov_src)
            r &= ~BITFIELD_BIT(ins->src[0].offset);

         if (r)
            lcra_add_node_interference(g, node, wmask, i, r);
      }

      if (d == 1)
         lcra_add_node_interference(g, node, wmask, ins->dest[0].value,
                                    bi_writemask(ins, 0));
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
            lcra_add_node_interference(g, dnode, dmask, ins->src[s].value, dmask);
      }
   }
}

static void
lcra_graph_add_block(struct lcra_graph *g, bi_block *block)
{
   bi_foreach_successor(block, succ)
      bi_live_set_add(&g->live, &g->liveness, succ);

   bi_foreach_instr_in_block_rev(block, ins) {
      bi_mark_interference(g, &g->live, ins);

      if (ins->op == BI_OPCODE_BLEND) {
         for (unsigned n = 0; n < g->live.count; ++n)
            g->live_at_blend[g->live.nodes[n]] = true;
      }

      bi_liveness_ins_update_ra(&g->live, ins);
   }

   bi_live_set_clear(&g->live);
}

static void
lcra_graph_fini(struct lcra_graph *g)
{
   bi_pool_fini(&g->pool);
   bi_ra_liveness_fini(&g->liveness);
   bi_live_set_fini(&g->live);
   free(g->linear);
   free(g->changed);
   free(g->live_at_blend);
   free(g->constraint_count);
   free(g->scratch);
   memset(g, 0, sizeof(*g));
}

/* The interference graph, from scratch */
static void
lcra_graph_init(bi_context *ctx, struct lcra_graph *g)
{
   g->node_count = ctx->ssa_alloc;
   g->capacity = ALIGN_POT(ctx->ssa_alloc + ctx->ssa_alloc / 8 + 64, 16);
   bi_pool_init(&g->pool, ctx->scratch);
   g->linear = calloc(g->capacity, sizeof(g->linear[0]));
   g->changed = calloc(g->capacity, sizeof(g->changed[0]));
   g->live_at_blend = calloc(g->capacity, sizeof(g->live_at_blend[0]));
   g->constraint_count = malloc(g->capacity * sizeof(g->constraint_count[0]));
   memset(g->constraint_count, ~0, g->capacity * sizeof(g->constraint_count[0]));
   g->scratch = calloc(g->capacity, sizeof(g->scratch[0]));
   bi_live_set_init(&g->live, g->capacity);

   bi_compute_liveness_ra(ctx, &g->liveness);
   bi_postra_liveness(ctx);

   bi_foreach_block_rev(ctx, block)
      lcra_graph_add_block(g, block);
}

/* The affinity is the intersection of what each instruction that writes or
 * reads the node allows. */
static void
bi_compute_affinity(bi_context *ctx, struct lcra_state *l, unsigned reg_limit)
{
   const bool aligned_sr = ctx->arch >= 9;
   const bool split_file = reg_limit == 32;
   const unsigned reg_end = split_file ? 64 : reg_limit;

   /* The default affinity keeps nodes from starting at r1. A vector that starts at r0, or a
    * word written at an offset, has to stay off it too. */
   const bi_regmask reserved = g2_keeps_sample_id(ctx) ? BI_REG_BIT(1) : 0;

   bi_foreach_block_rev(ctx, block) {
      bi_regmask preload_live = block->reg_live_out;

      bi_foreach_instr_in_block_rev(block, ins) {
         bi_foreach_dest(ins, d) {
            /* Don't allocate to anything that's read later as a
             * preloaded register. The affinity is the intersection
             * of affinity masks for each write. Since writes have
             * offsets, but the affinity is for the whole node, we
             * need to offset the affinity opposite the write
             * offset, so we shift right. */
            unsigned count = bi_count_write_registers(ins, d);
            unsigned offset = ins->dest[d].offset;
            bi_regmask affinity =
               bi_make_affinity(preload_live | reserved, count, split_file, ctx->arch,
                                reg_end) >> offset;
            /* Valhall needs >= 64-bit staging writes to be pair-aligned */
            if (aligned_sr && (count >= 2 || offset))
               affinity &= BI_REGS_EVEN;

            l->affinity[ins->dest[d].value] &= affinity;
         }

         /* Valhall needs >= 64-bit reads to be pair-aligned */
         if (aligned_sr) {
            bi_foreach_ssa_src(ins, s) {
               if (bi_count_read_registers(ins, s) >= 2)
                  l->affinity[ins->src[s].value] &= BI_REGS_EVEN;
               else if (s < valhall_opcodes[ins->op].nr_srcs &&
                        va_src_info(ins->op, s).size > VA_SIZE_32)
                  l->affinity[ins->src[s].value] &= BI_REGS_EVEN;
            }
         }

         /* No shader of the vendor's was seen with these reading a register past r63 */
         if (reg_limit > 64 && (ins->op == BI_OPCODE_ATEST || ins->op == BI_OPCODE_BLEND ||
                                ins->op == BI_OPCODE_ZS_EMIT)) {
            bi_foreach_ssa_src(ins, s)
               l->affinity[ins->src[s].value] &= bi_reg_mask(60);
         }

         preload_live = bi_postra_liveness_ins(preload_live, ins);
      }
   }

   if (!ctx->inputs->is_blend) {
      /* Blend shaders might clobber r0-r15, blend link reg. */
      bi_regmask clobber =
         bi_reg_mask(16) |
         BI_REG_BIT(bi_preload_reg(BI_PRELOAD_BLEND_LINK, ctx->arch));

      /* With PAN_G2_PRELOAD_DIRECT the coverage and sample registers are r0 and r1,
       * and blend shaders leave them alone (see bi_allocate_registers). */
      if (ctx->arch >= 15 && pan_g2_preload_direct())
         clobber &= ~bi_reg_mask(2);

      for (unsigned i = 0; i < l->node_count; ++i) {
         if (l->graph->live_at_blend[i])
            l->affinity[i] &= ~clobber;
      }
   }
}

static struct lcra_state *
bi_allocate_registers(bi_context *ctx, struct lcra_graph *graph, bool *success,
                      unsigned reg_limit)
{
   struct lcra_state *l = lcra_alloc_equations(graph);

   /* Blend shaders are restricted to R0-R15. Other shaders at full
    * occupancy also can access R48-R63. At half occupancy they can access
    * the whole file. */

   bi_regmask default_affinity =
      ctx->inputs->is_blend ? bi_reg_mask(16)
      : reg_limit != 32     ? bi_reg_mask(reg_limit)
      : ctx->arch >= 15     ? bi_reg_mask(32)
                  : (bi_reg_mask(16) | (bi_reg_mask(16) << 48));

   /* PAN_G2_PRELOAD_DIRECT: a blend shader may run after any BLEND and reads the coverage
    * from r0 and the sample ID from r1. Blend shaders never write either, and fragment
    * shaders keep r1 for the whole shader. r0 is held by the coverage value, which is
    * pinned there below. */
   const bool g2_direct = ctx->arch >= 15 && ctx->stage == MESA_SHADER_FRAGMENT &&
                          pan_g2_preload_direct();
   if (g2_direct)
      default_affinity &= ctx->inputs->is_blend ? ~bi_reg_mask(2)
                                                : ~BI_REG_BIT(1);

   /* To test spilling, mimic a small register file */
   if (bifrost_debug & BIFROST_DBG_SPILL && !ctx->inputs->is_blend && (bifrost_debug & BIFROST_DBG_NOSSARA))
      default_affinity &= bi_reg_mask(48) << 8;

   bi_foreach_instr_global(ctx, ins) {
      bi_foreach_dest(ins, d)
         l->affinity[ins->dest[d].value] = default_affinity;

      /* Blend shaders expect the src colour to be in blend_src0_c0
       * through c3 */
      if (ins->op == BI_OPCODE_BLEND && !ctx->inputs->is_blend) {
         assert(bi_is_ssa(ins->src[0]) && ins->src[0].offset == 0);
         lcra_fix(l, ins->src[0].value,
                     bi_preload_reg(BI_PRELOAD_BLEND_SRC0_C0, ctx->arch));

         /* The blend shader finds the coverage in r0 */
         if (g2_direct && bi_is_ssa(ins->src[1]))
            lcra_fix(l, ins->src[1].value,
                     bi_preload_reg(BI_PRELOAD_CUMULATIVE_COVERAGE, ctx->arch));

         /* Dual source blend input in blend_src1_c0 through c3 */
         if (bi_is_ssa(ins->src[4]))
            lcra_fix(l, ins->src[4].value,
                     bi_preload_reg(BI_PRELOAD_BLEND_SRC1_C0, ctx->arch));

         /* Writes to blend link */
         if (!bi_is_null(ins->dest[0]))
            lcra_fix(l, ins->dest[0].value,
                     bi_preload_reg(BI_PRELOAD_BLEND_LINK, ctx->arch));
      }

      /* Coverage mask writes stay in the cumulative coverage reg */
      if ((ins->op == BI_OPCODE_ATEST || ins->op == BI_OPCODE_ZS_EMIT) &&
          !bi_is_null(ins->dest[0])) {
         lcra_fix(l, ins->dest[0].value,
                     bi_preload_reg(BI_PRELOAD_CUMULATIVE_COVERAGE, ctx->arch));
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
            lcra_fix(l, ins->src[0].value,
                     bi_preload_reg(BI_PRELOAD_CUMULATIVE_COVERAGE, ctx->arch));
      }
   }

   bi_compute_affinity(ctx, l, reg_limit);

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

      bi_regmask affinity = l->affinity[node];

      if (ctx->inputs->is_blend) {
         /* We're allowed to coalesce the moves to these */
         affinity |=
            BI_REG_BIT(bi_preload_reg(BI_PRELOAD_BLEND_LINK, ctx->arch));
         affinity |= BI_REG_BIT(
            bi_preload_reg(BI_PRELOAD_CUMULATIVE_COVERAGE, ctx->arch));
      }

      /* Try to coalesce */
      if ((affinity & BI_REG_BIT(reg)) &&
          (lcra_noninterfering(l, node) & BI_REG_BIT(reg)))
         lcra_fix(l, node, reg);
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
   l->high_first = reg_limit > 64 && pan_g2_high_regs_first();
   l->hint_room = ctx->arch == 15 && (pan_g2_isel2() & BITFIELD_BIT(15));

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

            if (bi_is_ssa(src) && l->pref[src.value] < 0 && q >= 0 &&
                q < MAX2(reg_limit, BI_MAX_REGS))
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

   if (!*success && initial && l->hint_room) {
      l->hint_room = false;
      memcpy(l->solutions, initial, l->node_count * sizeof(unsigned));
      *success = lcra_solve(l, true);
   }

   ctx->g2_ra_plain = !*success && initial;
   if (ctx->g2_ra_plain) {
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
      ctx->stage == MESA_SHADER_FRAGMENT || va_v15_preload_direct(ctx)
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
      best_benefit = lcra_count_constraints(l->graph, best_node);
   }

   /* Of the nodes with the highest benefit, the first */
   struct lcra_graph *g = l->graph;
   nodearray *row = &g->linear[l->spill_node];
   const unsigned count = nodearray_is_sparse(row) ? row->size : l->node_count;
   const signed initial = best_node;

   for (unsigned e = 0; e < count; ++e) {
      const bool sparse = nodearray_is_sparse(row);
      const unsigned i = sparse ? nodearray_sparse_key(&row->sparse[e]) : e;

      /* Only spill nodes that interfere with the node failing
       * register allocation. It's pointless to spill anything else */
      if (!sparse && !nodearray_dense_get(row, i))
         continue;

      if (BITSET_TEST(no_spill, i))
         continue;

      unsigned benefit = lcra_count_constraints(g, i);

      if (benefit > best_benefit ||
          (benefit == best_benefit && best_node != initial && i < best_node)) {
         best_benefit = benefit;
         best_node = i;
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

/* Bring the graph up to date after bi_spill_register(). That changes where the
 * spilled node is live and adds nodes for the fills. The spill code touches no
 * other node, so all others stay live where they were, and the edges between
 * them stay the same. Returns false when the graph has to be built again. */
static bool
lcra_graph_update_spill(bi_context *ctx, struct lcra_graph *g, unsigned spilled)
{
   const unsigned old_count = g->node_count;

   if (ctx->ssa_alloc > g->capacity)
      return false;

   /* The blocks with a node that changed. None of these nodes may be live into
    * a block. */
   BITSET_WORD *blocks = BITSET_CALLOC(ctx->num_blocks);
   unsigned *filled_in = calloc(ctx->ssa_alloc - old_count + 1, sizeof(*filled_in));
   bool local = true;

   bi_foreach_block(ctx, block) {
      unsigned written = 0;

      bi_foreach_instr_in_block(block, ins) {
         bi_foreach_ssa_src(ins, s) {
            const unsigned node = ins->src[s].value;

            if (node == spilled) {
               const unsigned mask = BITFIELD_MASK(bi_count_read_registers(ins, s))
                                     << ins->src[s].offset;
               local &= !(mask & ~written);
            } else if (node >= old_count) {
               local &= filled_in[node - old_count] == block->index + 1;
            }
         }

         bi_foreach_dest(ins, d) {
            const unsigned node = ins->dest[d].value;

            if (node == spilled)
               written |= bi_writemask(ins, d);
            else if (node >= old_count)
               filled_in[node - old_count] = block->index + 1;
            else
               continue;

            BITSET_SET(blocks, block->index);
         }
      }
   }

   free(filled_in);
   if (!local) {
      free(blocks);
      return false;
   }

   /* Take the spilled node out */
   nodearray *row = &g->linear[spilled];
   const bool sparse = nodearray_is_sparse(row);
   const unsigned size = sparse ? row->size : old_count;

   for (unsigned e = 0; e < size; ++e) {
      const unsigned i = sparse ? nodearray_sparse_key(&row->sparse[e]) : e;

      if (!sparse && !nodearray_dense_get(row, i))
         continue;

      const nodearray_value was = nodearray_clear(&g->linear[i], spilled);
      if (g->constraint_count[i] >= 0)
         g->constraint_count[i] -= util_bitcount(was);
   }

   nodearray_reset(&g->pool, row);
   g->constraint_count[spilled] = -1;
   g->live_at_blend[spilled] = false;

   for (unsigned b = 0; b < ctx->num_blocks; ++b) {
      struct bi_ra_live *in = &g->liveness.live[g->liveness.first[b]];

      for (unsigned i = 0; i < g->liveness.count[b]; ++i) {
         if (in[i].node == spilled)
            in[i].mask = 0;
      }
   }

   /* Fill the rows of the nodes that changed */
   g->node_count = ctx->ssa_alloc;
   g->updating = true;
   g->changed[spilled] = true;
   for (unsigned i = old_count; i < g->node_count; ++i)
      g->changed[i] = true;

   bi_foreach_block(ctx, block) {
      if (BITSET_TEST(blocks, block->index))
         lcra_graph_add_block(g, block);
   }

   /* The other side of their edges, each once so that the counts stay right */
   for (unsigned i = 0; i < 1 + g->node_count - old_count; ++i) {
      const unsigned node = i ? old_count + i - 1 : spilled;
      nodearray *own = &g->linear[node];
      const bool own_sparse = nodearray_is_sparse(own);
      const unsigned own_size = own_sparse ? own->size : g->node_count;

      if (own_sparse) {
         nodearray_sparse_foreach(own, elem)
            g->scratch[nodearray_sparse_key(elem)] |= nodearray_sparse_value(elem);
      }

      for (unsigned e = 0; e < own_size; ++e) {
         const unsigned other = own_sparse ? nodearray_sparse_key(&own->sparse[e]) : e;
         const nodearray_value value =
            own_sparse ? g->scratch[other] : nodearray_dense_get(own, other);

         if (own_sparse)
            g->scratch[other] = 0;
         if (!value || g->changed[other])
            continue;

         lcra_add_constraint(g, other, node, util_bitreverse(value) >> 17);
         if (g->constraint_count[other] >= 0)
            g->constraint_count[other] += util_bitcount(value);
      }
   }

   g->updating = false;
   g->changed[spilled] = false;
   for (unsigned i = old_count; i < g->node_count; ++i)
      g->changed[i] = false;

   free(blocks);
   return true;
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
   struct bi_ra_liveness liveness = {0};
   struct bi_live_set live;

   bi_compute_liveness_ra(ctx, &liveness);
   bi_live_set_init(&live, ctx->ssa_alloc);

   bi_foreach_block_rev(ctx, block) {
      bi_foreach_successor(block, succ)
         bi_live_set_add(&live, &liveness, succ);

      bi_foreach_instr_in_block_safe_rev(block, ins) {
         bool all_null = true;

         bi_foreach_dest(ins, d) {
            if (live.mask[ins->dest[d].value] & bi_writemask(ins, d))
               all_null = false;
         }

         if (all_null && !bi_side_effects(ins))
            bi_remove_instruction(ins);
         else
            bi_liveness_ins_update_ra(&live, ins);
      }

      /* Without the removed instructions no more is live than before */
      assert(live.count <= liveness.count[block->index]);
      liveness.count[block->index] = live.count;
      for (unsigned i = 0; i < live.count; ++i) {
         liveness.live[liveness.first[block->index] + i] =
            (struct bi_ra_live){live.nodes[i], live.mask[live.nodes[i]]};
      }

      bi_live_set_clear(&live);
   }

   bi_live_set_fini(&live);
   bi_ra_liveness_fini(&liveness);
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
static bool
bi_coalesce_tied(bi_context *ctx)
{
   bool progress = false;

   if (ctx->reg_alignment) {
      ralloc_free(ctx->reg_alignment);
      ctx->reg_alignment = NULL;
   }
   bi_foreach_instr_global(ctx, I) {
      if (!bi_is_tied(I))
         continue;

      progress = true;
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

   return progress;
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
   const bi_regmask bit = BI_REG_BIT(dst);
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
g2_slot_registers(bi_context *ctx, uint64_t slots, bi_regmask available[64])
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
      bi_regmask regs = block->reg_live_out;
      bi_foreach_instr_in_block_rev(block, I) {
         uint64_t slot = va_direct_tls_words(I) == 1 ?
                            (BITFIELD64_BIT(I->byte_offset / 4) & slots) : 0;
         bi_regmask busy = regs | bi_instr_read_mask(I, false) | bi_instr_write_mask(I);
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
   bi_regmask free_regs = bi_reg_mask(16) << 48;
   bi_regmask available[64];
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
      regs[best] = bi_regs_ffs(available[best] & free_regs) - 1;
      free_regs &= ~BI_REG_BIT(regs[best]);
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

/* Allocation adds spill and fill instructions but never removes one, so with too many of
 * them there is no need to finish it. */
static bool
g2_spills_too_much(bi_context *ctx)
{
   if (ctx->g2_max_spills_fills == UINT_MAX)
      return false;

   unsigned count = 0;
   bi_foreach_instr_global(ctx, I)
      count += (op_is_load(I->op) || op_is_store(I->op)) && I->seg == BI_SEG_TL;

   return count > ctx->g2_max_spills_fills;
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
         const unsigned k = regs_to_use - MIN2(ctx->g2_ssa_slack, regs_to_use / 2);
         if (!bi_spill_ssa(ctx, k)) {
            ctx->g2_lcra_gave_up = true;
            return;
         }
         if (bi_g2_spill_paths(ctx) && (pan_g2_spill() & BITFIELD_BIT(14)))
            bi_sink_spills(ctx, k);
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

   if (g2_spills_too_much(ctx)) {
      ctx->g2_lcra_gave_up = true;
      return;
   }

   bi_drop_liveness_ssa(ctx);

   struct lcra_graph graph = {0};
   lcra_graph_init(ctx, &graph);

   /* Try with reduced register pressure to improve thread count */
   if (ctx->arch >= 7) {
      l = bi_allocate_registers(ctx, &graph, &success, 32);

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
      l = bi_allocate_registers(ctx, &graph, &success, 48);

      if (success) {
         ctx->info.work_reg_count = 48;
      } else {
         lcra_free(l);
         l = NULL;
      }
   }

   const unsigned reg_limit = ctx->g2_reg_cap ? ctx->g2_reg_cap : BI_MAX_REGS;

   /* PAN_G2_MAX_REGS: another schedule than the one that spilled may still fit */
   if (!success && reg_limit > BI_MAX_REGS) {
      l = bi_allocate_registers(ctx, &graph, &success, BI_MAX_REGS);

      if (success) {
         ctx->info.work_reg_count = BI_MAX_REGS;
      } else {
         lcra_free(l);
         l = NULL;
      }
   }

   /* Otherwise, use the register file and spill until we succeed */
   while (!success && ((iter_count++) < max_iters)) {
      l = bi_allocate_registers(ctx, &graph, &success, reg_limit);

      if (success) {
         ctx->info.work_reg_count = reg_limit;
      } else if (ctx->g2_lcra_cap && iter_count >= ctx->g2_lcra_cap) {
         /* The caller compiles the shader again the default way. */
         ctx->g2_lcra_gave_up = true;
         lcra_free(l);
         lcra_graph_fini(&graph);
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

         if (g2_spills_too_much(ctx)) {
            ctx->g2_lcra_gave_up = true;
            lcra_graph_fini(&graph);
            return;
         }

         /* In case the spill affected an instruction with tied
          * operands, we need to fix up.
          */
         if (bi_coalesce_tied(ctx) ||
             !lcra_graph_update_spill(ctx, &graph, spill_node)) {
            lcra_graph_fini(&graph);
            lcra_graph_init(ctx, &graph);
         }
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
      if (ctx->stage == MESA_SHADER_FRAGMENT && !ctx->inputs->is_blend &&
          (pan_g2_spill() & BITFIELD_BIT(11)))
         reduced |= bi_opt_pack_tls_stores(ctx);
      if (ctx->stage == MESA_SHADER_FRAGMENT && !ctx->inputs->is_blend &&
          (pan_g2_spill() & BITFIELD_BIT(12)))
         reduced |= bi_opt_pack_tls_loads(ctx);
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
   lcra_graph_fini(&graph);
}
