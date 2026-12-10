/*
 * Copyright (C) 2021 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "bi_builder.h"
#include "va_compiler.h"
#include "valhall.h"

/* Valhall has limits on access to fast-access uniforms:
 *
 *   An instruction may access no more than a single 64-bit uniform slot.
 *   An instruction may access no more than 64-bits of combined uniforms and
 * constants. An instruction may access no more than a single special immediate
 * (e.g. lane_id).
 *
 * We validate these constraints.
 *
 * An instruction may only access a single page of (special or uniform) FAU.
 * This constraint does not need explicit validation: since FAU slots are
 * naturally aligned, they never cross page boundaries, so this condition is
 * implied by only acesssing a single 64-bit slot.
 */

struct fau_state {
   signed uniform_slot;
   bi_index buffer[2];
};

static bool
fau_state_buffer(struct fau_state *fau, bi_index idx)
{
   for (unsigned i = 0; i < ARRAY_SIZE(fau->buffer); ++i) {
      if (bi_is_word_equiv(fau->buffer[i], idx))
         return true;
      else if (bi_is_null(fau->buffer[i])) {
         fau->buffer[i] = idx;
         return true;
      }
   }

   return false;
}

/* Instructions executed in the execution engine may only encode one FAU index.
 * Instructions executed by the message unit may encode two FAU indices,
 * except for ATEST and BLEND which may sometimes run in the execution engine.
 */
static bool
can_use_two_fau_indices(enum bi_opcode op)
{
   return bi_opcode_props[op].message != BIFROST_MESSAGE_NONE &&
          op != BI_OPCODE_ATEST &&
          op != BI_OPCODE_BLEND;
}

static bool
can_run_on_message_unit(enum bi_opcode op)
{
   return bi_opcode_props[op].message != BIFROST_MESSAGE_NONE ||
          op == BI_OPCODE_ATEST || op == BI_OPCODE_BLEND;
}

static bool
fau_is_special(enum bir_fau fau)
{
   return !(fau & (BIR_FAU_UNIFORM | BIR_FAU_IMMEDIATE));
}

static bool
fau_state_uniform(struct fau_state *fau, bi_index idx, enum bi_opcode op)
{
   /* Each slot is 64-bits. The low/high half is encoded as the offset of the
    * bi_index, which we want to ignore.
    */
   unsigned slot = (idx.value & 63);

   if (fau->uniform_slot < 0)
      fau->uniform_slot = slot;

   /* PAN_G2_ISEL bit 5: the two words may come from different slots of one page (the
    * vendor compiler emits FCLAMP r, u0, u8; the page and the 64 bits in total are still
    * checked by the caller). */
   if (fau->uniform_slot != slot && !(pan_g2_isel() & 32))
      return false;

   if (!can_use_two_fau_indices(op)) {
      for (unsigned i = 0; i < ARRAY_SIZE(fau->buffer); ++i) {
         bi_index buf = fau->buffer[i];
         if (!bi_is_null(buf) && fau_is_special(buf.value))
           return false;
      }
   }

   return true;
}

static bool
fau_state_special(struct fau_state *fau, bi_index idx, enum bi_opcode op)
{
   for (unsigned i = 0; i < ARRAY_SIZE(fau->buffer); ++i) {
      bi_index buf = fau->buffer[i];
      bool special = !bi_is_null(buf) && fau_is_special(buf.value);

      if (special && !bi_is_equiv(buf, idx))
         return false;
   }

   /* Instructions executed by the messaging unit should not encode WARP_ID or
    * anything from special page 3. */
   if (can_run_on_message_unit(op) &&
       (va_fau_page(idx.value) == 3 || idx.value == BIR_FAU_WARP_ID))
      return false;

   return fau->uniform_slot == -1 || can_use_two_fau_indices(op);
}

static bool
valid_src(struct fau_state *fau, unsigned fau_page, bi_index src,
          enum bi_opcode op)
{
   if (src.type != BI_INDEX_FAU)
      return true;

   if (src.value & BIR_FAU_IMMEDIATE) {
      /* There are no small constant restrictions in message instructions */
      if (can_use_two_fau_indices(op))
         return true;
      /* PAN_G2_ISEL bit 4: the constant zero does not count against the 64 bits (the
       * vendor compiler emits AND r, k, 0, u0 and CSEL r, u4, 0, k, r). */
      if ((pan_g2_isel() & 16) && src.value == (BIR_FAU_IMMEDIATE | 0) &&
          src.offset == 0)
         return true;
      /* Otherwise we just need to ensure that we don't access more than a
       * total of 64 bits of distinct FAU+small constant values */
      return fau_state_buffer(fau, src);
   }

   bool valid = (fau_page == va_fau_page(src.value));
   valid &= fau_state_buffer(fau, src);

   if (src.value & BIR_FAU_UNIFORM)
      valid &= fau_state_uniform(fau, src, op);
   else if (fau_is_special(src.value))
      valid &= fau_state_special(fau, src, op);

   return valid;
}

bool
va_validate_fau(bi_instr *I)
{
   bool valid = true;
   struct fau_state fau = {.uniform_slot = -1};
   unsigned fau_page = va_select_fau_page(I);

   bi_foreach_src(I, s) {
      valid &= valid_src(&fau, fau_page, I->src[s], I->op);
   }

   return valid;
}

void
va_repair_fau(bi_builder *b, bi_instr *I)
{
   if (b->shader->arch == 15) {
      bool uniform = false;
      bi_foreach_src(I, s) {
         bi_index src = I->src[s];
         uniform |= src.type == BI_INDEX_FAU &&
                    !(src.value & BIR_FAU_IMMEDIATE) &&
                    (src.value & BIR_FAU_UNIFORM);
      }
      if (uniform) {
         bi_foreach_src(I, s) {
            bi_index src = I->src[s];
            if (src.type == BI_INDEX_FAU &&
                !(src.value & (BIR_FAU_UNIFORM | BIR_FAU_IMMEDIATE)))
               bi_replace_src(I, s, bi_mov_i32(b, bi_strip_index(src)));
         }
      }
   }
   struct fau_state fau = {.uniform_slot = -1};
   unsigned fau_page = va_select_fau_page(I);

   bi_foreach_src(I, s) {
      struct fau_state push = fau;
      bi_index src = I->src[s];

      if (!valid_src(&fau, fau_page, src, I->op)) {
         bi_replace_src(I, s, bi_mov_i32(b, bi_strip_index(src)));

         /* Rollback update. Since the replacement move doesn't affect FAU
          * state, there is no need to call valid_src again.
          */
         fau = push;
      }
   }
}

/* PAN_G2_ISEL bit 2. va_repair_fau() puts a move in front of every instruction that reads
 * two uniform slots. A shader that tests one flag word against several masks then pays a
 * move per test. Count, for each uniform word, the instructions it clashes in; a word with
 * two or more is moved to a register once, at the end of the entry block, and those
 * instructions read the register. Run after constants are lowered and before the repair,
 * which still handles what is left. */
#define VA_SHARE_MAX 4

struct va_shared_word {
   bi_index fau;
   bi_index reg;
   unsigned clashes;
};

static bool
va_can_share_src(const bi_instr *I, unsigned s)
{
   bi_index src = I->src[s];

   return src.type == BI_INDEX_FAU && (src.value & BIR_FAU_UNIFORM) &&
          !(src.value & BIR_FAU_IMMEDIATE) &&
          s >= valhall_opcodes[I->op].nr_staging_srcs &&
          s < valhall_opcodes[I->op].nr_srcs &&
          va_src_info(I->op, s).size == VA_SIZE_32;
}

/* The top of the entry block, below the instructions that read the registers the shader
 * starts with: those must stay first. */
static bi_cursor
va_after_preloads(bi_block *entry)
{
   bi_instr *last = NULL;

   bi_foreach_instr_in_block(entry, I) {
      bool preload = false;

      bi_foreach_src(I, s)
         preload |= I->src[s].type == BI_INDEX_REGISTER;
      if (!preload)
         break;
      last = I;
   }

   return last ? bi_after_instr(last) : bi_before_block(entry);
}

void
va_share_fau(bi_context *ctx)
{
   struct va_shared_word words[32];
   unsigned nr_words = 0;

   bi_foreach_instr_global(ctx, I) {
      if (I->op == BI_OPCODE_PHI || va_validate_fau(I))
         continue;

      bi_foreach_src(I, s) {
         if (!va_can_share_src(I, s))
            continue;

         /* Once per instruction */
         bool seen = false;
         for (unsigned t = 0; t < s; t++)
            seen |= va_can_share_src(I, t) &&
                    bi_is_word_equiv(I->src[t], I->src[s]);
         if (seen)
            continue;

         unsigned w;
         for (w = 0; w < nr_words; w++) {
            if (bi_is_word_equiv(words[w].fau, I->src[s]))
               break;
         }
         if (w == ARRAY_SIZE(words))
            continue;
         if (w == nr_words)
            words[nr_words++] = (struct va_shared_word){
               .fau = bi_strip_index(I->src[s]), .reg = bi_null()};
         words[w].clashes++;
      }
   }

   /* The most shared words first, a few at most: each one holds a register for the whole
    * shader. */
   unsigned picked[VA_SHARE_MAX], nr_picked = 0;
   while (nr_picked < VA_SHARE_MAX) {
      int best = -1;
      for (unsigned w = 0; w < nr_words; w++) {
         if (words[w].clashes >= 2 &&
             (best < 0 || words[w].clashes > words[best].clashes))
            best = w;
      }
      if (best < 0)
         break;
      picked[nr_picked++] = best;
      words[best].clashes = 0;
   }
   if (!nr_picked)
      return;

   bi_block *entry = bi_entry_block(ctx);

   bi_foreach_instr_global_safe(ctx, I) {
      if (I->op == BI_OPCODE_PHI)
         continue;

      /* One word at a time, the most shared first, until the instruction is fine */
      for (unsigned p = 0; p < nr_picked && !va_validate_fau(I); p++) {
         struct va_shared_word *word = &words[picked[p]];

         bi_foreach_src(I, s) {
            if (!va_can_share_src(I, s) ||
                !bi_is_word_equiv(I->src[s], word->fau))
               continue;

            if (bi_is_null(word->reg)) {
               bi_builder b = bi_init_builder(ctx, va_after_preloads(entry));
               word->reg = bi_mov_i32(&b, word->fau);
            }
            bi_replace_src(I, s, word->reg);
         }
      }
   }
}

void
va_validate(FILE *fp, bi_context *ctx)
{
   bool errors = false;

   bi_foreach_instr_global(ctx, I) {
      if (!va_validate_fau(I)) {
         if (!errors) {
            fprintf(fp, "Validation failed, this is a bug. Shader:\n\n");
            bi_print_shader(ctx, fp);
            fprintf(fp, "Offending code:\n");
         }

         bi_print_instr(I, fp);
         fprintf(fp, "\n");
         errors = true;
      }
   }

   if (errors)
      exit(1);
}
