/*
 * Copyright (C) 2022 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

/* Bottom-up local scheduler to reduce register pressure */

#include <stdio.h>
#include <stdlib.h>
#include "util/dag.h"
#include "compiler.h"

struct sched_ctx {
   /* Dependency graph */
   struct dag *dag;

   /* Live set */
   BITSET_WORD *live;

   /* Depth-first variant: stamp of the latest request for a node's result */
   unsigned clock;
};

struct sched_node {
   struct dag_node dag;

   /* Instruction this node represents */
   bi_instr *instr;

   /* Position in program order */
   unsigned index;

   /* When a scheduled instruction last asked for this node's result (depth-first variant) */
   unsigned stamp;
};

static void
add_dep(struct sched_node *a, struct sched_node *b)
{
   if (a && b)
      dag_add_edge(&a->dag, &b->dag, 0);
}

static struct dag *
create_dag(bi_context *ctx, bi_block *block, void *memctx,
           struct sched_node ***nodes_out, unsigned *count_out)
{
   unsigned count = 0;
   bi_foreach_instr_in_block(block, I)
      count++;
   struct sched_node **nodes = ralloc_array(memctx, struct sched_node *, count);
   unsigned n = 0;

   struct dag *dag = dag_create(ctx);

   struct sched_node **last_write =
      calloc(ctx->ssa_alloc, sizeof(struct sched_node *));
   struct sched_node *coverage = NULL;
   struct sched_node *preload = NULL;

   /* Last memory load, to serialize stores against */
   struct sched_node *memory_load = NULL;

   /* Last memory store, to serialize loads and stores against */
   struct sched_node *memory_store = NULL;

   bi_foreach_instr_in_block(block, I) {
      /* Leave branches at the end */
      if (I->op == BI_OPCODE_JUMP || bi_get_opcode_props(I)->branch)
         break;

      assert(I->branch_target == NULL);

      struct sched_node *node = rzalloc(memctx, struct sched_node);
      node->instr = I;
      node->index = n;
      nodes[n++] = node;
      dag_init_node(dag, &node->dag);

      /* Reads depend on writes, no other hazards in SSA */
      bi_foreach_ssa_src(I, s)
         add_dep(node, last_write[I->src[s].value]);

      bi_foreach_dest(I, d)
         last_write[I->dest[d].value] = node;

      add_dep(node, preload);

      switch (bi_get_opcode_props(I)->message) {
      case BIFROST_MESSAGE_LOAD:
         /* Regular memory loads needs to be serialized against
          * other memory access. However, UBO memory is read-only
          * so it can be moved around freely.
          */
         if (I->seg != BI_SEG_UBO) {
            add_dep(node, memory_store);
            /* Chain loads together so a store cannot be scheduled
             * between two loads to the same address. Without alias
             * analysis we conservatively serialize all loads.
             */
            add_dep(node, memory_load);
            memory_load = node;
         }

         break;

      case BIFROST_MESSAGE_ATTRIBUTE:
         /* Regular attribute loads can be reordered, but
          * writeable attributes can't be. Our one use of
          * writeable attributes are images.
          */
         if ((I->op == BI_OPCODE_LD_TEX) || (I->op == BI_OPCODE_LD_TEX_IMM) ||
             (I->op == BI_OPCODE_LD_ATTR_TEX)) {
            add_dep(node, memory_store);
            add_dep(node, memory_load);
            memory_load = node;
         }

         break;

      case BIFROST_MESSAGE_STORE:
         assert(I->seg != BI_SEG_UBO);
         add_dep(node, memory_load);
         add_dep(node, memory_store);
         memory_store = node;
         break;

      case BIFROST_MESSAGE_ATOMIC:
      case BIFROST_MESSAGE_BARRIER:
         add_dep(node, memory_load);
         add_dep(node, memory_store);
         memory_load = node;
         memory_store = node;
         break;

      case BIFROST_MESSAGE_BLEND:
      case BIFROST_MESSAGE_Z_STENCIL:
      case BIFROST_MESSAGE_TILE:
         add_dep(node, coverage);
         coverage = node;
         break;

      case BIFROST_MESSAGE_ATEST:
         /* ATEST signals the end of shader side effects */
         add_dep(node, memory_store);
         memory_store = node;

         /* ATEST also updates coverage */
         add_dep(node, coverage);
         coverage = node;
         break;
      default:
         break;
      }

      if (I->op == BI_OPCODE_DISCARD_F32) {
         /* Serialize against ATEST */
         add_dep(node, coverage);
         coverage = node;
      }
      if (I->op == BI_OPCODE_DISCARD_F32 ||
          bi_is_scheduling_barrier(I)) {
         /* Serialize against memory operations and barriers.
          *
          * TODO: This is *not* quite sufficient in the case of a scheduling
          * barrier. We need to serialize against *all* operations with
          * side-effects in that case.
          */
         add_dep(node, memory_load);
         add_dep(node, memory_store);
         memory_load = node;
         memory_store = node;
      }
      if ((I->op == BI_OPCODE_PHI) ||
          (I->op == BI_OPCODE_MOV_I32 &&
           I->src[0].type == BI_INDEX_REGISTER)) {
         preload = node;
      }
   }

   free(last_write);

   *nodes_out = nodes;
   *count_out = n;
   return dag;
}

/* Top-down pressure accounting. uses_left[v] is the number of instructions in the block, the
 * terminating branch included, still to read v. */
static void
td_count_uses(bi_block *block, unsigned *uses_left, bool reset)
{
   bi_foreach_instr_in_block(block, I) {
      bi_foreach_ssa_src(I, s)
         uses_left[I->src[s].value] = 0;
      bi_foreach_dest(I, d)
         uses_left[I->dest[d].value] = 0;
   }
   if (reset)
      return;
   bi_foreach_instr_in_block(block, I) {
      bi_foreach_ssa_src(I, s) {
         bool dupe = false;
         for (unsigned i = 0; i < s; ++i)
            dupe |= bi_is_equiv(I->src[i], I->src[s]);
         if (!dupe)
            uses_left[I->src[s].value]++;
      }
   }
}

static signed
td_delta(const bi_instr *I, const unsigned *uses_left, const BITSET_WORD *live_out)
{
   signed delta = 0;

   bi_foreach_dest(I, d) {
      unsigned v = I->dest[d].value;
      if (uses_left[v] || BITSET_TEST(live_out, v))
         delta += bi_count_write_registers(I, d);
   }

   bi_foreach_ssa_src(I, s) {
      bool dupe = false;
      for (unsigned i = 0; i < s; ++i)
         dupe |= bi_is_equiv(I->src[i], I->src[s]);
      unsigned v = I->src[s].value;
      if (!dupe && uses_left[v] == 1 && !BITSET_TEST(live_out, v))
         delta -= bi_count_read_registers(I, s);
   }

   return delta;
}

static void
td_retire(const bi_instr *I, unsigned *uses_left)
{
   bi_foreach_ssa_src(I, s) {
      bool dupe = false;
      for (unsigned i = 0; i < s; ++i)
         dupe |= bi_is_equiv(I->src[i], I->src[s]);
      if (!dupe)
         uses_left[I->src[s].value]--;
   }
}

/* Peak pressure of the block's instructions in the given order, relative to the live-in set. */
static signed
td_max_pressure(bi_block *block, struct sched_node **order, unsigned n, unsigned *uses_left)
{
   td_count_uses(block, uses_left, false);
   signed pressure = 0, max_pressure = 0;
   for (unsigned i = 0; i < n; ++i) {
      pressure += td_delta(order[i]->instr, uses_left, block->ssa_live_out);
      max_pressure = MAX2(max_pressure, pressure);
      td_retire(order[i]->instr, uses_left);
   }
   return max_pressure;
}

/* Top-down list scheduling that always takes the ready instruction freeing the most registers,
 * in program order among equals. The greedy bottom-up pass cannot pull a long chain (a
 * texture fetch and the ALU work decoding it) down next to a distant consumer, because every
 * step of the chain raises the pressure it sees; top-down, the chain's last instruction frees
 * what the chain built up. */
static struct sched_node **
td_schedule(bi_block *block, struct sched_node **nodes, unsigned n, unsigned *uses_left,
            void *memctx)
{
   unsigned *deps = rzalloc_array(memctx, unsigned, n);
   unsigned *nr_users = rzalloc_array(memctx, unsigned, n);
   for (unsigned i = 0; i < n; ++i) {
      util_dynarray_foreach(&nodes[i]->dag.edges, struct dag_edge, e) {
         deps[i]++;
         nr_users[((struct sched_node *)e->child)->index]++;
      }
   }
   unsigned **users = ralloc_array(memctx, unsigned *, n);
   unsigned *fill = rzalloc_array(memctx, unsigned, n);
   for (unsigned i = 0; i < n; ++i)
      users[i] = ralloc_array(memctx, unsigned, MAX2(nr_users[i], 1));
   for (unsigned i = 0; i < n; ++i) {
      util_dynarray_foreach(&nodes[i]->dag.edges, struct dag_edge, e) {
         unsigned c = ((struct sched_node *)e->child)->index;
         users[c][fill[c]++] = i;
      }
   }

   bool *ready = rzalloc_array(memctx, bool, n);
   for (unsigned i = 0; i < n; ++i)
      ready[i] = deps[i] == 0;

   struct sched_node **order = ralloc_array(memctx, struct sched_node *, n);
   td_count_uses(block, uses_left, false);
   for (unsigned k = 0; k < n; ++k) {
      signed best_delta = INT32_MAX;
      unsigned best = n;
      for (unsigned i = 0; i < n; ++i) {
         if (!ready[i])
            continue;
         signed d = td_delta(nodes[i]->instr, uses_left, block->ssa_live_out);
         if (d < best_delta) {
            best_delta = d;
            best = i;
         }
      }
      assert(best < n);
      ready[best] = false;
      order[k] = nodes[best];
      td_retire(nodes[best]->instr, uses_left);
      for (unsigned u = 0; u < nr_users[best]; ++u) {
         unsigned p = users[best][u];
         if (--deps[p] == 0)
            ready[p] = true;
      }
   }
   return order;
}

/*
 * Calculate the change in register pressure from scheduling a given
 * instruction. Equivalently, calculate the difference in the number of live
 * registers before and after the instruction, given the live set after the
 * instruction. This calculation follows immediately from the dataflow
 * definition of liveness:
 *
 *      live_in = (live_out - KILL) + GEN
 */
static signed
calculate_pressure_delta(bi_instr *I, BITSET_WORD *live)
{
   signed delta = 0;

   /* Destinations must be unique */
   bi_foreach_dest(I, d) {
      if (BITSET_TEST(live, I->dest[d].value))
         delta -= bi_count_write_registers(I, d);
   }

   bi_foreach_ssa_src(I, src) {
      /* Filter duplicates */
      bool dupe = false;

      for (unsigned i = 0; i < src; ++i) {
         if (bi_is_equiv(I->src[i], I->src[src])) {
            dupe = true;
            break;
         }
      }

      if (!dupe && !BITSET_TEST(live, I->src[src].value))
         delta += bi_count_read_registers(I, src);
   }

   return delta;
}

/*
 * Choose the next instruction, bottom-up. The greedy heuristic takes the instruction with the
 * best effect on liveness. The depth-first one takes anything that frees registers, and
 * otherwise the producer most recently asked for, so a long chain (a texture fetch and the
 * work decoding it) is placed right above its consumer rather than left live across the
 * block: greedily, every step up such a chain looks like it raises the pressure.
 */
static struct sched_node *
choose_instr(struct sched_ctx *s, bool dfs)
{
   int32_t min_delta = INT32_MAX;
   struct sched_node *best = NULL;
   int32_t free_delta = 0;
   struct sched_node *best_free = NULL;

   list_for_each_entry(struct sched_node, n, &s->dag->heads, dag.link) {
      int32_t delta = calculate_pressure_delta(n->instr, s->live);

      if (!dfs) {
         if (delta < min_delta) {
            best = n;
            min_delta = delta;
         }
         continue;
      }

      if (delta < 0 && (delta < free_delta ||
                        (delta == free_delta && n->stamp > best_free->stamp))) {
         best_free = n;
         free_delta = delta;
      }
      if (!best || n->stamp > best->stamp ||
          (n->stamp == best->stamp && delta < min_delta)) {
         best = n;
         min_delta = delta;
      }
   }

   return best_free ? best_free : best;
}

/* Bottom-up list schedule of the block's DAG, which it consumes. Returns the instructions in
 * bottom-up order and the peak pressure as this pass sees it. */
static unsigned
bu_schedule(bi_context *ctx, bi_block *block, struct sched_ctx *s, bool dfs,
            struct sched_node **schedule, signed *max_out)
{
   memcpy(s->live, block->ssa_live_out, BITSET_BYTES(ctx->ssa_alloc));

   /* off by a constant, that's ok */
   signed max_pressure = 0, pressure = 0;
   unsigned nr = 0;

   while (!list_is_empty(&s->dag->heads)) {
      struct sched_node *node = choose_instr(s, dfs);
      pressure += calculate_pressure_delta(node->instr, s->live);
      max_pressure = MAX2(pressure, max_pressure);
      if (dfs) {
         util_dynarray_foreach(&node->dag.edges, struct dag_edge, e)
            ((struct sched_node *)e->child)->stamp = ++s->clock;
      }
      dag_prune_head(s->dag, &node->dag);

      schedule[nr++] = node;
      bi_liveness_ins_update_ssa(s->live, node->instr);
   }

   *max_out = max_pressure;
   return nr;
}

static void
apply_bottom_up(bi_block *block, struct sched_node **schedule, unsigned nr)
{
   for (unsigned i = 0; i < nr; ++i) {
      bi_remove_instruction(schedule[i]->instr);
      list_add(&schedule[i]->instr->link, &block->instructions);
   }
}

static signed
bu_measure(bi_block *block, struct sched_node **schedule, unsigned nr, unsigned *uses_left,
           void *memctx)
{
   struct sched_node **order = ralloc_array(memctx, struct sched_node *, nr);
   for (unsigned i = 0; i < nr; ++i)
      order[i] = schedule[nr - 1 - i];
   return td_max_pressure(block, order, nr, uses_left);
}

static void
pressure_schedule_block(bi_context *ctx, bi_block *block, BITSET_WORD *live,
                        unsigned *uses_left, void *memctx)
{
   struct sched_node **nodes;
   unsigned nr_nodes;
   struct sched_ctx s = {.dag = create_dag(ctx, block, memctx, &nodes, &nr_nodes),
                         .live = live};

   /* off by a constant, that's ok */
   signed pressure = 0;
   signed orig_max_pressure = 0;
   unsigned nr_ins = 0;

   memcpy(s.live, block->ssa_live_out, BITSET_BYTES(ctx->ssa_alloc));

   bi_foreach_instr_in_block_rev(block, I) {
      pressure += calculate_pressure_delta(I, s.live);
      orig_max_pressure = MAX2(pressure, orig_max_pressure);
      bi_liveness_ins_update_ssa(s.live, I);
      nr_ins++;
   }

   if (!uses_left || nr_nodes < 2) {
      struct sched_node **schedule = calloc(nr_ins, sizeof(struct sched_node *));
      signed max_pressure;
      unsigned nr = bu_schedule(ctx, block, &s, false, schedule, &max_pressure);
      if (max_pressure < orig_max_pressure)
         apply_bottom_up(block, schedule, nr);
      free(schedule);
      return;
   }

   /* The candidates, all measured top-down from the live-in set. The top-down one and the
    * original order use the DAG before a bottom-up pass consumes it. */
   signed orig = td_max_pressure(block, nodes, nr_nodes, uses_left);
   struct sched_node **td = td_schedule(block, nodes, nr_nodes, uses_left, memctx);
   signed td_max = td_max_pressure(block, td, nr_nodes, uses_left);

   struct sched_node **greedy = ralloc_array(memctx, struct sched_node *, nr_nodes);
   signed unused;
   unsigned nr = bu_schedule(ctx, block, &s, false, greedy, &unused);
   assert(nr == nr_nodes);
   signed greedy_max = bu_measure(block, greedy, nr, uses_left, memctx);

   struct sched_ctx s2 = {.dag = create_dag(ctx, block, memctx, &nodes, &nr_nodes),
                          .live = live};
   struct sched_node **dfs = ralloc_array(memctx, struct sched_node *, nr_nodes);
   nr = bu_schedule(ctx, block, &s2, true, dfs, &unused);
   assert(nr == nr_nodes);
   signed dfs_max = bu_measure(block, dfs, nr, uses_left, memctx);

   if (getenv("PAN_G2_TD_DEBUG") && nr > (unsigned)atoi(getenv("PAN_G2_TD_DEBUG")))
      fprintf(stderr, "SCHED block %u n=%u orig=%d greedy=%d dfs=%d td=%d\n", block->index,
              nr, orig, greedy_max, dfs_max, td_max);

   signed best = MIN2(MIN2(greedy_max, dfs_max), td_max);
   if (best >= orig)
      return;

   if (greedy_max == best) {
      apply_bottom_up(block, greedy, nr);
   } else if (dfs_max == best) {
      apply_bottom_up(block, dfs, nr);
   } else {
      for (unsigned i = nr; i-- > 0;) {
         bi_remove_instruction(td[i]->instr);
         list_add(&td[i]->instr->link, &block->instructions);
      }
   }
}

void
bi_pressure_schedule(bi_context *ctx)
{
   bi_compute_liveness_ssa(ctx);
   void *memctx = ralloc_context(ctx);
   BITSET_WORD *live =
      ralloc_array(memctx, BITSET_WORD, BITSET_WORDS(ctx->ssa_alloc));

   unsigned *uses_left = NULL;
   if (ctx->g2_sched_mode)
      uses_left = rzalloc_array(memctx, unsigned, ctx->ssa_alloc);

   bi_foreach_block(ctx, block)
      pressure_schedule_block(ctx, block, live, uses_left, memctx);

   ralloc_free(memctx);
}
