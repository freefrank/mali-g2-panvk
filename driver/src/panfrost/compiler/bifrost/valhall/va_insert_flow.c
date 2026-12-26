/*
 * Copyright (C) 2022 Collabora Ltd.
 * Copyright (C) 2026 Arm Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "bi_debug.h"
#include "bi_builder.h"
#include "va_compiler.h"
#include "valhall_enums.h"

/*
 * Insert flow control into a scheduled and register allocated shader.  This
 * pass runs after scheduling and register allocation. This pass only
 * inserts NOPs with the appropriate flow control modifiers. It should be
 * followed by a cleanup pass to merge flow control modifiers on adjacent
 * instructions, eliminating the NOPs. This decouples optimization from
 * correctness, simplifying both passes.
 *
 * This pass is responsible for calculating dependencies, according to the
 * rules:
 *
 * 1. An instruction that depends on the results of a previous asyncronous
 *    must first wait for that instruction's slot, unless all
 *    reaching code paths already depended on it.
 * 2. More generally, any dependencies must be encoded. This includes
 *    Write-After-Write and Write-After-Read hazards with LOAD/STORE to memory.
 * 3. The shader must wait on slot #6 before running BLEND, ATEST
 * 4. The shader must wait on slot #7 before running BLEND, ST_TILE
 * 6. BARRIER must wait on every active slot.
 *
 * Unlike Bifrost, it is not necessary to worry about outbound staging
 * registers, as the hardware stalls reading staging registers when issuing
 * asynchronous instructions. So we don't track reads in our model of the
 * hardware scoreboard. This makes things a bit simpler.
 *
 * We may reuse slots for multiple asynchronous instructions, though there may
 * be a performance penalty.
 */

#define BI_NUM_REGISTERS 64

/*
 * Insert a NOP instruction with given flow control.
 */
static void
bi_flow(bi_context *ctx, bi_cursor cursor, enum va_flow flow)
{
   bi_builder b = bi_init_builder(ctx, cursor);

   bi_nop(&b)->flow = flow;
}

static uint64_t
bi_read_mask(bi_instr *I)
{
   uint64_t mask = 0;

   bi_foreach_src(I, s) {
      if (I->src[s].type == BI_INDEX_REGISTER) {
         unsigned reg = I->src[s].value;
         unsigned count = bi_count_read_registers(I, s);

         mask |= (BITFIELD64_MASK(count) << reg);
      }
   }

   return mask;
}

static uint64_t
bi_write_mask(bi_instr *I)
{
   uint64_t mask = 0;

   bi_foreach_dest(I, d) {
      assert(I->dest[d].type == BI_INDEX_REGISTER);

      unsigned reg = I->dest[d].value;
      unsigned count = bi_count_write_registers(I, d);

      mask |= (BITFIELD64_MASK(count) << reg);
   }

   return mask;
}

static bool
g2_center_varying(const bi_instr *I)
{
   return I->op == BI_OPCODE_LD_VAR_BUF_IMM_F32 && !I->flow && !I->table &&
          I->slot < VA_NUM_GENERAL_SLOTS && I->update == BI_UPDATE_STORE &&
          I->sample == BI_SAMPLE_CENTER && I->source_format == BI_SOURCE_FORMAT_F32 &&
          I->register_format == BI_REGISTER_FORMAT_F32 &&
          I->nr_srcs == 1 && bi_is_value_equiv(I->src[0], va_zero_lut()) &&
          I->nr_dests == 1 && I->dest[0].type == BI_INDEX_REGISTER;
}

static void
g2_reuse_center_position(bi_context *ctx)
{
   bi_foreach_block(ctx, block) {
      bi_instr *prev = NULL;
      uint64_t written = 0;
      bi_foreach_instr_in_block(block, I) {
         if (!g2_center_varying(I)) {
            prev = NULL;
            continue;
         }

         uint64_t dest = bi_write_mask(I);
         if (prev && prev->slot != I->slot && !(written & dest))
            I->update = BI_UPDATE_RETRIEVE;
         else
            written = 0;

         written |= dest;
         prev = I;
      }
   }
}

static bool
bi_ld_vary_writes_hidden_register(const bi_instr *I)
{
   /* Only varying loads can write the hidden register */
   if (I->op == BI_OPCODE_TEX_SINGLE && I->g2_var_tex)
      return true;
   if (bi_get_opcode_props(I)->message != BIFROST_MESSAGE_VARYING)
      return false;

   /* They only write in some update modes */
   return (I->update == BI_UPDATE_STORE) || (I->update == BI_UPDATE_CLOBBER);
}

static bool
bi_is_memory_access(const bi_instr *I)
{
   /* Some instructions on the attribute unit are functionally
      a general memory load */
   switch (I->op) {
   case BI_OPCODE_LD_ATTR_TEX:
   case BI_OPCODE_LD_TEX:
   case BI_OPCODE_LD_TEX_IMM:
      return true;
   default:
      break;
   }

   switch (bi_get_opcode_props(I)->message) {
   case BIFROST_MESSAGE_LOAD:
   case BIFROST_MESSAGE_STORE:
      /* UBOs are read-only so there are no ordering constraints */
      return I->seg != BI_SEG_UBO;
   case BIFROST_MESSAGE_ATOMIC:
      return true;
   default:
      return false;
   }
}

/* Whether a memory access needs the ones before it finished at all */
static bool
g2_is_tracked_access(const bi_instr *I)
{
   return bi_is_memory_access(I) && !I->g2_vs_out;
}

static bool
g2_is_memory_write(const bi_instr *I)
{
   const enum bifrost_message_type msg = bi_get_opcode_props(I)->message;

   return msg == BIFROST_MESSAGE_STORE || msg == BIFROST_MESSAGE_ATOMIC;
}

static uint64_t
g2_tls_mask(const bi_instr *I, unsigned latency)
{
   if (!(latency & BITFIELD_BIT(7)))
      return 0;
   unsigned words = va_direct_tls_words(I);
   return words ? BITFIELD64_MASK(words) << ((I->byte_offset >> 2) & 63) : 0;
}

/* The slots a memory access waits for: all pending ones, or with PAN_G2_LATENCY bit 0 only the
 * writes when it is a load. */
static uint8_t
g2_memory_waits(const struct bi_scoreboard_state *st, const bi_instr *I, unsigned latency,
                const uint64_t *tls, uint64_t mask)
{
   if (!g2_is_tracked_access(I))
      return 0;

   uint8_t waits = ((latency & 1) && !g2_is_memory_write(I)) ? st->store : st->memory;
   if (mask) {
      u_foreach_bit(slot, waits) {
         if (tls[slot] && !(tls[slot] & mask))
            waits &= ~BITFIELD_BIT(slot);
      }
   }
   return waits;
}

/* Update the scoreboard model to assign an instruction to a given slot */

static void
bi_push_instr(struct bi_scoreboard_state *st, bi_instr *I, uint64_t *tls, uint64_t mask)
{
   if (bi_get_opcode_props(I)->sr_write)
      st->write[I->slot] |= bi_write_mask(I);

   if (g2_is_tracked_access(I)) {
      if (st->memory & BITFIELD_BIT(I->slot))
         mask = mask && tls[I->slot] ? mask | tls[I->slot] : 0;
      tls[I->slot] = mask;
      st->memory |= BITFIELD_BIT(I->slot);
      if (g2_is_memory_write(I))
         st->store |= BITFIELD_BIT(I->slot);
   }

   if (bi_get_opcode_props(I)->message == BIFROST_MESSAGE_VARYING ||
       (I->op == BI_OPCODE_TEX_SINGLE && I->g2_var_tex))
      st->varying |= BITFIELD_BIT(I->slot);
}

static uint8_t MUST_CHECK
bi_pop_slot(struct bi_scoreboard_state *st, unsigned slot)
{
   st->write[slot] = 0;
   st->varying &= ~BITFIELD_BIT(slot);
   st->memory &= ~BITFIELD_BIT(slot);
   st->store &= ~BITFIELD_BIT(slot);

   return BITFIELD_BIT(slot);
}

/* Adds a dependency on each slot writing any specified register */

static uint8_t MUST_CHECK
bi_depend_on_writers(struct bi_scoreboard_state *st, uint64_t regmask)
{
   uint8_t slots = 0;

   for (unsigned slot = 0; slot < ARRAY_SIZE(st->write); ++slot) {
      if (st->write[slot] & regmask)
         slots |= bi_pop_slot(st, slot);
   }

   return slots;
}

/* Sets the dependencies for a given clause, updating the model */

static void
bi_set_dependencies(bi_context *ctx, bi_instr *I, struct bi_scoreboard_state *st,
                    const uint64_t *tls, uint64_t mask)
{
   /* Depend on writers to handle read-after-write and write-after-write
    * dependencies. Write-after-read dependencies are handled in the hardware
    * where necessary, so we don't worry about them.
    */
   I->flow |= bi_depend_on_writers(st, bi_read_mask(I) | bi_write_mask(I));

   /* Handle write-after-write and write-after-read dependencies for the varying
    * hidden registers. Read-after-write dependencies handled in hardware.
    */
   if (bi_ld_vary_writes_hidden_register(I)) {
      u_foreach_bit(slot, st->varying)
         I->flow |= bi_pop_slot(st, slot);
   }

   /* Serialize memory access, but for loads among themselves and vertex outputs
    * (PAN_G2_LATENCY) */
   u_foreach_bit(slot, g2_memory_waits(st, I, ctx->g2_latency, tls, mask))
      I->flow |= bi_pop_slot(st, slot);

   /* We need to wait for all general slots before a barrier. The reason is
    * unknown. In theory, this is redundant, since the BARRIER instruction will
    * be followed immediately by .wait which waits for all slots. However, that
    * doesn't seem to work properly in practice.
    *
    * The DDK is observed to use the same workaround, going so far as
    * introducing a NOP before a BARRIER at the beginning of a basic block when
    * there are outstanding stores.
    *
    *     NOP.wait12
    *     BARRIER.slot7.wait
    *
    * Luckily, this situation is pretty rare. The wait introduced here can
    * usually be merged into the preceding instruction.
    *
    * We also use the same workaround to serialize all async instructions when
    * debugging this pass with the BIFROST_MESA_DEBUG=nosb option.
    */
   if (I->op == BI_OPCODE_BARRIER || (bifrost_debug & BIFROST_DBG_NOSB)) {
      for (unsigned i = 0; i < VA_NUM_GENERAL_SLOTS; ++i) {
         if (st->write[i] || ((st->varying | st->memory) & BITFIELD_BIT(i)))
            I->flow |= bi_pop_slot(st, i);
      }
   }
}

static bool
scoreboard_block_update(bi_context *ctx, bi_block *blk)
{
   bool progress = false;

   /* pending_in[s] = sum { p in pred[s] } ( pending_out[p] ) */
   bi_foreach_predecessor(blk, pred) {
      for (unsigned i = 0; i < BI_NUM_SLOTS; ++i) {
         blk->scoreboard_in.read[i] |= (*pred)->scoreboard_out.read[i];
         blk->scoreboard_in.write[i] |= (*pred)->scoreboard_out.write[i];
         blk->scoreboard_in.varying |= (*pred)->scoreboard_out.varying;
         blk->scoreboard_in.memory |= (*pred)->scoreboard_out.memory;
         blk->scoreboard_in.store |= (*pred)->scoreboard_out.store;
      }
   }

   struct bi_scoreboard_state state = blk->scoreboard_in;
   uint64_t tls[BI_NUM_SLOTS] = {0};

   /* Assign locally */

   bi_foreach_instr_in_block(blk, I) {
      uint64_t mask = g2_tls_mask(I, ctx->g2_latency);
      bi_set_dependencies(ctx, I, &state, tls, mask);
      bi_push_instr(&state, I, tls, mask);
   }

   /* Insert a wait for varyings at the end of the block.
    *
    * A varying load with .store has to wait for all other varying loads
    * in the quad to complete. The bad case looks like:
    *
    *    if (dynamic) {
    *        x = ld_var()
    *    } else {
    *       x = ld_var()
    *    }
    *
    * Logically, a given thread executes only a single ld_var instruction. But
    * if the quad diverges, the second ld_var has to wait for the first ld_var.
    * For correct handling, we need to maintain a physical control flow graph
    * and do the dataflow analysis on that instead of the logical control flow
    * graph. However, this probably doesn't matter much in practice. This seems
    * like a decent compromise for now.
    *
    * TODO: Consider optimizing this case.
    */
   if (state.varying) {
      uint8_t flow = 0;

      u_foreach_bit(slot, state.varying)
         flow |= bi_pop_slot(&state, slot);

      bi_flow(ctx, bi_after_block(blk), flow);
   }

   /* PAN_G2_ISEL bit 12: the waits both successors start with happen ahead of the branch.
    * The NOP goes in once, after the analysis (va_insert_flow_control_nops). */
   u_foreach_bit(slot, blk->g2_hoist) {
      if (state.write[slot] || ((state.varying | state.memory) & BITFIELD_BIT(slot)))
         blk->g2_hoist_flow |= bi_pop_slot(&state, slot);
   }

   /* To figure out progress, diff scoreboard_out */
   progress = !!memcmp(&state, &blk->scoreboard_out, sizeof(state));

   blk->scoreboard_out = state;

   return progress;
}

static void
va_run_scoreboard(bi_context *ctx)
{
   u_worklist worklist;
   bi_worklist_init(ctx, &worklist);

   bi_foreach_block(ctx, block) {
      bi_worklist_push_tail(&worklist, block);
   }

   /* Perform forward data flow analysis to calculate dependencies */
   while (!u_worklist_is_empty(&worklist)) {
      /* Pop from the front for forward analysis */
      bi_block *blk = bi_worklist_pop_head(&worklist);

      if (scoreboard_block_update(ctx, blk)) {
         bi_foreach_successor(blk, succ)
            bi_worklist_push_tail(&worklist, succ);
      }
   }

   u_worklist_fini(&worklist);
}

static bi_instr *
g2_last_instr(bi_block *blk)
{
   bi_foreach_instr_in_block_rev(blk, I) {
      if (I->op != BI_OPCODE_NOP)
         return I;
   }

   return NULL;
}

/* The slots a block waits for within its first `look` instructions, before it sends a
 * message. *through: the block ended inside that window, so what its successors start
 * with comes right after. */
static uint8_t
g2_entry_waits(bi_block *blk, unsigned look, bool *through)
{
   uint8_t waits = 0;
   unsigned n = 0;

   *through = true;

   bi_foreach_instr_in_block(blk, I) {
      if (I->op == BI_OPCODE_NOP)
         continue;

      if (n++ >= look) {
         *through = false;
         break;
      }

      waits |= I->flow & BITFIELD_MASK(VA_NUM_GENERAL_SLOTS);

      if (bi_get_opcode_props(I)->message) {
         *through = false;
         break;
      }
   }

   return waits;
}

static void
va_assign_scoreboard(bi_context *ctx)
{
   bi_foreach_block(ctx, block) {
      block->g2_ant = 0;
      block->g2_hoist = 0;
      block->g2_hoist_flow = 0;
   }

   va_run_scoreboard(ctx);

   if (ctx->arch < 15 || !(pan_g2_isel() & 4096))
      return;

   /* Least fixed point of: a block starts with a wait for a slot if it waits for it in
    * its first instructions, or it ends there and all its successors start with it. */
   const unsigned look = (pan_g2_isel() & 8192) ? 4 : 1;
   bool progress;

   do {
      progress = false;

      bi_foreach_block_rev(ctx, block) {
         bool through;
         uint8_t ant = g2_entry_waits(block, look, &through);

         if (through && bi_num_successors(block)) {
            uint8_t all = BITFIELD_MASK(VA_NUM_GENERAL_SLOTS);

            bi_foreach_successor(block, succ)
               all &= succ->g2_ant;

            ant |= all;
         }

         if (ant != block->g2_ant) {
            block->g2_ant = ant;
            progress = true;
         }
      }
   } while (progress);

   bool any = false;

   bi_foreach_block(ctx, block) {
      bi_instr *last = g2_last_instr(block);

      if (!block->successors[0] || !block->successors[1] || !last ||
          last->op != BI_OPCODE_BRANCHZ_I16)
         continue;

      block->g2_hoist = block->successors[0]->g2_ant & block->successors[1]->g2_ant;
      any |= block->g2_hoist != 0;
   }

   if (!any)
      return;

   /* Again, with those waits in the model: the waits they make redundant go away */
   bi_foreach_instr_global_safe(ctx, I) {
      if (I->op == BI_OPCODE_NOP && I->flow)
         bi_remove_instruction(I);
      else
         I->flow = 0;
   }

   bi_foreach_block(ctx, block) {
      block->scoreboard_in = (struct bi_scoreboard_state){0};
      block->scoreboard_out = (struct bi_scoreboard_state){0};
   }

   va_run_scoreboard(ctx);
}

static bool
g2_fixed_fau(const bi_instr *I)
{
   bi_foreach_src(I, s) {
      bi_index src = I->src[s];
      if (src.type == BI_INDEX_FAU &&
          !(src.value & (BIR_FAU_UNIFORM | BIR_FAU_IMMEDIATE)))
         return false;
   }
   return true;
}

static bool
g2_movable_alu(const bi_instr *I)
{
   return I->nr_dests == 1 && I->dest[0].type == BI_INDEX_REGISTER &&
          bi_get_opcode_props(I)->message == BIFROST_MESSAGE_NONE &&
          !bi_is_branch(I) && !bi_side_effects(I) && g2_fixed_fau(I);
}

/* A read can cross an ALU wait if it has no memory ordering constraints
 * and only adds register writes to a slot the wait leaves pending. In
 * particular, exclude varying loads with an implicit destination.
 */
static bool
g2_independent_read(const bi_instr *I, unsigned waits)
{
   if (!bi_get_opcode_props(I)->sr_write || (waits & BITFIELD_BIT(I->slot)) ||
       bi_is_memory_access(I) || bi_side_effects(I) || !g2_fixed_fau(I))
      return false;

   switch (bi_get_opcode_props(I)->message) {
   case BIFROST_MESSAGE_TEX:
      return !(I->op == BI_OPCODE_TEX_SINGLE && I->g2_var_tex);
   case BIFROST_MESSAGE_LOAD: /* Only UBO loads reach this point. */
      return true;
   case BIFROST_MESSAGE_ATTRIBUTE:
      /* The attribute unit also implements the shader clock. */
      return I->op == BI_OPCODE_LD_ATTR || I->op == BI_OPCODE_LD_ATTR_IMM;
   default:
      return false;
   }
}

static bool
g2_vertex_read(const bi_instr *I)
{
   switch (I->op) {
   case BI_OPCODE_LD_ATTR:
   case BI_OPCODE_LD_ATTR_IMM:
   case BI_OPCODE_LD_PKA_I8:
   case BI_OPCODE_LD_PKA_I16:
   case BI_OPCODE_LD_PKA_I24:
   case BI_OPCODE_LD_PKA_I32:
   case BI_OPCODE_LD_PKA_I48:
   case BI_OPCODE_LD_PKA_I64:
   case BI_OPCODE_LD_PKA_I96:
   case BI_OPCODE_LD_PKA_I128:
      return true;
   default:
      return false;
   }
}

static void
g2_advance_vertex_loads(bi_context *ctx)
{
   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block_safe(block, I) {
         if (I->flow || !g2_vertex_read(I) || !g2_fixed_fau(I))
            continue;

         uint64_t read = bi_read_mask(I), write = bi_write_mask(I);
         bi_instr *first = I;
         for (unsigned i = 0; i < 2 && first->link.prev != &block->instructions;
              i++) {
            bi_instr *J = bi_prev_op(first);
            if (J->flow || !g2_movable_alu(J) || J->op != BI_OPCODE_IADD_IMM_I32 ||
                !(bi_write_mask(J) & read))
               break;
            read |= bi_read_mask(J);
            write |= bi_write_mask(J);
            first = J;
         }

         bi_instr *before = first;
         for (unsigned i = 0;
              i < 24 && before->link.prev != &block->instructions; i++) {
            bi_instr *J = bi_prev_op(before);
            if (J->flow || !g2_movable_alu(J) ||
                (bi_write_mask(J) & (read | write)) || (bi_read_mask(J) & write))
               break;
            before = J;
         }

         if (before == first)
            continue;

         while (first != I) {
            bi_instr *next = bi_next_op(first);
            bi_remove_instruction(first);
            list_addtail(&first->link, &before->link);
            first = next;
         }
         bi_remove_instruction(I);
         list_addtail(&I->link, &before->link);
      }
   }
}

/* At this point flow denotes a wait *before* the instruction. Run independent
 * arithmetic while the message is in flight. Graphics shaders (bit 28) can
 * also issue the next independent read. Preserve message and wait order,
 * including slot assignments. A slot may cover several writers, even from
 * preceding blocks.
 */
static void
g2_fill_waits(bi_context *ctx, bool early_reads, bool look_through)
{
   const bool chain_reads = early_reads && ctx->stage == MESA_SHADER_COMPUTE;
   bi_foreach_block(ctx, block) {
      struct bi_scoreboard_state st = block->scoreboard_in;
      bi_foreach_instr_in_block(block, I) {
         if (I->flow && I->op != BI_OPCODE_NOP) {
            uint64_t pending = 0;
            u_foreach_bit(slot, I->flow) {
               pending |= st.write[slot];
               st.write[slot] = 0;
            }

            if (pending && g2_movable_alu(I)) {
               uint64_t writes = pending | bi_write_mask(I);
               uint64_t reads = bi_read_mask(I);
               if (look_through) {
                  for (unsigned s = 0; s < VA_NUM_GENERAL_SLOTS; ++s)
                     writes |= st.write[s];
               }
               struct list_head *link = I->link.next;
               for (unsigned i = 0; i < 32 && link != &block->instructions; i++) {
                  bi_instr *J = list_entry(link, bi_instr, link);
                  if (J->flow && !look_through)
                     break;
                  bool read = early_reads && g2_independent_read(J, I->flow);
                  bool fixed = look_through && g2_independent_read(J, 0);
                  if (!read && !fixed && !g2_movable_alu(J))
                     break;
                  link = link->next;

                  uint64_t r = bi_read_mask(J), w = bi_write_mask(J);
                  if (fixed || J->flow || (writes & (r | w)) || (reads & w)) {
                     if (read)
                        break;
                     writes |= w;
                     reads |= r;
                  } else {
                     bi_remove_instruction(J);
                     list_addtail(&J->link, &I->link);
                     /* The forward iterator will skip this writer. */
                     if (read)
                        st.write[J->slot] |= w;
                  }
                  if (read && !chain_reads)
                     break;
               }
            }
         }
         if (bi_get_opcode_props(I)->sr_write)
            st.write[I->slot] |= bi_write_mask(I);
      }
   }
}

/* PAN_G2_FLOW_CHECK=1: walk the finished instructions and count the ones that touch a
 * register (or memory, or the varying hidden register) a message may still be writing.
 * Flow control on an instruction takes effect after it; on a branch it is taken to hold
 * on both ways out, as the pass above places it. */
static void
g2_check_block(bi_context *ctx, bi_block *blk, struct bi_scoreboard_state *st, unsigned *bad)
{
   uint64_t tls[BI_NUM_SLOTS] = {0};
   bi_foreach_instr_in_block(blk, I) {
      uint64_t mask = g2_tls_mask(I, ctx->g2_latency);
      uint8_t need = 0;
      uint64_t regs = bi_read_mask(I) | bi_write_mask(I);

      for (unsigned slot = 0; slot < ARRAY_SIZE(st->write); ++slot) {
         if (st->write[slot] & regs)
            need |= BITFIELD_BIT(slot);
      }

      if (bi_ld_vary_writes_hidden_register(I))
         need |= st->varying;

      need |= g2_memory_waits(st, I, ctx->g2_latency, tls, mask);

      if (I->op == BI_OPCODE_BARRIER) {
         for (unsigned i = 0; i < VA_NUM_GENERAL_SLOTS; ++i) {
            if (st->write[i] || ((st->varying | st->memory) & BITFIELD_BIT(i)))
               need |= BITFIELD_BIT(i);
         }
      }

      if (need && bad) {
         fprintf(stderr, "FLOW_CHECK block %u op %s needs slots %x\n", blk->index,
                 bi_get_opcode_props(I)->name, need);
         (*bad)++;
      }

      /* What a missing wait leaves pending stays pending: one report per message */
      bi_push_instr(st, I, tls, mask);

      uint8_t pop = 0;

      if (I->flow >= VA_FLOW_WAIT0 && I->flow <= VA_FLOW_WAIT012)
         pop = I->flow;
      else if (I->flow == VA_FLOW_WAIT0126 || I->flow == VA_FLOW_WAIT)
         pop = BITFIELD_MASK(BI_NUM_SLOTS);

      u_foreach_bit(slot, pop) {
         uint8_t gone = bi_pop_slot(st, slot);
         (void)gone;
      }
   }
}

unsigned
va_g2_validate_flow(bi_context *ctx)
{
   unsigned bad = 0;
   struct bi_scoreboard_state *out =
      rzalloc_array(NULL, struct bi_scoreboard_state, ctx->num_blocks);
   bool progress;

   do {
      progress = false;

      bi_foreach_block(ctx, blk) {
         struct bi_scoreboard_state st = {0};

         bi_foreach_predecessor(blk, pred) {
            const struct bi_scoreboard_state *p = &out[(*pred)->index];

            for (unsigned i = 0; i < BI_NUM_SLOTS; ++i)
               st.write[i] |= p->write[i];

            st.varying |= p->varying;
            st.memory |= p->memory;
            st.store |= p->store;
         }

         g2_check_block(ctx, blk, &st, NULL);

         if (memcmp(&st, &out[blk->index], sizeof(st))) {
            out[blk->index] = st;
            progress = true;
         }
      }
   } while (progress);

   bi_foreach_block(ctx, blk) {
      struct bi_scoreboard_state st = {0};

      bi_foreach_predecessor(blk, pred) {
         const struct bi_scoreboard_state *p = &out[(*pred)->index];

         for (unsigned i = 0; i < BI_NUM_SLOTS; ++i)
            st.write[i] |= p->write[i];

         st.varying |= p->varying;
         st.memory |= p->memory;
         st.store |= p->store;
      }

      g2_check_block(ctx, blk, &st, &bad);

      /* What the program declares is all a thread gets */
      const uint64_t past = ctx->info.work_reg_count >= 64
                               ? 0 : ~BITFIELD64_MASK(ctx->info.work_reg_count);
      /* A blend shader started by a later BLEND reads the sample ID from r1 */
      const bool keeps_r1 = ctx->arch >= 15 && ctx->stage == MESA_SHADER_FRAGMENT &&
                            !ctx->inputs->is_blend && pan_g2_preload_direct();
      bi_foreach_instr_in_block(blk, I) {
         if (keeps_r1 && (bi_write_mask(I) & BITFIELD64_BIT(1))) {
            fprintf(stderr, "FLOW_CHECK block %u op %s overwrites the sample ID in r1\n",
                    blk->index, bi_get_opcode_props(I)->name);
            bad++;
         }
         if ((bi_read_mask(I) | bi_write_mask(I)) & past) {
            fprintf(stderr, "FLOW_CHECK block %u op %s uses registers past %u\n", blk->index,
                    bi_get_opcode_props(I)->name, ctx->info.work_reg_count);
            bad++;
         }
      }
   }

   ralloc_free(out);
   return bad;
}

/*
 * Determine if execution should terminate after a given block. Execution cannot
 * terminate within a basic block.
 */
static bool
va_should_end(bi_block *block)
{
   /* Don't return if we're succeeded by instructions */
   for (unsigned i = 0; i < ARRAY_SIZE(block->successors); ++i) {
      bi_block *succ = block->successors[i];

      if (succ)
         return false;
   }

   return true;
}

/*
 * We should discard helper invocations as soon as helper invocations die after
 * their last use. Either they die after an instruction using helper
 * invocations, or they die along a control flow edge. The former is handled by
 * discarding appropriately after instructions. The latter is handled by
 * inserting a discard at the _start_ of some blocks:
 *
 * Lemma: If a non-critical edge discards helpers, it is the only edge that
 * enters its destination.
 *
 * Proof: An edge discards helpers if helpers are live at the end of the source
 * block and dead at the start of the destination block. By definition, helpers
 * are live at the end of a block iff they are live at the start of some
 * successor of a block. The source block therefore has a successor with helpers
 * live at the start and a successor with helpers dead at the start. As the
 * source block has at least two successors, the edge is NOT the only edge
 * exiting its source. Hence it is the only edge entering the destination,
 * otherwise the edge would be critical.
 *
 * By corrollary, we may handle discards on control flow edges by discarding at
 * the start of blocks with a single predecessor.
 *
 * This routine tests if a block should discard helper invocations at its start.
 */
static bool
va_discard_before_block(bi_block *block)
{
   /* Do not discard if the block requires helpers at the start */
   if (block->pass_flags)
      return false;

   /* By the lemma, if we need to discard, there is a unique predecessor */
   if (bi_num_predecessors(block) != 1)
      return false;

   bi_block *pred = *util_dynarray_element(&block->predecessors, bi_block *, 0);

   /* Discard if helpers are live at the end of the predecessor, due to helpers
    * live at the start of some (other) successor.
    */
   bi_foreach_successor(pred, succ) {
      if (succ->pass_flags)
         return true;
   }

   return false;
}

/*
 * Test if a program is empty, in the sense of having zero instructions. Empty
 * shaders get special handling.
 */
static bool
bi_is_empty(bi_context *ctx)
{
   bi_foreach_instr_global(ctx, _)
      return false;

   return true;
}

/*
 * Given a program with no flow control modifiers, insert NOPs signaling the
 * required flow control. Not much optimization happens here.
 */
void
va_insert_flow_control_nops(bi_context *ctx)
{
   /* Special case: if a program is empty, leave it empty. In particular, do not
    * insert NOP.end. There is special handling in the driver for skipping empty
    * shaders for shader stage. The .end is not necessary and disrupts
    * optimizations.
    */
   if (bi_is_empty(ctx))
      return;

   /* First do dataflow analysis for the scoreboard. This populates I->flow with
    * a bitmap of slots to wait on.
    *
    * Also do dataflow analysis for helper invocations in fragment shaders. This
    * populates block->pass_flags with helper invocation information.
    */
   if (ctx->arch == 15 && ctx->stage == MESA_SHADER_VERTEX &&
       !(bifrost_debug & BIFROST_DBG_NOSB) && (pan_g2_latency() & BITFIELD_BIT(16)))
      g2_advance_vertex_loads(ctx);

   if (ctx->arch == 15 && ctx->stage == MESA_SHADER_FRAGMENT &&
       !(bifrost_debug & BIFROST_DBG_NOSB) && (pan_g2_latency() & BITFIELD_BIT(26)) &&
       !ctx->inputs->is_blend && ctx->nir && !ctx->nir->info.internal)
      g2_reuse_center_position(ctx);

   va_assign_scoreboard(ctx);
   if (ctx->arch == 15 && !(bifrost_debug & BIFROST_DBG_NOSB)) {
      unsigned isel = pan_g2_isel();
      bool vertex_reads = ctx->stage == MESA_SHADER_VERTEX &&
                          (isel & BITFIELD_BIT(31));
      bool graphics = vertex_reads ||
                      ((ctx->stage == MESA_SHADER_VERTEX ||
                        ctx->stage == MESA_SHADER_FRAGMENT) &&
                       (isel & BITFIELD_BIT(28)));
      bool compute = ctx->stage == MESA_SHADER_COMPUTE;
      bool look_through = compute && (isel & BITFIELD_BIT(30));
      bool compute_reads = compute && !look_through && (isel & BITFIELD_BIT(29));
      if (graphics || compute_reads || look_through || (compute && (isel & BITFIELD_BIT(26))))
         g2_fill_waits(ctx, graphics || compute_reads, look_through);
   }
   bi_analyze_helper_terminate(ctx);

   unsigned g2_hoisted = 0;

   bi_foreach_block(ctx, block) {
      /* Handle discards along control flow edges */
      if (va_discard_before_block(block))
         bi_flow(ctx, bi_before_block(block), VA_FLOW_DISCARD);

      bi_foreach_instr_in_block_safe(block, I) {
         switch (I->op) {
         /* Signal barriers immediately */
         case BI_OPCODE_BARRIER:
            bi_flow(ctx, bi_after_instr(I), VA_FLOW_WAIT);
            break;

         /* Insert waits for tilebuffer and depth/stencil instructions. These
          * only happen in regular fragment shaders, as the required waits are
          * assumed to already have happened in blend shaders.
          *
          * For discarded thread handling, ATEST must be serialized against all
          * other asynchronous instructions and should be serialized against all
          * instructions. Wait for slot 0 immediately after the ATEST.
          */
         case BI_OPCODE_BLEND:
         case BI_OPCODE_ST_TILE:
            if (!ctx->inputs->is_blend)
               bi_flow(ctx, bi_before_instr(I), VA_FLOW_WAIT);
            break;

         case BI_OPCODE_LD_TILE: {
            if (ctx->inputs->is_blend)
               break;

            assert(!I->wait_resource || ctx->arch >= 10);
            bi_flow(ctx, bi_before_instr(I),
                    I->wait_resource ? VA_FLOW_WAIT_RESOURCE : VA_FLOW_WAIT);
            break;
         }

         case BI_OPCODE_ATEST:
            bi_flow(ctx, bi_before_instr(I), VA_FLOW_WAIT0126);
            bi_flow(ctx, bi_after_instr(I), VA_FLOW_WAIT0);
            break;
         case BI_OPCODE_ZS_EMIT:
            if (!ctx->inputs->is_blend)
               bi_flow(ctx, bi_before_instr(I), VA_FLOW_WAIT0126);
            break;

         default:
            break;
         }

         if (I->flow && I->op != BI_OPCODE_NOP) {
            /* Wait on the results of asynchronous instructions
             *
             * Bitmap of general slots lines up with the encoding of va_flow for
             * waits on general slots. The dataflow analysis should be ignoring
             * the special slots #6 and #7, which are handled separately.
             */
            assert((I->flow & ~BITFIELD_MASK(VA_NUM_GENERAL_SLOTS)) == 0);

            bi_flow(ctx, bi_before_instr(I), I->flow);
            I->flow = 0;
         }
      }

      if (block->g2_hoist_flow) {
         bi_instr *last = g2_last_instr(block);

         assert(last && last->op == BI_OPCODE_BRANCHZ_I16);
         bi_flow(ctx, bi_before_instr(last), block->g2_hoist_flow);
         g2_hoisted++;
      }

      /* Terminate helpers after the last use */
      if (ctx->stage == MESA_SHADER_FRAGMENT && !ctx->inputs->is_blend &&
          block->pass_flags && bi_block_terminates_helpers(block)) {

         bi_foreach_instr_in_block_safe_rev(block, I) {
            if (bi_instr_uses_helpers(I)) {
               bi_flow(ctx, bi_after_instr(I), VA_FLOW_DISCARD);
               break;
            }
         }
      }

      /* End exeuction at the end of the block if needed, or reconverge if we
       * continue but we don't need to end execution.
       */
      if (va_should_end(block) || block->needs_nop) {
         /* Don't bother adding a NOP into an unreachable block */
         if (block == bi_start_block(&ctx->blocks) ||
             bi_num_predecessors(block))
            bi_flow(ctx, bi_after_block(block), VA_FLOW_END);
      } else if (bi_reconverge_branches(block)) {
         bi_instr *last = list_is_empty(&block->instructions) ? NULL : g2_last_instr(block);

         /* PAN_G2_ISEL bit 22: no reconverge on a branch. The vendor compiler's v15 code only has
          * it on the last instruction of a block that falls through to a join. */
         if (last && last->op == BI_OPCODE_BRANCHZ_I16 && ctx->arch >= 15 &&
             (pan_g2_isel() & BITFIELD_BIT(22)))
            continue;

         /* TODO: Do we have ever need to reconverge from an empty block? */
         if (!list_is_empty(&block->instructions))
            bi_flow(ctx, bi_after_block(block), VA_FLOW_RECONVERGE);
      }
   }

   /* If helpers are not used anywhere, they are not used at the start, so we
    * terminate at the start. Else, helpers are used somewhere in the shader and
    * are terminated after last use.
    */
   bi_block *start = bi_start_block(&ctx->blocks);
   bool frag = (ctx->stage == MESA_SHADER_FRAGMENT && !ctx->inputs->is_blend);

   if (frag && !start->pass_flags)
      bi_flow(ctx, bi_before_block(start), VA_FLOW_DISCARD);

   if (g2_hoisted && debug_get_bool_option("PAN_G2_FLOW_CHECK", false))
      fprintf(stderr, "G2_HOIST blocks=%u\n", g2_hoisted);
}

/*
 * Assign slots to all asynchronous instructions. A few special instructions
 * require specific slots. For the rest, we assign slots in a round-robin
 * fashion to reduce false dependencies when encoding waits.
 *
 * This should be called before va_insert_flow_control_nops.
 */
void
va_assign_slots(bi_context *ctx)
{
   unsigned counter = 0;

   bi_foreach_instr_global(ctx, I) {
      if (I->op == BI_OPCODE_BARRIER) {
         I->slot = 7;
      } else if (I->op == BI_OPCODE_ZS_EMIT || I->op == BI_OPCODE_ATEST) {
         I->slot = 0;
      } else if (bi_get_opcode_props(I)->message) {
         I->slot = counter++;

         if (counter == 3)
            counter = 0;
      }
   }
}
