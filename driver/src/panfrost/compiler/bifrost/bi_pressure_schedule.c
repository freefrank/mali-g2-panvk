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

static void
add_loads(struct sched_node *node, struct util_dynarray *loads)
{
   util_dynarray_foreach(loads, struct sched_node *, l)
      add_dep(node, *l);
   util_dynarray_clear(loads);
}

/* last_write: an entry for each SSA value, all NULL before and after.
 * relaxed: for bi_latency_schedule(). Loads only stay behind the stores before them, not behind
 * each other, and vertex outputs depend on nothing but what they read. */
static struct dag *
create_dag(bi_context *ctx, bi_block *block, void *memctx, struct sched_node **last_write,
           struct sched_node ***nodes_out, unsigned *count_out, bool relaxed)
{
   unsigned count = 0, messages = 0;
   bi_foreach_instr_in_block(block, I) {
      if (I->op == BI_OPCODE_JUMP || bi_get_opcode_props(I)->branch)
         break;
      messages += bi_get_opcode_props(I)->message != BIFROST_MESSAGE_NONE;
      count++;
   }

   const bool candidate = count >= 3 && count <= 4096 && messages >= 2;
   if (relaxed && !candidate)
      return NULL;
   ctx->g2_lat_candidate |= candidate;

   struct sched_node *storage = rzalloc_array(memctx, struct sched_node, count);
   struct sched_node **nodes = ralloc_array(memctx, struct sched_node *, count);
   unsigned n = 0;

   struct dag *dag = dag_create(memctx);

   struct sched_node *coverage = NULL;
   struct sched_node *last_blend = NULL;
   struct sched_node *preload = NULL;

   /* PAN_G2_NO_ATEST bit 8: nothing that comes after ATEST or ZS_EMIT moves ahead of it, see
    * pan_nir_g2_coverage_first(). */
   const bool atest_first = ctx->arch == 15 && ctx->stage == MESA_SHADER_FRAGMENT &&
                            ctx->nir->info.fs.uses_discard &&
                            (pan_g2_no_atest() & BITFIELD_BIT(8));
   struct sched_node *atest = NULL;

   /* Last memory load, to serialize stores against */
   struct sched_node *memory_load = NULL;

   /* Last memory store, to serialize loads and stores against */
   struct sched_node *memory_store = NULL;

   /* relaxed: every load since that store */
   struct util_dynarray loads;
   util_dynarray_init(&loads, memctx);

   bi_foreach_instr_in_block(block, I) {
      /* Leave branches at the end */
      if (I->op == BI_OPCODE_JUMP || bi_get_opcode_props(I)->branch)
         break;

      assert(I->branch_target == NULL);

      struct sched_node *node = &storage[n];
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
      add_dep(node, atest);
      if (atest_first && (I->op == BI_OPCODE_ATEST || I->op == BI_OPCODE_ZS_EMIT))
         atest = node;

      switch (bi_get_opcode_props(I)->message) {
      case BIFROST_MESSAGE_LOAD:
         /* Regular memory loads needs to be serialized against
          * other memory access. However, UBO memory is read-only
          * so it can be moved around freely.
          */
         if (I->seg != BI_SEG_UBO && relaxed) {
            add_dep(node, memory_store);
            util_dynarray_append(&loads, node);
            memory_load = node;
         } else if (I->seg != BI_SEG_UBO) {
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
            if (relaxed)
               util_dynarray_append(&loads, node);
            else
               add_dep(node, memory_load);
            memory_load = node;
         }

         break;

      case BIFROST_MESSAGE_STORE:
         assert(I->seg != BI_SEG_UBO);
         if (relaxed && I->g2_vs_out)
            break;
         add_loads(node, &loads);
         add_dep(node, memory_load);
         add_dep(node, memory_store);
         memory_store = node;
         break;

      case BIFROST_MESSAGE_ATOMIC:
      case BIFROST_MESSAGE_BARRIER:
         add_loads(node, &loads);
         add_dep(node, memory_load);
         add_dep(node, memory_store);
         memory_load = node;
         memory_store = node;
         break;

      case BIFROST_MESSAGE_BLEND:
         /* MRT colours are distinct SSA values but RA precolours each
          * staging copy to the same registers. Keep its definition after
          * the previous BLEND without serializing the colour computation.
          */
         if (ctx->arch == 15 && I->op == BI_OPCODE_BLEND) {
            if (last_blend) {
               bi_foreach_ssa_src(I, s) {
                  struct sched_node *def = last_write[I->src[s].value];
                  if (bi_is_staging_src(I, s) && def && def->index > last_blend->index)
                     add_dep(def, last_blend);
               }
            }
            last_blend = node;
         }
         FALLTHROUGH;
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
         add_loads(node, &loads);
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

   for (unsigned i = 0; i < n; ++i) {
      bi_foreach_dest(nodes[i]->instr, d)
         last_write[nodes[i]->instr->dest[d].value] = NULL;
   }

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

static unsigned **
td_users(struct sched_node **nodes, unsigned n, unsigned *deps,
         unsigned *nr_users, void *memctx)
{
   size_t total = 0;
   for (unsigned i = 0; i < n; ++i) {
      deps[i] = util_dynarray_num_elements(&nodes[i]->dag.edges, struct dag_edge);
      total += nodes[i]->dag.parent_count;
   }

   unsigned **users = ralloc_array(memctx, unsigned *, n);
   unsigned *data = ralloc_array(memctx, unsigned, MAX2(total, 1));
   for (unsigned i = 0; i < n; ++i) {
      users[i] = data;
      data += nodes[i]->dag.parent_count;
   }

   for (unsigned i = 0; i < n; ++i) {
      util_dynarray_foreach(&nodes[i]->dag.edges, struct dag_edge, e) {
         unsigned c = ((struct sched_node *)e->child)->index;
         assert(nr_users[c] < nodes[c]->dag.parent_count);
         users[c][nr_users[c]++] = i;
      }
   }
   return users;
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
   unsigned *deps = ralloc_array(memctx, unsigned, n);
   unsigned *nr_users = rzalloc_array(memctx, unsigned, n);
   unsigned **users = td_users(nodes, n, deps, nr_users, memctx);

   BITSET_WORD *ready = rzalloc_array(memctx, BITSET_WORD, BITSET_WORDS(n));
   for (unsigned i = 0; i < n; ++i)
      if (!deps[i])
         BITSET_SET(ready, i);

   struct sched_node **order = ralloc_array(memctx, struct sched_node *, n);
   td_count_uses(block, uses_left, false);
   for (unsigned k = 0; k < n; ++k) {
      signed best_delta = INT32_MAX;
      unsigned best = n;
      unsigned i;
      BITSET_FOREACH_SET(i, ready, n) {
         signed d = td_delta(nodes[i]->instr, uses_left, block->ssa_live_out);
         if (d < best_delta) {
            best_delta = d;
            best = i;
         }
      }
      assert(best < n);
      BITSET_CLEAR(ready, best);
      order[k] = nodes[best];
      td_retire(nodes[best]->instr, uses_left);
      for (unsigned u = 0; u < nr_users[best]; ++u) {
         unsigned p = users[best][u];
         if (--deps[p] == 0)
            BITSET_SET(ready, p);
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
                        unsigned *uses_left, struct sched_node **last_write, void *memctx)
{
   struct sched_node **nodes;
   unsigned nr_nodes;
   struct sched_ctx s = {
      .dag = create_dag(ctx, block, memctx, last_write, &nodes, &nr_nodes, false),
      .live = live,
   };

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

   struct sched_ctx s2 = {
      .dag = create_dag(ctx, block, memctx, last_write, &nodes, &nr_nodes, false),
      .live = live,
   };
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

static bool
g2_wide_ubo_block(bi_block *block)
{
   unsigned wide = 0, other = 0, count = 0;
   bi_foreach_instr_in_block(block, I) {
      const enum bifrost_message_type msg = bi_get_opcode_props(I)->message;
      if (++count > 4096 || bi_is_scheduling_barrier(I) ||
          msg == BIFROST_MESSAGE_TEX || msg == BIFROST_MESSAGE_ATOMIC ||
          msg == BIFROST_MESSAGE_BARRIER)
         return false;
      if ((I->op == BI_OPCODE_LD_PKA_I128 || I->op == BI_OPCODE_LD_PKA_I96) &&
          I->seg == BI_SEG_UBO)
         wide++;
      else if (msg == BIFROST_MESSAGE_LOAD || msg == BIFROST_MESSAGE_ATTRIBUTE)
         other++;
   }
   return wide >= 2 && wide > other;
}

void
bi_pressure_schedule(bi_context *ctx)
{
   bi_compute_liveness_ssa(ctx);
   void *memctx = ralloc_context(ctx);
   BITSET_WORD *live =
      ralloc_array(memctx, BITSET_WORD, BITSET_WORDS(ctx->ssa_alloc));
   struct sched_node **last_write =
      rzalloc_array(memctx, struct sched_node *, ctx->ssa_alloc);

   unsigned *uses_left = NULL;
   bi_foreach_block(ctx, block) {
      const bool wide = (ctx->g2_latency & BITFIELD_BIT(17)) && g2_wide_ubo_block(block);
      if (wide)
         ctx->g2_latency |= BITFIELD_BIT(2);

      const bool compare = wide || ctx->g2_sched_mode;
      if (compare && !uses_left)
         uses_left = rzalloc_array(memctx, unsigned, ctx->ssa_alloc);
      pressure_schedule_block(ctx, block, live, compare ? uses_left : NULL, last_write, memctx);
   }

   ralloc_free(memctx);
}

/* Latency scheduling (PAN_G2_LATENCY bit 2). What counts for a vertex shader is not how many
 * instructions a warp issues but how many memory round trips it takes one after the other: the
 * tiler waits for the positions in order. A top-down list schedule on a clock where a message
 * takes LAT_MESSAGE and anything else one unit, the instruction with the longest way to the end
 * of the block first. Addresses and loads therefore go out together, as long as the registers
 * last, and the arithmetic fills the wait. */
#define LAT_MESSAGE 64
#define LAT_TEXTURE 96

static unsigned
lat_of(const bi_instr *I)
{
   switch (bi_get_opcode_props(I)->message) {
   case BIFROST_MESSAGE_NONE:
      return 1;
   case BIFROST_MESSAGE_TEX:
      return LAT_TEXTURE;
   default:
      return LAT_MESSAGE;
   }
}

/* Length of an order on that clock */
static unsigned
lat_measure(struct sched_node **order, unsigned n, unsigned *finish)
{
   unsigned t = 0, end = 0;

   for (unsigned i = 0; i < n; ++i) {
      util_dynarray_foreach(&order[i]->dag.edges, struct dag_edge, e)
         t = MAX2(t, finish[((struct sched_node *)e->child)->index]);
      finish[order[i]->index] = t + lat_of(order[i]->instr);
      end = MAX2(end, finish[order[i]->index]);
      t++;
   }
   return end;
}

static void
latency_schedule_block(bi_context *ctx, bi_block *block, const uint8_t *size,
                       unsigned *uses_left, struct sched_node **last_write, signed limit,
                       void *memctx)
{
   struct sched_node **nodes;
   unsigned n;

   const bool bounded = ctx->g2_latency & BITFIELD_BIT(17);
   if (bounded && !g2_wide_ubo_block(block))
      return;

   if (!create_dag(ctx, block, memctx, last_write, &nodes, &n, true))
      return;

   unsigned *deps = ralloc_array(memctx, unsigned, n);
   unsigned *deps_left = ralloc_array(memctx, unsigned, n);
   unsigned *nr_users = rzalloc_array(memctx, unsigned, n);
   unsigned **users = td_users(nodes, n, deps, nr_users, memctx);
   unsigned *height = rzalloc_array(memctx, unsigned, n);
   unsigned *earliest = rzalloc_array(memctx, unsigned, n);
   unsigned *finish = rzalloc_array(memctx, unsigned, n);
   BITSET_WORD *ready = rzalloc_array(memctx, BITSET_WORD, BITSET_WORDS(n));
   struct sched_node **order = ralloc_array(memctx, struct sched_node *, n);

   /* Dependences point back in program order, so the users of a node come after it */
   unsigned lower_bound = n;
   for (unsigned i = n; i-- > 0;) {
      for (unsigned u = 0; u < nr_users[i]; ++u)
         height[i] = MAX2(height[i], height[users[i][u]]);
      height[i] += lat_of(nodes[i]->instr);
      lower_bound = MAX2(lower_bound, height[i]);
   }

   const unsigned old_time = lat_measure(nodes, n, finish);
   if (lower_bound + LAT_MESSAGE / 2 > old_time)
      return;

   const signed old_max = td_max_pressure(block, nodes, n, uses_left);

   signed live_in = 0;
   unsigned v;
   BITSET_FOREACH_SET(v, block->ssa_live_in, ctx->ssa_alloc)
      live_in += size[v];

   /* Never fill more than the order there is, or the limit */
   const signed room = MAX2(limit - live_in, old_max);
   ctx->g2_lat_limit_matters |= room > old_max;

   /* When the registers run out the order goes over the limit to get out of it, so aim lower
    * until it stays within. Vertex shaders keep the one try they were measured with. */
   const unsigned tries = ctx->stage == MESA_SHADER_VERTEX ? 1 : 6;
   const bool fix_tight = pan_g2_latency() & BITFIELD_BIT(28);
   const unsigned ways = fix_tight ? 2 : 1;
   bool found = false;

   for (unsigned attempt = 0; attempt < tries * ways; ++attempt) {
      const signed aim = room - (signed)(attempt / ways * 3);
      const bool urgent = attempt % ways;

      memset(ready, 0, BITSET_BYTES(n));
      for (unsigned i = 0; i < n; ++i) {
         deps_left[i] = deps[i];
         if (!deps[i])
            BITSET_SET(ready, i);
         earliest[i] = 0;
      }
      td_count_uses(block, uses_left, false);
      signed pressure = 0;
      unsigned t = 0, new_time = 0;

      for (unsigned k = 0; k < n; ++k) {
         unsigned best = n, stall = n, tight = n;
         signed tight_delta = INT32_MAX;

         unsigned end = n;
         if (bounded) {
            const unsigned first = __bitset_ffs(ready, BITSET_WORDS(n));
            end = MIN2(n, first + 16);
         }
         unsigned i;
         BITSET_FOREACH_SET(i, ready, end) {
            const signed d = td_delta(nodes[i]->instr, uses_left, block->ssa_live_out);

            /* Out of registers. Of two operands that are both there it does not matter which
             * came first: taking that one starts the same half of one address after the other.
             * A sum waits for its terms in order, so when a term needs more registers than
             * later ones, the smallest step keeps starting those; the second way finishes the
             * most urgent one instead. */
            bool tighter = d < tight_delta;
            if (urgent && d > 0 && tight_delta > 0) {
               tighter = tight == n || height[i] > height[tight];
            } else if (d == tight_delta && fix_tight) {
               const unsigned at = MAX2(earliest[i], t), best_at = MAX2(earliest[tight], t);
               tighter = at < best_at || (at == best_at && height[i] > height[tight]);
            } else if (d == tight_delta) {
               tighter = earliest[i] < earliest[tight];
            }
            if (tighter) {
               tight = i;
               tight_delta = d;
            }
            if (d > 0 && pressure + d > aim)
               continue;
            if (earliest[i] <= t) {
               if (best == n || height[i] > height[best])
                  best = i;
            } else if (stall == n || earliest[i] < earliest[stall] ||
                       (earliest[i] == earliest[stall] && height[i] > height[stall])) {
               stall = i;
            }
         }

         /* Nothing to do before a message comes back, or no registers left */
         if (best == n)
            best = stall != n ? stall : tight;
         assert(best < n);

         t = MAX2(t, earliest[best]);
         const unsigned done = t + lat_of(nodes[best]->instr);
         new_time = MAX2(new_time, done);
         t++;

         BITSET_CLEAR(ready, best);
         order[k] = nodes[best];
         pressure += td_delta(nodes[best]->instr, uses_left, block->ssa_live_out);
         if (pressure > room)
            break;

         td_retire(nodes[best]->instr, uses_left);
         for (unsigned u = 0; u < nr_users[best]; ++u) {
            unsigned p = users[best][u];
            earliest[p] = MAX2(earliest[p], done);
            if (--deps_left[p] == 0)
               BITSET_SET(ready, p);
         }
      }

      /* At least half a round trip, and no more registers than allowed */
      if (pressure <= room && new_time + LAT_MESSAGE / 2 <= old_time) {
         found = true;
         break;
      }
   }
   if (!found)
      return;

   for (unsigned i = n; i-- > 0;) {
      bi_remove_instruction(order[i]->instr);
      list_add(&order[i]->instr->link, &block->instructions);
   }
   ctx->g2_lat_used = true;
}

void
bi_latency_schedule(bi_context *ctx)
{
   bi_compute_liveness_ssa(ctx);

   void *memctx = ralloc_context(ctx);
   unsigned *uses_left = rzalloc_array(memctx, unsigned, ctx->ssa_alloc);
   struct sched_node **last_write =
      rzalloc_array(memctx, struct sched_node *, ctx->ssa_alloc);
   uint8_t *size = rzalloc_array(memctx, uint8_t, ctx->ssa_alloc);
   const unsigned want = (ctx->g2_latency >> 8) & 0xff;
   const unsigned limit = ctx->g2_latency & BITFIELD_BIT(17) ? 24 : 44;

   bi_foreach_instr_global(ctx, I) {
      bi_foreach_dest(I, d)
         size[I->dest[d].value] = bi_count_write_registers(I, d);
   }

   bi_foreach_block(ctx, block)
      latency_schedule_block(ctx, block, size, uses_left, last_write, want ? want : limit, memctx);

   ralloc_free(memctx);
}
