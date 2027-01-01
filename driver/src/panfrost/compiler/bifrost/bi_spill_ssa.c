/*
 * Copyright 2023-2024 Alyssa Rosenzweig
 * Copyright 2023-2024 Valve Corporation
 * Copyright 2022,2025 Collabora Ltd.
 * Copyright 2025 Arm Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "util/bitset.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"
#include "util/u_qsort.h"
#include "bi_map.h"
#include "bi_builder.h"
#include "bifrost_nir.h"
#include "compiler.h"
#include "panfrost/compiler/pan_nir.h"

/*
 * An implementation of "Register Spilling and Live-Range Splitting for SSA-Form
 * Programs" by Braun and Hack.
 */

/*
 * Next-use distances are logically in ℤ ∪ {∞}. Modeled as saturating uint32 and
 * referred to as dist_t.
 *
 * next_uses represents a next-use map. This is a sparse data structure mapping
 * variable names to next-use dist_t's. Variables with no later use (infinite
 * next-use distance) are not stored explicitly, making the time/space
 * requirements O(live variables). This is important for performance and memory
 * usage on big shaders with many blocks.
 */
#define DIST_INFINITY (UINT32_MAX)
typedef uint32_t dist_t;

static dist_t
dist_sum(dist_t A, dist_t B)
{
   return (A + B < A) ? DIST_INFINITY : (A + B);
}

struct next_uses {
   struct bi_map map;
};

static_assert(DIST_INFINITY == BI_MAP_NONE, "values that are not in the map");

static void
init_next_uses(struct next_uses *nu, struct bi_pool *pool)
{
   bi_map_init(&nu->map, pool);
}

static void
destroy_next_uses(struct next_uses *nu)
{
   bi_map_fini(&nu->map);
}

static void
clear_next_uses(struct next_uses *nu)
{
   bi_map_clear(&nu->map);
}

static void
copy_next_uses(struct next_uses *nu, const struct next_uses *from)
{
   bi_map_copy(&nu->map, &from->map);
}

static void
set_next_use(struct next_uses *nu, unsigned node, dist_t dist)
{
   bi_map_set(&nu->map, node, dist);
}

static dist_t
search_next_uses(const struct next_uses *nu, unsigned node)
{
   return bi_map_get(&nu->map, node);
}

#define foreach_next_use(nu, node, dist) bi_map_foreach(&(nu)->map, node, dist)

/*
 * Calculate the minimum of two next-use sets. Values absent from one of the
 * underlying sets are infinity so do not contribute to the minimum, instead
 * acting like a set union.
 */
static bool
minimum_next_uses(struct next_uses *nu, const struct next_uses *from)
{
   bool progress = false;

   foreach_next_use(from, node, from_dist) {
      dist_t nu_dist = search_next_uses(nu, node);

      if (from_dist < nu_dist) {
         set_next_use(nu, node, from_dist);
         progress = true;
      }
   }

   return progress;
}

static uint32_t
instr_cycles(const bi_instr *I)
{
   return 1;
}

struct spill_block {
   /* Set of values available in the register file at the end */
   unsigned W_exit[BI_NUM_REGS];
   unsigned nW_exit;

   unsigned W_entry[BI_NUM_REGS];
   unsigned nW_entry;

   /* Set of live-out spilled values at the end of the block */
   unsigned *S_exit;
   unsigned nS_exit;

   unsigned *S_entry;
   unsigned nS_entry;

   /* Estimate */
   uint32_t cycles;

   /* Next-use maps at the start/end of the block */
   struct next_uses next_use_in;
   struct next_uses next_use_out;
};

struct spill_ctx {
   void *memctx;
   bi_context *shader;
   bi_block *block;

   /* Set of values currently available in the register file */
   BITSET_WORD *W;

   /* |W| = Current register pressure */
   unsigned nW;

   /* Local IPs of next-use */
   dist_t *next_uses;

   /* For calculate_local_next_use(), DIST_INFINITY in between */
   dist_t *local_next_uses;

   /* Current local IP relative to the start of the block */
   uint32_t ip;

   /* Set of live values that have been spilled. Contrary to the paper, this
    * is not a subset of W: the definition in the paper is bogus.
    */
   BITSET_WORD *S;

   /* Widths of vectors */
   uint32_t *size;

   /* Mapping of rematerializable values to their definitions, or NULL for nodes
    * that are not materializable.
    */
   bi_instr **remat;

   /* Maximum register pressure allowed */
   unsigned k;

   /* Number of variables allocated */
   unsigned n_alloc;

   /* Information on blocks indexed in source order */
   struct spill_block *blocks;

   /* first FAU index for spilled registers */
   unsigned spill_base;

   /* Max index reserved for spilled indices */
   uint32_t spill_max;

   unsigned *entry_freq;
   struct candidate *entry_candidates;

   /* used to mark if a location has been stored to already. */
   BITSET_WORD *spill_map_store;

   /* Moves to and from memory so far */
   unsigned *nr_moves;

   /* Instruction that defines an SSA value. */
   bi_instr **ssa_defs;

   /* Block that defines an SSA value. */
   bi_block **ssa_def_blocks;

   /* architecture */
   unsigned arch;

   /* In cmp_dist, only prefer remats if their next_use is at least this
    * value.
    */
   dist_t cmp_dist_min_remat_dst;
   bool prefer_backed;
   bool spill_header_phi;

   /* Blocks in a loop, or NULL to store immediate phi sources at the start of
    * the program (PAN_G2_SPILL bit 13).
    */
   const BITSET_WORD *loop_blocks;

   /* Values to leave in memory in the loop around the block, or NULL, and whether everything
    * else live in that loop fits (PAN_G2_SPILL bit 15).
    */
   const struct loop_spills *loop;
};

struct loop_spills {
   BITSET_WORD *mem;
   bool fits;
};

static bool
stays_in_memory(const struct spill_ctx *ctx, unsigned node)
{
   return ctx->loop && BITSET_TEST(ctx->loop->mem, node);
}

static inline struct spill_block *
spill_block(struct spill_ctx *ctx, bi_block *block)
{
   return &ctx->blocks[block->index];
}

/* Calculate the register demand of a node. This should be rounded up to
 * a power-of-two to match the equivalent calculations in RA.
 */
static inline unsigned
node_size(struct spill_ctx *ctx, unsigned node)
{
   return ctx->size[node];
}

/*
 * Map a control flow edge to a block. Assumes no critical edges.
 */
static bi_block *
bi_edge_to_block(bi_block *pred, bi_block *succ)
{
   /* End of predecessor is unique if there's a single successor */
   if (bi_num_successors(pred) == 1)
      return pred;

   /* The predecessor has multiple successors, meaning this is not the only
    * edge leaving the predecessor. Therefore, it is the only edge entering
    * the successor (otherwise the edge would be critical), so the start of
    * the successor is unique.
    */
   assert(bi_num_predecessors(succ) == 1 && "critical edge detected");
   return succ;
}

/*
 * Get a cursor to insert along a control flow edge: either at the start of the
 * successor or the end of the predecessor. This relies on the control flow
 * graph having no critical edges.
 */
static bi_cursor
bi_along_edge(bi_block *pred, bi_block *succ)
{
   bi_block *to = bi_edge_to_block(pred, succ);

   if (to == pred)
      return bi_after_block_logical(pred);
   else
      return bi_before_block(succ);
}

static inline bool
bi_idx_is_memory(bi_index idx) {
   return idx.memory;
}

static bi_index
bi_index_as_mem(bi_index idx, struct spill_ctx *ctx)
{
   assert(idx.type == BI_INDEX_NORMAL);
   assert(!idx.memory);
   assert(idx.value <= ctx->n_alloc);

   idx.memory = true;
   idx.value = ctx->spill_base + idx.value;

   return idx;
}

static unsigned
chase_mem_index(bi_index ref, struct spill_ctx *ctx)
{
   return bi_idx_is_memory(ref) ? (ref.value - ctx->spill_base) : ref.value;
}

static bi_index
reconstruct_index(struct spill_ctx *ctx, unsigned node)
{
   bi_index r = bi_get_index(node);
   /* do we need to reconstruct the swizzle here? */
   return r;
}

static bool
only_const_sources(bi_instr *I)
{
   bool res = true;
   for (uint32_t s = 0; s < I->nr_srcs && res; ++s) {
      bi_index src = I->src[s];
      enum bi_index_type t = src.type;
      res &= t == BI_INDEX_CONSTANT || t == BI_INDEX_FAU;
   }
   return res;
}

static bool
can_remat(bi_instr *I, bool uniform_convert)
{
   switch (I->op) {
   case BI_OPCODE_S32_TO_F32:
   case BI_OPCODE_U32_TO_F32:
      return uniform_convert && I->src[0].type == BI_INDEX_FAU &&
             (I->src[0].value & BIR_FAU_UNIFORM) && !I->dest[0].memory &&
             I->dest[0].swizzle == BI_SWIZZLE_H01;
   case BI_OPCODE_IADD_IMM_I32:
   case BI_OPCODE_IADD_IMM_V2I16:
      return only_const_sources(I);
   case BI_OPCODE_LD_PKA_I8:
   case BI_OPCODE_LD_PKA_I16:
   case BI_OPCODE_LD_PKA_I24:
   case BI_OPCODE_LD_PKA_I32:
      /* TODO: Allow loads that write >1 reg. */
      return only_const_sources(I);
   case BI_OPCODE_MOV_I32:
      assert(!I->src[0].memory);
      assert(!I->dest[0].memory);
      assert(I->dest[0].type == BI_INDEX_NORMAL);
      enum bi_index_type t = I->src[0].type;
      return t == BI_INDEX_CONSTANT || t == BI_INDEX_FAU;
   default:
      return false;
   }
}

static bi_instr *
remat_to(bi_builder *b, bi_index dst, struct spill_ctx *ctx, unsigned node)
{
   assert(dst.type == BI_INDEX_NORMAL);
   assert(node < ctx->spill_max);
   bi_instr *I = ctx->remat[node];
   assert(can_remat(I, true));

   switch (I->op) {
   case BI_OPCODE_S32_TO_F32:
   case BI_OPCODE_U32_TO_F32: {
      bi_instr *J = I->op == BI_OPCODE_U32_TO_F32
                       ? bi_u32_to_f32_to(b, dst, I->src[0])
                       : bi_s32_to_f32_to(b, dst, I->src[0]);
      J->round = I->round;
      return J;
   }
   case BI_OPCODE_IADD_IMM_I32: {
      bi_instr *J = bi_iadd_imm_i32_to(b, dst, I->src[0], I->index);
      J->patch_imm_const_offset = I->patch_imm_const_offset;
      return J;
   }
   case BI_OPCODE_IADD_IMM_V2I16:
      return bi_iadd_imm_v2i16_to(b, dst, I->src[0], I->index);
   case BI_OPCODE_LD_PKA_I8:
      return bi_ld_pka_i8_to(b, dst, I->src[0], I->src[1]);
   case BI_OPCODE_LD_PKA_I16:
      return bi_ld_pka_i16_to(b, dst, I->src[0], I->src[1]);
   case BI_OPCODE_LD_PKA_I24:
      return bi_ld_pka_i24_to(b, dst, I->src[0], I->src[1]);
   case BI_OPCODE_LD_PKA_I32:
      return bi_ld_pka_i32_to(b, dst, I->src[0], I->src[1]);
   case BI_OPCODE_MOV_I32:
      assert(I->src[0].type == BI_INDEX_CONSTANT ||
             I->src[0].type == BI_INDEX_FAU);
      return bi_mov_i32_to(b, dst, I->src[0]);
   default:
      UNREACHABLE("invalid remat");
   }
}

/* This tries to return a cursor in the block in which 'node' is defined.
 * Returns the fallback position if the block that defines 'node' equals
 * 'current_block'.
 *
 * 'current_block' if called from:
 * - min_algorithm: ctx->block
 * - insert_coupling_code: current_block should be the block in which the spill
 *   is needed (i.e. not ctx->block, if ctx->block == succ, but the spill is
 *   required from pred). The reason for this is, if a value defined in succ
 *   needs to be spilled first along the backedge back to succ from pred, the
 *   spilled version can be undefined at the place of a later use.
 */
static bi_cursor
choose_spill_position(struct spill_ctx *ctx, unsigned node, bi_cursor fallback,
                      bi_block *current_block)
{
   bi_instr *producer = ctx->ssa_defs[node];
   bi_block *block = ctx->ssa_def_blocks[node];

   assert(producer);
   assert(block);

   if (current_block == block)
      return fallback;

   /* Don't insert spills in the middle of the PHI block. This breaks the
    * assumption that phis are together at the start of each block. */
   if (producer->op == BI_OPCODE_PHI) {
      return bi_after_block_logical(block);
   } else {
      return bi_after_instr(producer);
   }
}

static void
insert_spill(bi_builder *b, struct spill_ctx *ctx, unsigned node)
{
   assert(node < ctx->n_alloc);

   if (!ctx->remat[node] && !BITSET_TEST(ctx->spill_map_store, node)) {
      bi_index idx = reconstruct_index(ctx, node);
      bi_index mem = bi_index_as_mem(idx, ctx);

      bi_memmov_to(b, mem, idx);
      ++*ctx->nr_moves;

      /* We only need the extra registers reserved if we actually spilled
       * instead of just remat.
       */
      b->shader->has_spill_pcopy_reserved = true;

      BITSET_SET(ctx->spill_map_store, node);
   }
}

static void
insert_reload(struct spill_ctx *ctx, bi_block *block, bi_cursor cursor,
              unsigned node)
{
   assert(node < ctx->n_alloc);

   bi_builder b = bi_init_builder(ctx->shader, cursor);
   bi_index idx = reconstruct_index(ctx, node);

   /* Reloading breaks SSA, but we're leaving SSA anyway */
   if (ctx->remat[node]) {
      remat_to(&b, idx, ctx, node);
   } else {
      bi_memmov_to(&b, idx, bi_index_as_mem(idx, ctx));
      ++*ctx->nr_moves;
   }
}

/* Insert into the register file */
static void
insert_W(struct spill_ctx *ctx, unsigned v)
{
   assert(v < ctx->n_alloc);
   assert(!BITSET_TEST(ctx->W, v));

   BITSET_SET(ctx->W, v);
   ctx->nW += node_size(ctx, v);
}

/* Remove from the register file */
static void
remove_W(struct spill_ctx *ctx, unsigned v)
{
   assert(v < ctx->n_alloc);
   assert(BITSET_TEST(ctx->W, v));

   BITSET_CLEAR(ctx->W, v);
   ctx->nW -= node_size(ctx, v);
}

static void
remove_W_if_present(struct spill_ctx *ctx, unsigned v)
{
   assert(v < ctx->n_alloc);

   if (BITSET_TEST(ctx->W, v))
      remove_W(ctx, v);
}

#define bi_worklist_init(ctx, w)        u_worklist_init(w, ctx->num_blocks, ctx)
#define bi_worklist_push_head(w, block) u_worklist_push_head(w, block, index)
#define bi_worklist_push_tail(w, block) u_worklist_push_tail(w, block, index)
#define bi_worklist_peek_head(w)        u_worklist_peek_head(w, bi_block, index)
#define bi_worklist_pop_head(w)         u_worklist_pop_head(w, bi_block, index)
#define bi_worklist_peek_tail(w)        u_worklist_peek_tail(w, bi_block, index)
#define bi_worklist_pop_tail(w)         u_worklist_pop_tail(w, bi_block, index)

struct candidate {
   unsigned node;
   dist_t dist;
};

static int
cmp_dist(const void *left_, const void *right_, void *ctx_)
{
   struct spill_ctx *ctx = ctx_;
   const struct candidate *left = left_;
   const struct candidate *right = right_;
   unsigned ldist = left->dist;
   unsigned rdist = right->dist;
   unsigned min_remat_dst = ctx->cmp_dist_min_remat_dst;
   /* We assume that rematerializing - even before every instruction - is
    * cheaper than spilling. As long as one of the nodes is rematerializable
    * (with distance > 0), we choose it over spilling. Within a class of nodes
    * (rematerializable or not), compare by next-use-distance.
    */
   assert(left->node < ctx->n_alloc);
   assert(right->node < ctx->n_alloc);
   bool remat_left = ctx->remat[left->node] != NULL && ldist > min_remat_dst;
   bool remat_right = ctx->remat[right->node] != NULL && rdist > min_remat_dst;

   if (remat_left != remat_right)
      return remat_left ? 1 : -1;
   else
      return (ldist > rdist) - (ldist < rdist);
}

/* Where to store an immediate, uniform or rematerialized source of a spilled
 * phi. The start of the program always has a free register, but then threads
 * that never reach the phi write their stack too, for example to initialize
 * the variables of a loop they skip. The end of the predecessor runs on the way
 * to the phi only. Stay at the start if the predecessor is in a loop, which
 * would repeat the store, or has no register left. A preloaded register only
 * holds its value there.
 */
static bi_cursor
phi_const_store_position(struct spill_ctx *ctx, bi_block *pred, bi_index src)
{
   struct spill_block *sp = spill_block(ctx, pred);
   unsigned pressure = 1;

   if (!ctx->loop_blocks || src.type == BI_INDEX_REGISTER ||
       BITSET_TEST(ctx->loop_blocks, pred->index) || bi_num_successors(pred) != 1)
      return bi_before_function(ctx->shader);

   for (unsigned i = 0; i < sp->nW_exit; ++i)
      pressure += node_size(ctx, sp->W_exit[i]);

   return pressure <= ctx->k ? bi_after_block_logical(pred)
                             : bi_before_function(ctx->shader);
}

/*
 * Insert coupling code on block boundaries. This must ensure:
 *
 *    - anything live-in we expect to have spilled is spilled
 *    - anything live-in we expect to have filled is filled
 *    - phi sources are spilled if the destination is spilled
 *    - phi sources are filled if the destination is not spilled
 *
 * The latter two requirements ensure correct pressure calculations for phis.
 *
 * S and W of the context are empty before and after this. They have what is at hand at the end of
 * the predecessor, and for a while what the phis define.
 */
static ATTRIBUTE_NOINLINE void
insert_coupling_code(struct spill_ctx *ctx, bi_block *pred, bi_block *succ)
{
   struct spill_block *sp = spill_block(ctx, pred);
   struct spill_block *ss = spill_block(ctx, succ);

   for (unsigned i = 0; i < sp->nS_exit; ++i)
      BITSET_SET(ctx->S, sp->S_exit[i]);
   for (unsigned i = 0; i < sp->nW_exit; ++i)
      BITSET_SET(ctx->W, sp->W_exit[i]);

   bi_foreach_phi_in_block(succ, I) {
      if (!bi_idx_is_memory(I->dest[0]))
         continue;

      unsigned s = bi_predecessor_index(succ, pred);
      bi_builder b = bi_init_builder(
         ctx->shader, phi_const_store_position(ctx, pred, I->src[s]));

      /* Copy immediate/uniform phi sources to memory variables at the start of
       * the program, where pressure is zero and hence the copy is legal, or
       * where phi_const_store_position() found a register for it.
       */
      if (I->src[s].type != BI_INDEX_NORMAL) {
         assert(I->src[s].type == BI_INDEX_CONSTANT ||
                I->src[s].type == BI_INDEX_REGISTER ||
                I->src[s].type == BI_INDEX_FAU);

         bi_index mem = bi_temp(ctx->shader);
         mem.memory = true;

         bi_index gpr = bi_temp(ctx->shader);

         assert(gpr.type == BI_INDEX_NORMAL);
         if (ctx->arch >= 9 && I->src[s].type == BI_INDEX_CONSTANT) {
            /* MOV of immediate needs lowering on Valhall */
            bi_index zero = bi_fau(BIR_FAU_IMMEDIATE | 0, false);
            bi_iadd_imm_i32_to(&b, gpr, zero, I->src[s].value);
         } else
            bi_mov_i32_to(&b, gpr, I->src[s]);

         bi_memmov_to(&b, mem, gpr);
         ++*ctx->nr_moves;
         I->src[s] = mem;
         continue;
      }

      if (!BITSET_TEST(ctx->S, I->src[s].value)) {
         bi_cursor c = choose_spill_position(
            ctx, I->src[s].value, bi_after_block_logical(pred), pred);
         bi_builder b = bi_init_builder(ctx->shader, c);

         insert_spill(&b, ctx, I->src[s].value);
      }

      if (ctx->remat[I->src[s].value]) {
         unsigned node = I->src[s].value;
         bi_index idx = reconstruct_index(ctx, node);
         bi_index tmp = bi_temp(ctx->shader);

         remat_to(&b, tmp, ctx, node);
         bi_memmov_to(&b, bi_index_as_mem(idx, ctx), tmp);
         ++*ctx->nr_moves;
      }

      /* Use the spilled version */
      I->src[s] = bi_index_as_mem(I->src[s], ctx);
   }

   /* We handle spilling phi destinations separately */
   bi_foreach_phi_in_block(succ, phi)
      BITSET_SET(ctx->S, chase_mem_index(phi->dest[0], ctx));

   /* Anything assumed to be spilled at the start of succ must be spilled along
    * all edges.
    */
   for (unsigned i = 0; i < ss->nS_entry; ++i) {
      unsigned v = ss->S_entry[i];

      if (BITSET_TEST(ctx->S, v))
         continue;

      bi_cursor c = choose_spill_position(ctx, v, bi_along_edge(pred, succ),
                                          bi_edge_to_block(pred, succ));
      bi_builder b = bi_init_builder(ctx->shader, c);
      insert_spill(&b, ctx, v);
   }

   /* From here on S has the phis that stay in registers */
   for (unsigned i = 0; i < sp->nS_exit; ++i)
      BITSET_CLEAR(ctx->S, sp->S_exit[i]);
   bi_foreach_phi_in_block(succ, phi) {
      if (bi_idx_is_memory(phi->dest[0]))
         BITSET_CLEAR(ctx->S, chase_mem_index(phi->dest[0], ctx));
      else
         BITSET_SET(ctx->S, phi->dest[0].value);
   }

   /* Variables in W at the start of succ must be defined along the edge. */
   for (unsigned i = 0; i < ss->nW_entry; ++i) {
      unsigned node = ss->W_entry[i];

      /* Variables live at the end of the predecessor are live along the edge, and phis are defined
       * along it */
      if (BITSET_TEST(ctx->W, node) || BITSET_TEST(ctx->S, node))
         continue;

      /* Otherwise, inserting a reload defines the variable along the edge */
      bi_block *reload_block = bi_edge_to_block(pred, succ);
      insert_reload(ctx, reload_block, bi_along_edge(pred, succ), node);
   }

   bi_foreach_phi_in_block(succ, I) {
      if (bi_idx_is_memory(I->dest[0]))
         continue;

      BITSET_CLEAR(ctx->S, I->dest[0].value);

      unsigned s = bi_predecessor_index(succ, pred);

      /* Treat immediate/uniform phi sources as registers for pressure
       * accounting and phi lowering purposes. Parallel copy lowering can handle
       * a copy from a immediate/uniform to a register, but not from an
       * immediate/uniform directly to memory.
       */
      if (I->src[s].type != BI_INDEX_NORMAL && !I->src[s].memory) {
         assert(I->src[s].type == BI_INDEX_CONSTANT ||
                I->src[s].type == BI_INDEX_REGISTER ||
                I->src[s].type == BI_INDEX_FAU
            );

         continue;
      }

      /* Fill the phi source in the predecessor */
      if (!BITSET_TEST(ctx->W, I->src[s].value)) {
         bi_block *reload_block = bi_edge_to_block(pred, succ);
         insert_reload(ctx, reload_block, bi_along_edge(pred, succ),
                       I->src[s].value);
      }

      /* Leave as-is for the GPR version */
      assert(!bi_idx_is_memory(I->src[s]));
   }

   for (unsigned i = 0; i < sp->nW_exit; ++i)
      BITSET_CLEAR(ctx->W, sp->W_exit[i]);
}

/*
 * Produce an array of next-use IPs relative to the start of the block. This is
 * an array of dist_t scalars, representing the next-use IP of each SSA dest
 * (right-to-left) and SSA source (left-to-right) of each instruction in the
 * block (bottom-to-top). Its size equals the # of SSA sources in the block.
 */
static ATTRIBUTE_NOINLINE void
calculate_local_next_use(struct spill_ctx *ctx, struct util_dynarray *out)
{
   struct spill_block *sb = spill_block(ctx, ctx->block);
   unsigned ip = sb->cycles;

   *out = UTIL_DYNARRAY_INIT;

   dist_t *next = ctx->local_next_uses;

   foreach_next_use(&sb->next_use_out, i, dist) {
      assert(i < ctx->spill_max);
      next[i] = dist_sum(ip, dist);
   }

   bi_foreach_instr_in_block_rev(ctx->block, I) {
      ip -= instr_cycles(I);

      if (I->op != BI_OPCODE_PHI) {
         bi_foreach_ssa_dest_rev(I, d) {
            unsigned v = I->dest[d].value;
            assert(v < ctx->spill_max);
            dist_t next_dist = next[v];
            util_dynarray_append(out, next_dist);
         }

         bi_foreach_ssa_src(I, s) {
            unsigned v = I->src[s].value;
            assert(v < ctx->spill_max);
            dist_t next_dist = next[v];
            util_dynarray_append(out, next_dist);
            assert((next_dist == DIST_INFINITY) == I->src[s].kill_ssa);
            next[v] = ip;
         }
      }
   }

   assert(ip == 0 && "cycle counting is consistent");

   foreach_next_use(&sb->next_use_out, i, dist)
      next[i] = DIST_INFINITY;

   bi_foreach_instr_in_block(ctx->block, I) {
      if (I->op != BI_OPCODE_PHI) {
         bi_foreach_ssa_src(I, s)
            next[I->src[s].value] = DIST_INFINITY;
      }
   }
}

/*
 * Let I_B be the set of live-in variables plus the set of variables defined
 * by phis. Then W_entry will contain variables
 * - I_B & <variables used in the loop>
 * - I_B & <variables live-through the loop> (if there is space left)
 */
static ATTRIBUTE_NOINLINE void
compute_w_entry_loop_header(struct spill_ctx *ctx)
{
   bi_block *block = ctx->block;
   struct spill_block *sb = spill_block(ctx, block);

   const uint32_t flags_len = ctx->n_alloc;
   bool *flag_mem = calloc(2 * flags_len, sizeof(bool));
   bool *alive = flag_mem;
   bool *used_in_loop = flag_mem + flags_len;

   /* alive := live-in + defined by phis */
   uint32_t i = 0;
   BITSET_FOREACH_SET(i, ctx->block->ssa_live_in, ctx->n_alloc) {
      alive[i] = true;
   }
   bi_foreach_phi_in_block(ctx->block, phi)
   {
      alive[phi->dest[0].value] = true;
   }

   /* Start with candidates := { v : v ∈ alive and used_in_loop(v) }. */
   struct candidate *candidates = ctx->entry_candidates;
   uint32_t n_ca = 0;

   uint32_t max_loop_pressure = 0;
   BITSET_WORD *loop_block = BITSET_RZALLOC(NULL, ctx->shader->num_blocks);
   bi_find_loop_blocks(ctx->shader, ctx->block, loop_block);

   bi_foreach_block(ctx->shader, block) {
      if (BITSET_TEST(loop_block, block->index)) {
         bi_foreach_instr_in_block(block, I) {
            max_loop_pressure = MAX2(max_loop_pressure, block->ssa_max_live);

            bi_foreach_src(I, s) {
               const uint32_t v = I->src[s].value;
               const bool is_reg = I->src[s].type == BI_INDEX_NORMAL;

               /* Only add live register values, and only add them once. */
               if (!is_reg || !alive[v] || used_in_loop[v] || stays_in_memory(ctx, v))
                  continue;

               const dist_t d = search_next_uses(&sb->next_use_in, v);
               candidates[n_ca++] = (struct candidate){.node = v, .dist = d};
               used_in_loop[v] = true;
            }
         }
      }
   }

   ralloc_free(loop_block);

   /* Sort by next-use distance. */
   util_qsort_r(candidates, n_ca, sizeof(struct candidate), cmp_dist, ctx);

   const uint32_t n_ca_loop = n_ca;

   /* Find live-through values in case we want to add any. */
   if (n_ca < ctx->k) {
      for (i = 0; i < ctx->n_alloc; ++i) {
         const bool live_through = alive[i] && !used_in_loop[i] && !stays_in_memory(ctx, i);
         if (live_through) {
            const dist_t d = search_next_uses(&sb->next_use_in, i);
            candidates[n_ca++] = (struct candidate){.node = i, .dist = d};
         }
      }
   }
   const uint32_t n_lt = n_ca - n_ca_loop;

   /* Sort live-through variables by next-use distance. */
   util_qsort_r(candidates + n_ca_loop, n_lt, sizeof(struct candidate),
                cmp_dist, ctx);

   assert(max_loop_pressure >= n_lt);
   /* If the pressure caused by vars inside the loop t is < k, we have space
    * for more variables to put in W_entry. */
   const uint32_t t = max_loop_pressure - n_lt;
   const bool all_fit = ctx->loop && ctx->loop->fits; /* See choose_loop_spills() */
   if (!all_fit)
      n_ca = t < ctx->k ? CLAMP(n_ca_loop + (ctx->k - t), 0, n_ca) : n_ca_loop;

   /* Take as much as we can. */
   for (unsigned i = 0; i < n_ca; ++i) {
      unsigned node = candidates[i].node;
      unsigned comps = node_size(ctx, node);

      if ((ctx->nW + comps) <= ctx->k) {
         insert_W(ctx, node);
         sb->W_entry[sb->nW_entry++] = node;
      }
   }

   assert(ctx->nW <= ctx->k && "invariant");

   free(flag_mem);
}

/*
 * The W_entry will contain variables that are W_exit in
 * - all predecessors
 * - some predecessors, sorted by next-use distance
 */
static ATTRIBUTE_NOINLINE void
compute_w_entry_usual(struct spill_ctx *ctx)
{
   bi_block *block = ctx->block;
   struct spill_block *sb = spill_block(ctx, block);

   unsigned *freq = ctx->entry_freq;

   /* Record what's written at the end of each predecessor */
   bi_foreach_predecessor(ctx->block, P) {
      struct spill_block *sp = spill_block(ctx, *P);

      for (unsigned i = 0; i < sp->nW_exit; ++i) {
         unsigned v = sp->W_exit[i];
         freq[v]++;
      }
   }

   struct candidate *candidates = ctx->entry_candidates;
   unsigned j = 0;

   /* Variables that are in all predecessors are assumed in W_entry. Phis and
    * variables in some predecessors are scored by next-use.
    */
   foreach_next_use(&sb->next_use_in, i, dist) {
      if (freq[i] == bi_num_predecessors(ctx->block)) {
         insert_W(ctx, i);
      } else if (freq[i] && !stays_in_memory(ctx, i)) {
         candidates[j++] = (struct candidate){.node = i, .dist = dist};
      }
   }

   bi_foreach_phi_in_block(ctx->block, I) {
      bool all_found = !stays_in_memory(ctx, I->dest[0].value);

      bi_foreach_predecessor(ctx->block, pred) {
         struct spill_block *sp = spill_block(ctx, *pred);
         bool found = false;

         bi_index src = I->src[bi_predecessor_index(ctx->block, *pred)];
         if (src.type != BI_INDEX_NORMAL)
            continue;

         unsigned v = src.value;
         for (unsigned i = 0; i < sp->nW_exit; ++i) {
            if (sp->W_exit[i] == v) {
               found = true;
               break;
            }
         }

         all_found &= found;
      }

      /* Heuristic: if any phi source is spilled, spill the whole phi. This is
       * suboptimal, but it massively reduces pointless fill/spill chains with
       * massive phi webs. In a loop where choose_loop_spills() found what to
       * spill, the phi has a register, and only that source is filled.
       */
      if (!all_found && !(ctx->loop && ctx->loop->fits && !stays_in_memory(ctx, I->dest[0].value)))
         continue;

      candidates[j++] = (struct candidate){
         .node = I->dest[0].value,
         .dist = search_next_uses(&sb->next_use_in, I->dest[0].value),
      };
   }

   /* Sort by next-use distance */
   util_qsort_r(candidates, j, sizeof(struct candidate), cmp_dist, ctx);

   /* Take as much as we can */
   for (unsigned i = 0; i < j; ++i) {
      unsigned node = candidates[i].node;
      unsigned comps = node_size(ctx, node);

      if ((ctx->nW + comps) <= ctx->k) {
         insert_W(ctx, node);
         sb->W_entry[sb->nW_entry++] = node;
      }
   }

   assert(ctx->nW <= ctx->k && "invariant");

   bi_foreach_predecessor(block, pred) {
      struct spill_block *sp = spill_block(ctx, *pred);
      for (unsigned i = 0; i < sp->nW_exit; ++i)
         freq[sp->W_exit[i]] = 0;
   }
}

/*
 * Compute W_entry for a block. Section 4.2 in the paper.
 */
static ATTRIBUTE_NOINLINE void
compute_w_entry(struct spill_ctx *ctx)
{
   bi_block *block = ctx->block;

   /* Nothing to do for start blocks */
   if (bi_num_predecessors(block) == 0)
      return;

   /* Loop headers have a different heuristic */
   if (block->loop_header) {
      compute_w_entry_loop_header(ctx);
   } else {
      compute_w_entry_usual(ctx);
   }
}

/*
 * We initialize S with the union of S at the exit of (forward edge)
 * predecessors and the complement of W, intersected with the live-in set. The
 * former propagates S forward. The latter ensures we spill along the edge when
 * a live value is not selected for the entry W.
 */
static ATTRIBUTE_NOINLINE void
compute_s_entry(struct spill_ctx *ctx)
{
   unsigned v;

   bi_foreach_predecessor(ctx->block, pred) {
      struct spill_block *sp = spill_block(ctx, *pred);

      for (unsigned i = 0; i < sp->nS_exit; ++i) {
         v = sp->S_exit[i];

         if (BITSET_TEST(ctx->block->ssa_live_in, v))
            BITSET_SET(ctx->S, v);
      }
   }

   BITSET_FOREACH_SET(v, ctx->block->ssa_live_in, ctx->n_alloc) {
      if (!BITSET_TEST(ctx->W, v))
         BITSET_SET(ctx->S, v);
   }

   /* Copy ctx->S to S_entry for later look-ups with coupling code */
   struct spill_block *sb = spill_block(ctx, ctx->block);
   unsigned nS = __bitset_count(ctx->S, BITSET_WORDS(ctx->n_alloc));
   sb->S_entry = ralloc_array(ctx->memctx, unsigned, nS);

   int i;
   BITSET_FOREACH_SET(i, ctx->S, ctx->n_alloc)
      sb->S_entry[sb->nS_entry++] = i;

   assert(sb->nS_entry == nS);
}

static ATTRIBUTE_NOINLINE void
global_next_use_distances(bi_context *ctx, struct bi_pool *pool,
                          struct spill_block *blocks)
{
   u_worklist worklist;
   u_worklist_init(&worklist, ctx->num_blocks, NULL);

   bi_foreach_block(ctx, block) {
      struct spill_block *sb = &blocks[block->index];

      init_next_uses(&sb->next_use_in, pool);
      init_next_uses(&sb->next_use_out, pool);

      bi_foreach_instr_in_block(block, I) {
         sb->cycles += instr_cycles(I);
      }

      bi_worklist_push_head(&worklist, block);
   }

   /* Definitions that have been seen */
   BITSET_WORD *defined =
      malloc(BITSET_WORDS(ctx->ssa_alloc) * sizeof(BITSET_WORD));

   struct next_uses dists;
   init_next_uses(&dists, pool);

   /* Iterate the work list in reverse order since liveness is backwards */
   while (!u_worklist_is_empty(&worklist)) {
      bi_block *blk = bi_worklist_pop_head(&worklist);
      struct spill_block *sb = &blocks[blk->index];

      /* Definitions that have been seen */
      memset(defined, 0, BITSET_WORDS(ctx->ssa_alloc) * sizeof(BITSET_WORD));

      /* Initialize all distances to infinity */
      clear_next_uses(&dists);

      uint32_t cycle = 0;

      /* Calculate dists. Phis are handled separately. */
      bi_foreach_instr_in_block(blk, I) {
         if (I->op == BI_OPCODE_PHI) {
            cycle++;
            continue;
         }

         /* Record first use before def. Phi sources are handled
          * above, because they logically happen in the
          * predecessor.
          */
         bi_foreach_ssa_src(I, s) {
            if (BITSET_TEST(defined, I->src[s].value))
               continue;
            if (search_next_uses(&dists, I->src[s].value) < DIST_INFINITY)
               continue;

            assert(I->src[s].value < ctx->ssa_alloc);
            set_next_use(&dists, I->src[s].value, cycle);
         }

         /* Record defs */
         bi_foreach_ssa_dest(I, d) {
            assert(I->dest[d].value < ctx->ssa_alloc);
            BITSET_SET(defined, I->dest[d].value);
         }

         cycle += instr_cycles(I);
      }

      /* Apply transfer function to get our entry state. */
      foreach_next_use(&sb->next_use_out, node, dist) {
         set_next_use(&sb->next_use_in, node, dist_sum(dist, sb->cycles));
      }

      foreach_next_use(&dists, node, dist) {
         set_next_use(&sb->next_use_in, node, dist);
      }

      int i;
      BITSET_FOREACH_SET(i, defined, ctx->ssa_alloc) {
         set_next_use(&sb->next_use_in, i, DIST_INFINITY);
      }

      /* Propagate the live in of the successor (blk) to the live out of
       * predecessors.
       *
       * Phi nodes are logically on the control flow edge and act in parallel.
       * To handle when propagating, we kill writes from phis and make live the
       * corresponding sources.
       */
      bi_foreach_predecessor(blk, pred) {
         struct spill_block *sp = &blocks[(*pred)->index];
         copy_next_uses(&dists, &sb->next_use_in);

         /* Kill write */
         bi_foreach_phi_in_block(blk, I) {
            assert(I->dest[0].type == BI_INDEX_NORMAL);
            set_next_use(&dists, I->dest[0].value, DIST_INFINITY);
         }

         /* Make live the corresponding source */
         bi_foreach_phi_in_block(blk, I) {
            bi_index operand = I->src[bi_predecessor_index(blk, *pred)];
            if (operand.type == BI_INDEX_NORMAL)
               set_next_use(&dists, operand.value, 0);
         }

         /* Join by taking minimum */
         if (minimum_next_uses(&sp->next_use_out, &dists))
            bi_worklist_push_tail(&worklist, *pred);
      }
   }

   free(defined);
   u_worklist_fini(&worklist);
   destroy_next_uses(&dists);
}

static ATTRIBUTE_NOINLINE void
validate_next_use_info(UNUSED bi_context *ctx,
                       UNUSED struct spill_block *blocks)
{
#ifndef NDEBUG
   int i;

   bi_foreach_block(ctx, blk) {
      struct spill_block *sb = &blocks[blk->index];

      /* Invariant: next-use distance is finite iff the node is live */
      BITSET_FOREACH_SET(i, blk->ssa_live_in, ctx->ssa_alloc)
         assert(search_next_uses(&sb->next_use_in, i) < DIST_INFINITY);

      BITSET_FOREACH_SET(i, blk->ssa_live_out, ctx->ssa_alloc)
         assert(search_next_uses(&sb->next_use_out, i) < DIST_INFINITY);

      foreach_next_use(&sb->next_use_in, i, _)
         assert(BITSET_TEST(blk->ssa_live_in, i));

      foreach_next_use(&sb->next_use_out, i, _)
         assert(BITSET_TEST(blk->ssa_live_out, i));
   }
#endif
}

static bool
g2_spill_header_phi(struct spill_ctx *ctx, unsigned v)
{
   if (!ctx->spill_header_phi || node_size(ctx, v) != 1 ||
       ctx->ssa_def_blocks[v] != ctx->block ||
       ctx->ssa_defs[v]->op != BI_OPCODE_PHI ||
       BITSET_TEST(ctx->spill_map_store, v))
      return false;

   struct spill_block *sb = spill_block(ctx, ctx->block);
   dist_t first = search_next_uses(&sb->next_use_in, v);
   if (first <= ctx->ip || first == DIST_INFINITY)
      return false;

   bi_foreach_predecessor(ctx->block, pred) {
      if (bi_num_successors(*pred) != 1)
         return false;
   }

   for (unsigned i = 0; i < sb->nW_entry; ++i) {
      if (sb->W_entry[i] != v)
         continue;

      bi_instr *phi = ctx->ssa_defs[v];
      phi->dest[0] = bi_index_as_mem(phi->dest[0], ctx);
      sb->W_entry[i] = sb->W_entry[--sb->nW_entry];
      BITSET_SET(ctx->spill_map_store, v);
      return true;
   }

   return false;
}

/*
 * Limit the register file W to maximum size m by evicting registers.
 */
static ATTRIBUTE_NOINLINE void
limit(struct spill_ctx *ctx, bi_instr *I, unsigned m)
{
   /* Nothing to do if we're already below the limit */
   if (ctx->nW <= m)
      return;

   /* Gather candidates for eviction. Note that next_uses gives IPs whereas
    * cmp_dist expects relative distances. This requires us to subtract ctx->ip
    * to ensure that cmp_dist works properly. Even though logically it shouldn't
    * affect the sorted order, practically this matters for correctness with
    * rematerialization. See the dist=0 test in cmp_dist.
    */
   struct candidate *candidates = alloca(ctx->nW * sizeof(struct candidate));
   unsigned j = 0;

   int i;
   BITSET_FOREACH_SET(i, ctx->W, ctx->n_alloc) {
      assert(j < ctx->nW);

      dist_t next_use = ctx->next_uses[i];
      if (next_use < DIST_INFINITY && next_use >= ctx->ip)
         next_use -= ctx->ip;
      else
         next_use = DIST_INFINITY;
      if (ctx->prefer_backed && next_use && next_use < DIST_INFINITY - 128 &&
          !ctx->remat[i] && BITSET_TEST(ctx->S, i))
         next_use += 128;

      /* What the loop keeps in memory goes first once this block is done with it */
      if (next_use < DIST_INFINITY && stays_in_memory(ctx, i) &&
          ctx->next_uses[i] >= spill_block(ctx, ctx->block)->cycles)
         next_use = DIST_INFINITY - 1;

      candidates[j++] = (struct candidate){
         .node = i,
         .dist = next_use,
      };
   }

   dist_t dst_next_use = ctx->ip;
   bi_foreach_ssa_dest(I, d) {
      uint32_t dest = I->dest[d].value;
      dst_next_use = MAX2(ctx->next_uses[dest], dst_next_use);
   }

   /* Sort by next-use distance */
   ctx->cmp_dist_min_remat_dst = dst_next_use - ctx->ip;
   util_qsort_r(candidates, j, sizeof(struct candidate), cmp_dist, ctx);

   /* Restore default for everything else. */
   ctx->cmp_dist_min_remat_dst = 0;

   /* Evict what doesn't fit */
   unsigned new_weight = 0;

   for (i = 0; i < j; ++i) {
      unsigned v = candidates[i].node;
      unsigned comps = node_size(ctx, v);

      if ((new_weight + comps) <= m) {
         new_weight += comps;
      } else {
         /* Insert a spill if we haven't spilled before and there is
          * another use
          */
         if (!BITSET_TEST(ctx->S, v) && candidates[i].dist < DIST_INFINITY) {
            if (!g2_spill_header_phi(ctx, v)) {
               bi_cursor c =
                  choose_spill_position(ctx, v, bi_before_instr(I), ctx->block);
               bi_builder b = bi_init_builder(ctx->shader, c);
               insert_spill(&b, ctx, v);
            }
            BITSET_SET(ctx->S, v);
         }

         remove_W(ctx, v);

         /* We keep going in case we can pack in a scalar */
      }
   }
}


/*
 * validation code for next_ip info
 */
static void
validate_next_ip(struct spill_ctx *ctx, struct util_dynarray *local_next_ip)
{
#ifndef NDEBUG
   dist_t *next_ips = util_dynarray_element(local_next_ip, dist_t, 0);
   unsigned next_use_cursor =
      util_dynarray_num_elements(local_next_ip, dist_t);

   bi_foreach_instr_in_block(ctx->block, I) {
      if (I->op == BI_OPCODE_PHI)
         continue;
      bi_foreach_ssa_src_rev(I, s) {
         assert(next_use_cursor >= 1);

         unsigned next_ip = next_ips[--next_use_cursor];
         assert((next_ip == DIST_INFINITY) == I->src[s].kill_ssa);
      }
      bi_foreach_ssa_dest(I, d) {
         assert(next_use_cursor >= 1);
         unsigned next_ip = next_ips[--next_use_cursor];
         (void)next_ip;
      }
   }
   assert(next_use_cursor == 0 && "exactly sized");
#endif
}

/*
 * Insert spills/fills for a single basic block, following Belady's algorithm.
 * Corresponds to minAlgorithm from the paper.
 */
static ATTRIBUTE_NOINLINE void
min_algorithm(struct spill_ctx *ctx)
{
   struct spill_block *sblock = spill_block(ctx, ctx->block);
   struct util_dynarray local_next_ip;
   calculate_local_next_use(ctx, &local_next_ip);

   validate_next_ip(ctx, &local_next_ip);

   /* next_uses gives the distance from the start of the block, so prepopulate
    * with next_use_in.
    */
   foreach_next_use(&sblock->next_use_in, key, dist) {
      assert(key < ctx->n_alloc);
      ctx->next_uses[key] = dist;
   }

   dist_t *next_ips = util_dynarray_element(&local_next_ip, dist_t, 0);
   unsigned next_use_cursor =
      util_dynarray_num_elements(&local_next_ip, dist_t);

   /* Iterate each instruction in forward order */
   bi_foreach_instr_in_block(ctx->block, I) {
      assert(ctx->nW <= ctx->k && "invariant");

      /* Debug to check against our RA demand calculations */
      if (0) {
         printf("%u: ", ctx->nW);
         bi_print_instr(I, stdout);
      }

      /* Phis are special since they happen along the edge. When we initialized
       * W and S, we implicitly chose which phis are spilled. So, here we just
       * need to rewrite the phis to write into memory.
       *
       * Phi sources are handled later.
       */
      if (I->op == BI_OPCODE_PHI) {
         if (!BITSET_TEST(ctx->W, I->dest[0].value)) {
            I->dest[0] = bi_index_as_mem(I->dest[0], ctx);
         }

         ctx->ip += instr_cycles(I);
         continue;
      }

      /* Any source that is not in W needs to be reloaded. Gather the set R of
       * such values.
       */
      unsigned R[BI_MAX_SRCS];
      unsigned nR = 0;

      bi_foreach_ssa_src(I, s) {
         unsigned node = I->src[s].value;
         if (BITSET_TEST(ctx->W, node))
            continue;

         /* Mark this variable as needing a reload. */
         assert(node < ctx->n_alloc);
         assert(BITSET_TEST(ctx->S, node) && "must have been spilled");
         assert(nR < ARRAY_SIZE(R) && "maximum source count");
         R[nR++] = node;

         /* The inserted reload will add the value to the register file. */
         insert_W(ctx, node);
      }

      /* Limit W to make space for the sources we just added */
      limit(ctx, I, ctx->k);

      /* Update next-use distances for this instruction. Unlike the paper, we
       * prune dead values from W as we go. This doesn't affect correctness, but
       * it speeds up limit() on average.
       */
      bi_foreach_ssa_src_rev(I, s) {
         assert(next_use_cursor >= 1);

         unsigned next_ip = next_ips[--next_use_cursor];
         assert((next_ip == DIST_INFINITY) == I->src[s].kill_ssa);

         if (next_ip == DIST_INFINITY)
            remove_W_if_present(ctx, I->src[s].value);
         else
            ctx->next_uses[I->src[s].value] = next_ip;
      }

      bi_foreach_ssa_dest(I, d) {
         assert(next_use_cursor >= 1);
         unsigned next_ip = next_ips[--next_use_cursor];

         if (next_ip == DIST_INFINITY)
            remove_W_if_present(ctx, I->dest[d].value);
         else
            ctx->next_uses[I->dest[d].value] = next_ip;
      }

      /* Count how many registers we need for destinations. Because of
       * SSA form, destinations are unique.
       */
      unsigned dest_size = 0;
      bi_foreach_ssa_dest(I, d) {
         dest_size += node_size(ctx, I->dest[d].value);
      }

      /* Limit W to make space for the destinations. */
      limit(ctx, I, ctx->k - dest_size);

      /* Destinations are now in the register file */
      bi_foreach_ssa_dest(I, d) {
         insert_W(ctx, I->dest[d].value);
      }

      /* Add reloads for the sources in front of the instruction. We need to be
       * careful around exports, hoisting the reloads to before all exports.
       *
       * This is legal since all exports happen in parallel and all registers
       * are dead after the exports. The register file
       * must be big enough for everything exported, so it must be big enough
       * for all the reloaded values right before the parallel exports.
       */
      for (unsigned i = 0; i < nR; ++i) {
         insert_reload(ctx, ctx->block, bi_before_instr(I),
                       R[i]);
      }

      ctx->ip += instr_cycles(I);
   }

   assert(next_use_cursor == 0 && "exactly sized");

   int i;
   BITSET_FOREACH_SET(i, ctx->W, ctx->n_alloc)
      sblock->W_exit[sblock->nW_exit++] = i;

   unsigned nS = __bitset_count(ctx->S, BITSET_WORDS(ctx->n_alloc));
   sblock->S_exit = ralloc_array(ctx->memctx, unsigned, nS);

   BITSET_FOREACH_SET(i, ctx->S, ctx->n_alloc)
      sblock->S_exit[sblock->nS_exit++] = i;

   assert(nS == sblock->nS_exit);
   util_dynarray_fini(&local_next_ip);
}

void
bi_record_sizes(bi_context *ctx, uint32_t *sizes)
{
   memset(sizes, 0, ctx->ssa_alloc);

   bool progress = true;

   while (progress) {
      progress = false;

      bi_foreach_instr_global(ctx, I) {
         if (I->nr_dests == 0 || I->dest[0].type != BI_INDEX_NORMAL)
            continue;

         bi_foreach_ssa_dest(I, d) {
            const uint32_t old_size = sizes[I->dest[d].value];
            uint32_t new_size = old_size;

            switch (I->op) {
            case BI_OPCODE_PHI:
            case BI_OPCODE_MEMMOV:
               /* Output size determined by the inputs. */
               bi_foreach_src(I, s) {
                  switch (I->src[s].type) {
                  case BI_INDEX_NORMAL:
                     new_size = MAX2(new_size, sizes[I->src[s].value]);
                     break;
                  case BI_INDEX_CONSTANT:
                  case BI_INDEX_FAU:
                     new_size = 1;
                     break;
                  default:
                     UNREACHABLE("invalid index type for size calculation\n");
                  }
               }
               break;
            default:
               /* Output size independent of the inputs. */
               new_size = bi_count_write_registers(I, d);
               break;
            }

            /* Need to continue if there was a change or the dst is not yet
             * defined. */
            progress |= new_size == 0 || old_size != new_size;
            sizes[I->dest[d].value] = new_size;
         }
      }
   }
}

static void
record_ssa_defs(bi_context *ctx, bi_instr **defs, bi_block **blocks)
{
   bi_foreach_block(ctx, b) {
      bi_foreach_instr_in_block(b, I) {
         if (I->nr_dests > 0 && bi_is_ssa(I->dest[0])) {
            for (uint32_t vi = 0; vi < I->nr_dests; ++vi) {
               const uint32_t v = I->dest[vi].value;

               if (defs[v] != NULL || blocks[v] != NULL) {
                  bi_print_instr(I, stderr);
                  fprintf(stderr, "before\n");
                  bi_print_instr(defs[v], stderr);
               }
               assert(defs[v] == NULL && "violating SSA");
               assert(blocks[v] == NULL && "violating SSA");
               defs[v] = I;
               blocks[v] = b;
            }
         }
      }
   }
}

/*
 * PAN_G2_SPILL bit 15: choose what a loop keeps in memory.
 *
 * With more values live in a loop than there are registers, min_algorithm() evicts by the distance
 * to the next use, and in a loop every value has a next use. When a few registers too many are
 * live, it moves most of the values in and out on every iteration. Instead, choose values that are
 * expensive to keep and cheap to have in memory all through the loop until the rest fits: first the
 * ones only needed after the loop, then the ones with few reads. A value that changes in the loop
 * is a web of phis, which stays in memory as a whole.
 */
struct loop_web {
   uint32_t root;
   unsigned size;
   bool spilled; /* Already without a register in front of the loop */
   dist_t next_use;
   double cost;
   BITSET_WORD *freed; /* Points where a register is free if the web is in memory */
};

static uint32_t
web_root(uint32_t *parent, uint32_t v)
{
   while (parent[v] != v) {
      parent[v] = parent[parent[v]];
      v = parent[v];
   }
   return v;
}

/* Chance to reach each block from the start of the program, if branches are even */
static double *
block_frequencies(void *memctx, bi_context *ctx)
{
   double *freq = rzalloc_array(memctx, double, ctx->num_blocks);

   for (unsigned pass = 0; pass < 32; ++pass) {
      bi_foreach_block(ctx, block) {
         double f = bi_num_predecessors(block) ? 0 : 1;
         bi_foreach_predecessor(block, pred)
            f += freq[(*pred)->index] / bi_num_successors(*pred);
         freq[block->index] = f;
      }
   }
   return freq;
}

static void
take_web(const struct loop_web *webs, unsigned w, BITSET_WORD *taken, unsigned *pressure,
         unsigned nr_points)
{
   unsigned p;

   BITSET_SET(taken, w);
   BITSET_FOREACH_SET(p, webs[w].freed, nr_points)
      pressure[p] -= MIN2(pressure[p], webs[w].size);
}

static void
record_point(struct loop_web *webs, const uint32_t *web_of, const BITSET_WORD *live, unsigned n,
             const uint32_t *first, const uint32_t *last, unsigned point, unsigned *pressure,
             unsigned now)
{
   unsigned v;

   pressure[point] = now;
   BITSET_FOREACH_SET(v, live, n) {
      if (web_of[v] != UINT32_MAX && (point < first[v] || point > last[v]))
         BITSET_SET(webs[web_of[v]].freed, point);
   }
}

static struct loop_spills *
choose_loop_spills(void *memctx, bi_context *ctx, bi_block *header, const BITSET_WORD *loop,
                   const struct spill_block *blocks, unsigned n, const uint32_t *sizes,
                   bi_instr **remat, const double *freq, unsigned k)
{
   const unsigned words = BITSET_WORDS(n);
   void *mem = ralloc_context(NULL);
   uint32_t *parent = ralloc_array(mem, uint32_t, n);
   uint32_t *web_of = ralloc_array(mem, uint32_t, n);
   BITSET_WORD *is_phi = BITSET_RZALLOC(mem, n), *live = BITSET_RZALLOC(mem, n);
   struct loop_spills *out = NULL;
   unsigned v, nr_points = 0;

   for (v = 0; v < n; ++v) {
      parent[v] = v;
      web_of[v] = UINT32_MAX;
   }

   bi_foreach_block(ctx, block) {
      if (!BITSET_TEST(loop, block->index))
         continue;
      nr_points++;
      bi_foreach_instr_in_block(block, I) {
         if (I->op == BI_OPCODE_PHI)
            BITSET_SET(is_phi, I->dest[0].value);
         else
            nr_points += 2;
      }
   }

   bi_foreach_block(ctx, block) {
      if (!BITSET_TEST(loop, block->index))
         continue;
      bi_foreach_phi_in_block(block, I) {
         bi_foreach_ssa_src(I, s) {
            /* A source that lives on needs a place of its own */
            if (BITSET_TEST(is_phi, I->src[s].value) &&
                !BITSET_TEST(block->ssa_live_in, I->src[s].value))
               parent[web_root(parent, I->src[s].value)] = web_root(parent, I->dest[0].value);
         }
      }
   }

   BITSET_WORD *in_register = BITSET_RZALLOC(mem, n);
   bi_foreach_predecessor(header, pred) {
      const struct spill_block *sp = &blocks[(*pred)->index];
      for (unsigned i = 0; i < sp->nW_exit; ++i)
         BITSET_SET(in_register, sp->W_exit[i]);
   }

   /* Candidates: the phis of the loop and what is live into it */
   unsigned nr_webs = 0;
   struct loop_web *webs = rzalloc_array(mem, struct loop_web, n);
   for (v = 0; v < n; ++v) {
      if (!BITSET_TEST(is_phi, v) && !BITSET_TEST(header->ssa_live_in, v))
         continue;
      const uint32_t root = web_root(parent, v);
      if (web_of[root] == UINT32_MAX) {
         web_of[root] = nr_webs;
         webs[nr_webs++] = (struct loop_web){
            .root = root,
            .spilled = !BITSET_TEST(is_phi, v) && !BITSET_TEST(in_register, v),
            .next_use = search_next_uses(&blocks[header->index].next_use_in, v),
         };
      }
      web_of[v] = web_of[root];
      webs[web_of[v]].size = MAX2(webs[web_of[v]].size, sizes[v]);
   }

   const unsigned point_words = BITSET_WORDS(nr_points);
   if (!nr_webs || (uint64_t)nr_webs * point_words > 4 * 1024 * 1024)
      goto done;

   for (unsigned w = 0; w < nr_webs; ++w)
      webs[w].freed = BITSET_RZALLOC(mem, nr_points);

   unsigned *pressure = rzalloc_array(mem, unsigned, nr_points);
   uint32_t *first = ralloc_array(mem, uint32_t, n), *last = rzalloc_array(mem, uint32_t, n);
   memset(first, 0xff, n * sizeof(uint32_t));
   unsigned point = 0;

   bi_foreach_block(ctx, block) {
      if (!BITSET_TEST(loop, block->index))
         continue;

      /* Accesses of the candidates in this block. One reload serves all reads of a block, and the
       * value takes a register from there to the last one.
       */
      const double f = freq[block->index];
      const unsigned base = point;
      unsigned at = base + 1;
      bi_foreach_instr_in_block(block, I) {
         if (I->op == BI_OPCODE_PHI)
            continue;
         bi_foreach_ssa_src(I, s) {
            const uint32_t u = I->src[s].value;
            if (web_of[u] == UINT32_MAX)
               continue;
            if (first[u] == UINT32_MAX) {
               first[u] = at;
               webs[web_of[u]].cost += f * sizes[u] * (remat[u] ? 0.25 : 1);
            }
            last[u] = at;
         }
         at += 2;
      }

      /* Points of the block: its start, then before and after each instruction */
      memcpy(live, block->ssa_live_out, words * sizeof(BITSET_WORD));
      unsigned now = 0;
      BITSET_FOREACH_SET(v, live, n)
         now += sizes[v];

      const unsigned end = at;
      bi_foreach_instr_in_block_rev(block, I) {
         if (I->op == BI_OPCODE_PHI)
            break;

         bi_foreach_ssa_dest(I, d) {
            if (!BITSET_TEST(live, I->dest[d].value)) {
               BITSET_SET(live, I->dest[d].value);
               now += sizes[I->dest[d].value];
            }
         }
         record_point(webs, web_of, live, n, first, last, --at, pressure, now);

         bi_foreach_ssa_dest(I, d) {
            BITSET_CLEAR(live, I->dest[d].value);
            now -= sizes[I->dest[d].value];
         }
         bi_foreach_ssa_src(I, s) {
            if (!BITSET_TEST(live, I->src[s].value)) {
               BITSET_SET(live, I->src[s].value);
               now += sizes[I->src[s].value];
            }
         }
         record_point(webs, web_of, live, n, first, last, --at, pressure, now);
      }
      record_point(webs, web_of, live, n, first, last, --at, pressure, now);
      assert(at == base);
      point = end;

      bi_foreach_instr_in_block(block, I) {
         if (I->op == BI_OPCODE_PHI)
            continue;
         bi_foreach_ssa_src(I, s)
            first[I->src[s].value] = UINT32_MAX;
      }

      /* A phi in memory is written on the edges that bring something new, and a value in memory is
       * read where it flows into another phi.
       */
      bi_foreach_phi_in_block(block, I) {
         const uint32_t to = web_of[I->dest[0].value];
         bi_foreach_src(I, s) {
            bi_block *pred = *util_dynarray_element(&block->predecessors, bi_block *, s);
            const bool ssa = bi_is_ssa(I->src[s]);
            const uint32_t from = ssa ? web_of[I->src[s].value] : UINT32_MAX;
            if (!BITSET_TEST(loop, pred->index) || (ssa && from == to))
               continue;

            const double cost = freq[pred->index] / bi_num_successors(pred) * webs[to].size;
            webs[to].cost += ssa ? cost : 2 * cost;
            if (from != UINT32_MAX)
               webs[from].cost += cost;
         }
      }
   }
   assert(point == nr_points);

   out = rzalloc(memctx, struct loop_spills);
   out->mem = BITSET_RZALLOC(memctx, n);
   BITSET_WORD *over = BITSET_RZALLOC(mem, nr_points);
   BITSET_WORD *taken = BITSET_RZALLOC(mem, nr_webs);

   /* No reason to fill what the loop does not read */
   for (unsigned w = 0; w < nr_webs; ++w) {
      if (webs[w].spilled && !webs[w].cost)
         take_web(webs, w, taken, pressure, nr_points);
   }

   while (true) {
      bool any = false;
      memset(over, 0, point_words * sizeof(BITSET_WORD));
      for (unsigned p = 0; p < nr_points; ++p) {
         if (pressure[p] > k) {
            BITSET_SET(over, p);
            any = true;
         }
      }
      out->fits = !any;
      if (!any)
         break;

      /* The one that costs least for each point it helps, and then the one not needed for the
       * longest time.
       */
      unsigned best = UINT32_MAX;
      double best_cost = 0;
      for (unsigned w = 0; w < nr_webs; ++w) {
         if (BITSET_TEST(taken, w))
            continue;
         unsigned helps = 0;
         for (unsigned i = 0; i < point_words; ++i)
            helps += util_bitcount(webs[w].freed[i] & over[i]);
         if (!helps)
            continue;

         const double cost =
            (webs[w].cost + (webs[w].spilled ? 0 : 0.25 * freq[header->index] * webs[w].size)) /
            (helps * webs[w].size);
         if (best == UINT32_MAX || cost < best_cost ||
             (cost == best_cost && webs[w].next_use > webs[best].next_use)) {
            best = w;
            best_cost = cost;
         }
      }
      if (best == UINT32_MAX)
         break;

      take_web(webs, best, taken, pressure, nr_points);
   }

   unsigned chosen = 0;
   for (v = 0; v < n; ++v) {
      if (web_of[v] != UINT32_MAX && BITSET_TEST(taken, web_of[v])) {
         BITSET_SET(out->mem, v);
         chosen++;
      }
   }
   if (getenv("PAN_G2_RA_STATS"))
      fprintf(stderr, "LOOP_SPILLS header=%u webs=%u values=%u fits=%u\n", header->index, nr_webs,
              chosen, out->fits);

done:
   ralloc_free(mem);
   return out;
}

/* The moves to and from memory that something with an effect depends on. The spiller also leaves
 * some that turn out not to be read. */
static unsigned
count_live_moves(bi_context *ctx)
{
   BITSET_WORD *seen = BITSET_CALLOC(ctx->ssa_alloc);
   bi_instr **defs = calloc(ctx->ssa_alloc, sizeof(*defs));
   struct util_dynarray work = UTIL_DYNARRAY_INIT;
   unsigned moves = 0;

   bi_foreach_instr_global(ctx, I) {
      bi_foreach_ssa_dest(I, d)
         defs[I->dest[d].value] = I;

      if (!I->nr_dests || bi_side_effects(I)) {
         bi_foreach_ssa_dest(I, d)
            BITSET_SET(seen, I->dest[d].value);
         util_dynarray_append(&work, I);
      }
   }

   while (util_dynarray_num_elements(&work, bi_instr *)) {
      const bi_instr *I = util_dynarray_pop(&work, bi_instr *);
      moves += I->op == BI_OPCODE_MEMMOV;

      bi_foreach_ssa_src(I, s) {
         bi_instr *def = defs[I->src[s].value];
         if (!def || BITSET_TEST(seen, I->src[s].value))
            continue;

         bi_foreach_ssa_dest(def, d)
            BITSET_SET(seen, def->dest[d].value);
         util_dynarray_append(&work, def);
      }
   }

   util_dynarray_fini(&work);
   free(defs);
   free(seen);
   return moves;
}

/*
 * Spill to keep the number of registers in use below `k`. Returns false where the shader is sure to
 * end up with more spill and fill instructions than ctx->g2_max_spills_fills, as every move to or
 * from memory becomes one: the caller has a variant with fewer.
 */

bool
bi_spill_ssa(bi_context *ctx, unsigned k)
{
   void *memctx = ralloc_context(NULL);
   unsigned nr_moves = 0;

   dist_t *next_uses = rzalloc_array(memctx, dist_t, ctx->ssa_alloc);
   bi_instr **remat = rzalloc_array(memctx, bi_instr *, ctx->ssa_alloc);
   uint32_t *sizes = rzalloc_array(memctx, uint32_t, ctx->ssa_alloc);

   const unsigned fs_spill = ctx->arch == 15 && ctx->stage == MESA_SHADER_FRAGMENT &&
                             !ctx->nir->info.internal ? pan_g2_spill() : 0;
   const bool fix_loops = bi_g2_spill_paths(ctx) && (pan_g2_spill() & BITFIELD_BIT(15));
   const bool uniform_convert = ctx->arch == 15 && ctx->stage == MESA_SHADER_COMPUTE &&
                                (pan_g2_spill() & BITFIELD_BIT(7));
   /* now record instructions that can be easily re-materialized */
   bi_foreach_instr_global(ctx, I) {
      if (I->nr_dests == 0 || I->dest[0].type != BI_INDEX_NORMAL)
         continue;
      unsigned idx = I->dest[0].value;
      if (can_remat(I, uniform_convert))
         remat[idx] = I;
   }

   bi_record_sizes(ctx, sizes);

   struct spill_block *blocks =
      rzalloc_array(memctx, struct spill_block, ctx->num_blocks);

   /* Step 1. Compute global next-use distances */
   struct bi_pool pool;
   bi_pool_init(&pool, ctx->scratch);
   global_next_use_distances(ctx, &pool, blocks);
   validate_next_use_info(ctx, blocks);

   /* Reserve a memory variable for every regular variable */
   const uint32_t n = ctx->ssa_alloc;
   ctx->ssa_alloc *= 2;

   dist_t *local_next_uses = ralloc_array(memctx, dist_t, ctx->ssa_alloc);
   memset(local_next_uses, 0xff, ctx->ssa_alloc * sizeof(dist_t));

   /* we may need to allocate some temporaries for spilling PHIs, hence the max_temps */
   BITSET_WORD *W = ralloc_array(memctx, BITSET_WORD, BITSET_WORDS(n));
   BITSET_WORD *S = ralloc_array(memctx, BITSET_WORD, BITSET_WORDS(n));
   BITSET_WORD *spill_map_store = BITSET_RZALLOC(memctx, n);

   bi_instr **ssa_defs = rzalloc_array(memctx, bi_instr *, n);
   bi_block **ssa_def_blocks = rzalloc_array(memctx, bi_block *, n);
   record_ssa_defs(ctx, ssa_defs, ssa_def_blocks);

   /* Required for finding blocks belonging to loops. */
   bi_calc_dominance(ctx);

   unsigned *entry_freq = NULL;
   struct candidate *entry_candidates = NULL;

   /* Of the outermost loop with a choice around each block. A block that leaves the loop can come before the
    * last blocks of the loop.
    */
   struct loop_spills **loop_spills = NULL;
   BITSET_WORD *loop = NULL, *in_loops = NULL;
   const double *freq = NULL;
   if (fix_loops) {
      loop_spills = rzalloc_array(memctx, struct loop_spills *, ctx->num_blocks);
      loop = BITSET_RZALLOC(memctx, ctx->num_blocks);
      in_loops = BITSET_RZALLOC(memctx, ctx->num_blocks);
      freq = block_frequencies(memctx, ctx);
   }

   bi_foreach_block(ctx, block) {
      /* An outermost loop, or one in a loop without a choice. The blocks in front are done. */
      if (loop_spills && block->loop_header && !BITSET_TEST(in_loops, block->index)) {
         bi_find_loop_blocks(ctx, block, loop);
         struct loop_spills *spills =
            choose_loop_spills(memctx, ctx, block, loop, blocks, n, sizes, remat, freq, k);
         unsigned b;

         /* If too much is live at once in there whatever stays in memory, evict as the need
          * arises, and choose for the loops inside. */
         if (!spills || spills->fits) {
            BITSET_FOREACH_SET(b, loop, ctx->num_blocks) {
               BITSET_SET(in_loops, b);
               loop_spills[b] = spills;
            }
         }
      }

      if (!entry_candidates && bi_num_predecessors(block)) {
         entry_freq = rzalloc_array(memctx, unsigned, n);
         entry_candidates = ralloc_array(memctx, struct candidate, n);
      }

      memset(W, 0, BITSET_BYTES(n));
      memset(S, 0, BITSET_BYTES(n));

      struct spill_ctx sctx = {
         .memctx = memctx,
         .shader = ctx,
         .n_alloc = n,
         .remat = remat,
         .next_uses = next_uses,
         .local_next_uses = local_next_uses,
         .block = block,
         .blocks = blocks,
         .k = k,
         .W = W,
         .S = S,
         .size = sizes,
         .spill_max = 2*n,
         .spill_base = n,
         .spill_map_store = spill_map_store,
         .nr_moves = &nr_moves,
         .ssa_defs = ssa_defs,
         .ssa_def_blocks = ssa_def_blocks,
         .arch = ctx->arch,
         .cmp_dist_min_remat_dst = 0,
         .entry_freq = entry_freq,
         .entry_candidates = entry_candidates,
         .prefer_backed = fs_spill & BITFIELD_BIT(8),
         .spill_header_phi = block->loop_header && (fs_spill & BITFIELD_BIT(9)),
         .loop = loop_spills ? loop_spills[block->index] : NULL,
      };

      compute_w_entry(&sctx);
      compute_s_entry(&sctx);
      min_algorithm(&sctx);
   }

   ralloc_free(entry_freq);
   ralloc_free(entry_candidates);

   BITSET_WORD *loop_blocks = NULL;
   if (fs_spill & BITFIELD_BIT(13)) {
      loop_blocks = BITSET_RZALLOC(memctx, ctx->num_blocks);
      bi_foreach_block(ctx, block) {
         if (block->loop_header)
            bi_find_loop_blocks(ctx, block, loop_blocks);
      }
   }

   memset(W, 0, BITSET_BYTES(n));
   memset(S, 0, BITSET_BYTES(n));

   /* Now that all blocks are processed separately, stitch it together */
   bi_foreach_block(ctx, block) {
      struct spill_ctx sctx = {
         .memctx = memctx,
         .shader = ctx,
         .n_alloc = n,
         .remat = remat,
         .block = block,
         .blocks = blocks,
         .k = k,
         .W = W,
         .S = S,
         .size = sizes,
         .spill_max = 2*n,
         .spill_base = n,
         .spill_map_store = spill_map_store,
         .nr_moves = &nr_moves,
         .ssa_defs = ssa_defs,
         .ssa_def_blocks = ssa_def_blocks,
         .arch = ctx->arch,
         .cmp_dist_min_remat_dst = 0,
         .loop_blocks = loop_blocks,
      };

      bi_foreach_predecessor(block, pred) {
         /* After spilling phi sources, insert coupling code */
         insert_coupling_code(&sctx, *pred, block);
      }
   }

   bi_pool_fini(&pool);
   ralloc_free(memctx);

   bi_repair_ssa(ctx);
   return nr_moves <= ctx->g2_max_spills_fills ||
          count_live_moves(ctx) <= ctx->g2_max_spills_fills;
}
