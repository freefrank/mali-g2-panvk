/*
 * Copyright (C) 2021 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "bi_builder.h"
#include "va_compiler.h"
#include "pan_nir.h"

/* Valhall specific instruction selection optimizations */

static enum bi_opcode
va_op_add_imm(enum bi_opcode op)
{
   switch (op) {
   case BI_OPCODE_FADD_F32:
      return BI_OPCODE_FADD_IMM_F32;
   case BI_OPCODE_FADD_V2F16:
      return BI_OPCODE_FADD_IMM_V2F16;
   case BI_OPCODE_IADD_S32:
   case BI_OPCODE_IADD_U32:
      return BI_OPCODE_IADD_IMM_I32;
   case BI_OPCODE_IADD_V2S16:
   case BI_OPCODE_IADD_V2U16:
      return BI_OPCODE_IADD_IMM_V2I16;
   case BI_OPCODE_IADD_V4S8:
   case BI_OPCODE_IADD_V4U8:
      return BI_OPCODE_IADD_IMM_V4I8;
   default:
      return 0;
   }
}

static bool
va_is_add_imm(bi_instr *I, unsigned s)
{
   assert(s < I->nr_srcs);

   return I->src[s].swizzle == BI_SWIZZLE_H01 && !I->src[s].abs &&
          !I->src[s].neg && !I->clamp && !I->round;
}

static unsigned
va_choose_imm(bi_instr *I)
{
   for (unsigned i = 0; i < 2; ++i) {
      if (I->src[i].type == BI_INDEX_CONSTANT)
         return i;
   }

   return ~0;
}

/* Lower MOV.i32 #constant --> IADD_IMM.i32 0x0, #constant */
static void
va_lower_mov_imm(bi_instr *I)
{
   assert(I->nr_srcs == 1);

   if (I->src[0].type == BI_INDEX_CONSTANT) {
      bi_set_opcode(I, BI_OPCODE_IADD_IMM_I32);
      I->index = I->src[0].value;
      I->src[0] = bi_zero();
   }
}

void
va_fuse_add_imm(bi_instr *I)
{
   if (I->op == BI_OPCODE_MOV_I32) {
      va_lower_mov_imm(I);
      return;
   }

   /* If the instruction does some conversion depending on swizzle, we should
    * not touch it unless the swizzle is H01. */
   if (va_op_dest_modifier_does_convert(I->op) &&
       I->dest->swizzle != BI_SWIZZLE_H01)
      return;

   enum bi_opcode op = va_op_add_imm(I->op);
   if (!op)
      return;

   unsigned s = va_choose_imm(I);
   if (s > 1)
      return;
   if (!va_is_add_imm(I, 1 - s))
      return;

   bi_set_opcode(I, op);
   I->index = bi_apply_swizzle(I->src[s].value, I->src[s].swizzle);

   assert(!I->src[s].abs && "redundant .abs set");

   /* If the constant is negated, flip the sign bit */
   if (I->src[s].neg) {
      if (I->op == BI_OPCODE_FADD_IMM_F32)
         I->index ^= (1u << 31);
      else if (I->op == BI_OPCODE_FADD_IMM_V2F16)
         I->index ^= (1u << 31) | (1u << 15);
      else
         UNREACHABLE("unexpected .neg");
   }

   I->src[0] = I->src[1 - s];
   bi_drop_srcs(I, 1);
}

enum va_cmp_type {
   VA_CMP_TYPE_INVALID,
   VA_CMP_TYPE_F,
   VA_CMP_TYPE_S,
   VA_CMP_TYPE_U,
};

static enum bi_opcode
va_remap_logical_to_logical_cmp(enum bi_opcode op, enum va_cmp_type type)
{
   if (type == VA_CMP_TYPE_F) {
      switch (op) {
      case BI_OPCODE_LSHIFT_OR_I32:
         return BI_OPCODE_FCMP_OR_F32;
      case BI_OPCODE_LSHIFT_OR_V2I16:
         return BI_OPCODE_FCMP_OR_V2F16;
      case BI_OPCODE_LSHIFT_AND_I32:
         return BI_OPCODE_FCMP_AND_F32;
      case BI_OPCODE_LSHIFT_AND_V2I16:
         return BI_OPCODE_FCMP_AND_V2F16;
      default:
         return 0;
      }
   } else if (type == VA_CMP_TYPE_S) {
      switch (op) {
      case BI_OPCODE_LSHIFT_OR_I32:
         return BI_OPCODE_ICMP_OR_S32;
      case BI_OPCODE_LSHIFT_OR_V2I16:
         return BI_OPCODE_ICMP_OR_V2S16;
      case BI_OPCODE_LSHIFT_OR_V4I8:
         return BI_OPCODE_ICMP_OR_V4S8;
      case BI_OPCODE_LSHIFT_AND_I32:
         return BI_OPCODE_ICMP_AND_S32;
      case BI_OPCODE_LSHIFT_AND_V2I16:
         return BI_OPCODE_ICMP_AND_V2S16;
      case BI_OPCODE_LSHIFT_AND_V4I8:
         return BI_OPCODE_ICMP_AND_V4S8;
      default:
         return 0;
      }
   } else if (type == VA_CMP_TYPE_U) {
      switch (op) {
      case BI_OPCODE_LSHIFT_OR_I32:
         return BI_OPCODE_ICMP_OR_U32;
      case BI_OPCODE_LSHIFT_OR_V2I16:
         return BI_OPCODE_ICMP_OR_V2U16;
      case BI_OPCODE_LSHIFT_OR_V4I8:
         return BI_OPCODE_ICMP_OR_V4U8;
      case BI_OPCODE_LSHIFT_AND_I32:
         return BI_OPCODE_ICMP_AND_U32;
      case BI_OPCODE_LSHIFT_AND_V2I16:
         return BI_OPCODE_ICMP_AND_V2U16;
      case BI_OPCODE_LSHIFT_AND_V4I8:
         return BI_OPCODE_ICMP_AND_V4U8;
      default:
         return 0;
      }
   }

   assert(0 && "invalid va_cmp_type");
   return 0;
}

static bool
va_cmp_can_fuse(enum bi_opcode op)
{
   /* We only allow fusing with OR variants */
   switch (op) {
   case BI_OPCODE_FCMP_OR_F32:
   case BI_OPCODE_FCMP_OR_V2F16:
   case BI_OPCODE_ICMP_OR_S32:
   case BI_OPCODE_ICMP_OR_V2S16:
   case BI_OPCODE_ICMP_OR_V4S8:
   case BI_OPCODE_ICMP_OR_U32:
   case BI_OPCODE_ICMP_OR_V2U16:
   case BI_OPCODE_ICMP_OR_V4U8:
      return true;
   default:
      return false;
   }
}

static enum va_cmp_type
va_cmp_opcode_to_cmp_type(enum bi_opcode op)
{
   switch (op) {
   case BI_OPCODE_FCMP_AND_F32:
   case BI_OPCODE_FCMP_AND_V2F16:
   case BI_OPCODE_FCMP_OR_F32:
   case BI_OPCODE_FCMP_OR_V2F16:
      return VA_CMP_TYPE_F;
   case BI_OPCODE_ICMP_AND_S32:
   case BI_OPCODE_ICMP_AND_V2S16:
   case BI_OPCODE_ICMP_OR_S32:
   case BI_OPCODE_ICMP_OR_V2S16:
   case BI_OPCODE_ICMP_OR_V4S8:
      return VA_CMP_TYPE_S;
   case BI_OPCODE_ICMP_AND_U32:
   case BI_OPCODE_ICMP_AND_V2U16:
   case BI_OPCODE_ICMP_OR_U32:
   case BI_OPCODE_ICMP_OR_V2U16:
   case BI_OPCODE_ICMP_OR_V4U8:
      return VA_CMP_TYPE_U;
   default:
      return VA_CMP_TYPE_INVALID;
   }
}

/* LSHIFT_X_F32(FCMP_OR_F32(a, b, 0), FCMP_Y_F32(c, d, e), 0) -> FCMP_X_F32(a,
 * b, FCMP_Y_F32(c, d, e))) */
static bool
va_fuse_cmp(bi_context *ctx, bi_instr **lut, const BITSET_WORD *multiple,
            bi_instr *I)
{
   /* Expect SSA values on other sources */
   if (I->nr_srcs != 3 || !bi_is_ssa(I->src[0]) || !bi_is_ssa(I->src[1]))
      return false;

   bi_instr *src0_ins = lut[I->src[0].value];
   bi_instr *src1_ins = lut[I->src[1].value];

   /* %1 = FCMP(a, b)
    * %2 = LSHIFT_X(%1, %1, 0)
    * We cannot fold that.
    */
   if (src0_ins == src1_ins)
      return false;

   enum va_cmp_type cmp_type = va_cmp_opcode_to_cmp_type(src0_ins->op);

   /* Expect both side to use the same form type */
   if (cmp_type == VA_CMP_TYPE_INVALID ||
       cmp_type != va_cmp_opcode_to_cmp_type(src1_ins->op))
      return false;

   /* Expect both side to use the same result type */
   if (src0_ins->result_type != src1_ins->result_type)
      return false;

   /* Ensure we really have a LSHIFT that we can remap (so without shift) */
   if (!va_remap_logical_to_logical_cmp(I->op, cmp_type) ||
       I->src[0].swizzle != BI_SWIZZLE_H01 ||
       I->src[1].swizzle != BI_SWIZZLE_H01 ||
       !bi_is_zero(I->src[2]))
      return false;

   bi_instr *old_ins;
   bi_index src2;

   /* Try to fuse general case of LSHIFT_X_F32(FCMP_OR_F32(a, b, 0),
    * FCMP_Y_F32(c, d, e), 0), otherwise try to fuse LSHIFT_OR_F32(FCMP_Y_F32(c,
    * d, e), FCMP_OR_F32(a, b, 0), 0) */
   if (va_cmp_can_fuse(src0_ins->op) &&
       !BITSET_TEST(multiple, src0_ins->dest[0].value) &&
       bi_is_zero(src0_ins->src[2])) {
      old_ins = src0_ins;
      src2 = src1_ins->dest[0];
   } else if ((I->op == BI_OPCODE_LSHIFT_OR_I32 ||
               I->op == BI_OPCODE_LSHIFT_OR_V2I16) &&
              va_cmp_can_fuse(src1_ins->op) &&
              !BITSET_TEST(multiple, src1_ins->dest[0].value) &&
              bi_is_zero(src1_ins->src[2])) {
      old_ins = src1_ins;
      src2 = src0_ins->dest[0];
   } else {
      return false;
   }

   /* Replace old LSHIFT logic op with the CMP with correct logical op and
    * accumulate other src */
   bi_builder b = bi_init_builder(ctx, bi_before_instr(I));
   bi_instr *new_ins =
      bi_fcmp_or_f32_to(&b, I->dest[0], old_ins->src[0], old_ins->src[1], src2,
                        old_ins->cmpf, old_ins->result_type);
   bi_set_opcode(new_ins, va_remap_logical_to_logical_cmp(I->op, cmp_type));

   /* Remove the old instructions */
   lut[old_ins->dest[0].value] = NULL;
   lut[new_ins->dest[0].value] = new_ins;
   bi_remove_instruction(old_ins);
   bi_remove_instruction(I);
   return true;
}

/* m = FCMP_OR/ICMP_OR(a, b, 0)        d = CSEL.cmp(a, b, y, x)
 * d = CSEL.eq(m, 0, x, y)        ->
 *
 * The compare result is nonzero when the comparison holds, whatever its result type, so the
 * select can do the comparison itself. Only when nothing else reads m. */
static bool
va_is_zero_test_csel(const bi_instr *I)
{
   return (I->op == BI_OPCODE_CSEL_U32 || I->op == BI_OPCODE_CSEL_I32) &&
          (I->cmpf == BI_CMPF_EQ || I->cmpf == BI_CMPF_NE) &&
          bi_is_ssa(I->src[0]) && I->src[0].swizzle == BI_SWIZZLE_H01 &&
          bi_is_zero(I->src[1]) && !bi_is_equiv(I->src[2], I->src[0]) &&
          !bi_is_equiv(I->src[3], I->src[0]);
}

/* PAN_G2_ISEL bit 1: the values read by anything but a select testing them against zero. */
static void
va_mark_other_uses(bi_context *ctx, BITSET_WORD *other)
{
   bi_foreach_instr_global(ctx, I) {
      bool sel = va_is_zero_test_csel(I);

      bi_foreach_ssa_src(I, s) {
         if (!sel || s != 0)
            BITSET_SET(other, I->src[s].value);
      }
   }
}

static bool
va_fuse_cmp_csel(bi_context *ctx, bi_instr **lut, const BITSET_WORD *multiple,
                 const BITSET_WORD *other, bi_instr *I)
{
   if (!pan_g2_fuse_csel())
      return false;

   if (I->op != BI_OPCODE_CSEL_U32 && I->op != BI_OPCODE_CSEL_I32)
      return false;
   if (I->cmpf != BI_CMPF_EQ && I->cmpf != BI_CMPF_NE)
      return false;
   if (!bi_is_ssa(I->src[0]) || I->src[0].swizzle != BI_SWIZZLE_H01 ||
       !bi_is_zero(I->src[1]))
      return false;

   bi_instr *cmp = lut[I->src[0].value];
   if (!cmp || cmp == I)
      return false;

   /* A compare with several uses is folded into each of them when they all are such selects
    * (PAN_G2_ISEL bit 1) and it reads only registers and zero: every select then reads the
    * compare's sources, and a uniform among them would cost each select a move. The compare
    * goes away with the last of them, in DCE. */
   const bool shared = BITSET_TEST(multiple, I->src[0].value);
   if (shared) {
      if (!(pan_g2_isel() & 2) || ctx->arch < 15 ||
          BITSET_TEST(other, I->src[0].value))
         return false;

      for (unsigned s = 0; s < 2; s++) {
         if (!bi_is_ssa(cmp->src[s]) && !bi_is_zero(cmp->src[s]))
            return false;
      }
   }
   if (bi_is_equiv(I->src[2], I->src[0]) || bi_is_equiv(I->src[3], I->src[0]))
      return false;

   enum bi_opcode op;
   switch (cmp->op) {
   case BI_OPCODE_FCMP_OR_F32: op = BI_OPCODE_CSEL_F32; break;
   case BI_OPCODE_ICMP_OR_U32: op = BI_OPCODE_CSEL_U32; break;
   case BI_OPCODE_ICMP_OR_S32: op = BI_OPCODE_CSEL_S32; break;
   default: return false;
   }

   if (cmp->nr_srcs != 3 || !bi_is_zero(cmp->src[2]))
      return false;

   /* Only the conditions the v15 encoding test covers */
   if (cmp->cmpf == BI_CMPF_GTLT || cmp->cmpf == BI_CMPF_TOTAL)
      return false;

   /* The compare may widen, negate or take the absolute value of a source; the select
    * may not. */
   for (unsigned s = 0; s < 2; s++) {
      if ((cmp->src[s].abs || cmp->src[s].neg) &&
          !valhall_opcodes[op].srcs[s].absneg)
         return false;
      if (cmp->src[s].swizzle != BI_SWIZZLE_H01 &&
          !(valhall_opcodes[cmp->op].srcs[s].widen &&
            valhall_opcodes[op].srcs[s].widen))
         return false;
   }

   const bool eq = I->cmpf == BI_CMPF_EQ;
   bi_index if_true = eq ? I->src[3] : I->src[2];
   bi_index if_false = eq ? I->src[2] : I->src[3];

   bi_builder b = bi_init_builder(ctx, bi_before_instr(I));
   bi_instr *csel = bi_csel_u32_to(&b, I->dest[0], cmp->src[0], cmp->src[1],
                                   if_true, if_false, cmp->cmpf);
   bi_set_opcode(csel, op);

   lut[csel->dest[0].value] = csel;
   if (!shared) {
      lut[cmp->dest[0].value] = NULL;
      bi_remove_instruction(cmp);
   }
   bi_remove_instruction(I);
   return true;
}

static bool
va_propagate_replicate_wide(bi_context *ctx, bi_instr **lut, bi_instr *I)
{
   struct va_opcode_info info = valhall_opcodes[I->op];
   bool progress = false;

   bool variable_srcs = info.nr_srcs == 0;
   if (variable_srcs)
      return false;

   bi_foreach_ssa_src(I, s) {
      if (!info.srcs[s].widen)
         continue;

      bi_index *src = &I->src[s];
      bi_instr *src_ins = lut[src->value];

      assert(src_ins && "src has no corresponding instruction");

      bi_index new_src = bi_null();
      unsigned tmp[4];

      /* If we have a MKVEC.v2i8 and current instruction only replicate, we
       * should propagate */
      if (src_ins->op == BI_OPCODE_MKVEC_V2I8 &&
          bi_swizzle_replicates_8(src->swizzle)) {
         bi_swizzle_to_byte_channels(src->swizzle, tmp);
         unsigned byte_idx = *tmp;

         /* In case of the top 16-bit, src2 contains the value we want without
          * any swizzles */
         if (byte_idx >= 2) {
            /* src2 should not have non identity swizzle */
            assert(src_ins->src[2].swizzle == BI_SWIZZLE_H01);

            new_src = src_ins->src[2];
            new_src.swizzle = BI_SWIZZLE_B0 + (byte_idx - 2);
         } else {
            new_src = src_ins->src[byte_idx];
         }
      }
      /* In case of 16-bit source, attempt to propagate trivial conversions from
         8-bit */
      else if (bi_swizzle_replicates_16(src->swizzle) &&
               !bi_swizzle_replicates_8(src->swizzle) &&
               ((src_ins->op == BI_OPCODE_V2S8_TO_V2S16 && info.is_signed) ||
                (src_ins->op == BI_OPCODE_V2U8_TO_V2U16 && !info.is_signed)) &&
               bi_swizzle_replicates_8(src_ins->src[0].swizzle)) {
         new_src = src_ins->src[0];
      }

      if (!bi_is_null(new_src)) {
         *src = new_src;
         progress = true;
      }
   }

   return progress;
}

/* Whether a 32-bit value is 0 or ~0: a compare with that kind of result, or AND, OR, XOR of
 * such values. */
static bool
va_is_mask(bi_instr **lut, bi_index v, unsigned depth)
{
   if (bi_is_zero(v))
      return true;
   if (!bi_is_ssa(v) || v.swizzle != BI_SWIZZLE_H01 || !lut[v.value] || depth == 0)
      return false;

   const bi_instr *I = lut[v.value];
   switch (I->op) {
   case BI_OPCODE_FCMP_OR_F32:
   case BI_OPCODE_FCMP_AND_F32:
   case BI_OPCODE_ICMP_OR_U32:
   case BI_OPCODE_ICMP_AND_U32:
   case BI_OPCODE_ICMP_OR_S32:
   case BI_OPCODE_ICMP_AND_S32:
      return I->result_type == BI_RESULT_TYPE_M1 && va_is_mask(lut, I->src[2], depth - 1);
   case BI_OPCODE_LSHIFT_AND_I32:
   case BI_OPCODE_LSHIFT_OR_I32:
   case BI_OPCODE_LSHIFT_XOR_I32:
      return bi_is_zero(I->src[2]) && va_is_mask(lut, I->src[0], depth - 1) &&
             va_is_mask(lut, I->src[1], depth - 1);
   default:
      return false;
   }
}

/* PAN_G2_BDA_PUSH bit 13: BRANCHZ.eq(~m, 0) -> BRANCHZ.ne(m, 0) for a mask m. NIR cannot turn
 * the compare around instead, !(a < b) is not a >= b with NaN. */
static bool
va_fold_not_branch(bi_instr **lut, const BITSET_WORD *multiple, bi_instr *I)
{
   if (I->op != BI_OPCODE_BRANCHZ_I16 || !bi_is_ssa(I->src[0]) || !bi_is_zero(I->src[1]) ||
       (I->cmpf != BI_CMPF_EQ && I->cmpf != BI_CMPF_NE) ||
       BITSET_TEST(multiple, I->src[0].value))
      return false;

   const bi_instr *inv = lut[I->src[0].value];
   if (!inv || inv->op != BI_OPCODE_LSHIFT_OR_I32 || !bi_is_zero(inv->src[0]) ||
       inv->src[0].neg || !bi_is_zero(inv->src[2]) || !inv->src[1].neg)
      return false;

   bi_index m = inv->src[1];
   m.neg = false;
   if (!bi_is_ssa(m) || !va_is_mask(lut, m, 4))
      return false;

   m.swizzle = I->src[0].swizzle;
   I->src[0] = m;
   I->cmpf = I->cmpf == BI_CMPF_EQ ? BI_CMPF_NE : BI_CMPF_EQ;
   return true;
}

static void
va_optimize_forward(bi_context *ctx)
{
   bool progress;

   do {
      progress = false;

      unsigned count = ctx->ssa_alloc;
      bi_instr **lut = rzalloc_array(ctx, bi_instr *, count);
      bi_instr **uses = rzalloc_array(ctx, bi_instr *, count);
      BITSET_WORD *multiple = BITSET_RZALLOC(ctx, count);
      BITSET_WORD *other = BITSET_RZALLOC(ctx, count);

      if (!lut || !uses || !multiple || !other)
         goto out;

      va_mark_other_uses(ctx, other);

      /* Record usage across blocks */
      bi_foreach_block(ctx, block) {
         bi_foreach_instr_in_block(block, I) {
            bi_foreach_dest(I, d) {
               lut[I->dest[d].value] = I;
            }

            bi_foreach_ssa_src(I, s) {
               bi_record_use(uses, multiple, I, s);
            }
         }
      }

      bi_foreach_instr_global_safe(ctx, I) {
         progress |= va_propagate_replicate_wide(ctx, lut, I);
         if (va_fuse_cmp_csel(ctx, lut, multiple, other, I)) {
            progress = true;
            continue;
         }
         if (ctx->arch >= 15 && (pan_g2_bda_push() & BITFIELD_BIT(13)) &&
             va_fold_not_branch(lut, multiple, I)) {
            progress = true;
            continue;
         }
         progress |= va_fuse_cmp(ctx, lut, multiple, I);
      }

   out:
      ralloc_free(uses);
      ralloc_free(lut);
      ralloc_free(multiple);
      ralloc_free(other);
   } while (progress);
}

/* PAN_G2_ISEL bit 8. v15 has FCLAMP(x, lo, hi), which the vendor compiler uses for clamp():
 * fuse FMIN(FMAX(x, lo), hi) into it. The IR has no opcode for it; it is carried as an
 * FCMP_OR.f32 with the fclamp flag (same sources, same unit, same encoding layout) and
 * va_pack_instr()'s caller rewrites the two opcode fields. Runs after every pass that looks
 * at what a compare computes. */
static void
va_fuse_fclamp(bi_context *ctx)
{
   unsigned count = ctx->ssa_alloc;
   bi_instr **lut = rzalloc_array(ctx, bi_instr *, count);
   bi_instr **uses = rzalloc_array(ctx, bi_instr *, count);
   BITSET_WORD *multiple = BITSET_RZALLOC(ctx, count);
   const struct va_opcode_info info = valhall_opcodes[BI_OPCODE_FCMP_OR_F32];

   if (!lut || !uses || !multiple)
      goto out;

   bi_foreach_instr_global(ctx, I) {
      bi_foreach_dest(I, d)
         lut[I->dest[d].value] = I;
      bi_foreach_ssa_src(I, s)
         bi_record_use(uses, multiple, I, s);
   }

   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block_safe(block, I) {
         if (I->op != BI_OPCODE_FMIN_F32 || I->sem != BI_SEM_NAN_SUPPRESS ||
             I->dest_mod)
            continue;

         for (unsigned s = 0; s < 2; s++) {
            bi_index t = I->src[s], hi = I->src[1 - s];

            if (!bi_is_ssa(t) || t.swizzle != BI_SWIZZLE_H01 || t.abs || t.neg ||
                hi.swizzle != BI_SWIZZLE_H01 || hi.abs || hi.neg ||
                BITSET_TEST(multiple, t.value))
               continue;

            bi_instr *max = lut[t.value];
            if (!max || max->op != BI_OPCODE_FMAX_F32 ||
                max->sem != BI_SEM_NAN_SUPPRESS || max->dest_mod)
               continue;

            /* Same block: the sources of the FMAX are then live here anyway */
            bool local = false;
            bi_foreach_instr_in_block(block, J) {
               if (J == I)
                  break;
               local |= J == max;
            }
            if (!local)
               continue;

            /* The value being clamped first, as the vendor compiler has it */
            bi_index x = max->src[0], lo = max->src[1];
            if (!bi_is_ssa(x) && bi_is_ssa(lo)) {
               x = max->src[1];
               lo = max->src[0];
            }

            bool ok = true;
            bi_index srcs[2] = {x, lo};
            for (unsigned i = 0; i < 2; i++) {
               if ((srcs[i].abs || srcs[i].neg) && !info.srcs[i].absneg)
                  ok = false;
               if (srcs[i].swizzle != BI_SWIZZLE_H01 && !info.srcs[i].widen)
                  ok = false;
            }
            if (!ok)
               continue;

            bi_builder b = bi_init_builder(ctx, bi_before_instr(I));
            bi_instr *clamp = bi_fcmp_or_f32_to(&b, I->dest[0], x, lo, hi,
                                                BI_CMPF_EQ, BI_RESULT_TYPE_I1);
            clamp->fclamp = 1;
            lut[I->dest[0].value] = clamp;
            lut[t.value] = NULL;
            bi_remove_instruction(max);
            bi_remove_instruction(I);
            break;
         }
      }
   }

out:
   ralloc_free(uses);
   ralloc_free(lut);
   ralloc_free(multiple);
}

/* PAN_G2_ISEL bit 17. The vendor compiler takes the minimum (maximum) of three values with
 * one instruction of FCLAMP's class: FMIN(FMIN(a, b), c) with the inner one used once and in
 * the same block becomes that instruction, carried like FCLAMP (fclamp 2 / 3). A chain of
 * four FMIN (five values) ends up as two instructions, as in the vendor's code. */
static void
va_fuse_minmax3(bi_context *ctx)
{
   unsigned count = ctx->ssa_alloc;
   bi_instr **lut = rzalloc_array(ctx, bi_instr *, count);
   bi_instr **uses = rzalloc_array(ctx, bi_instr *, count);
   BITSET_WORD *multiple = BITSET_RZALLOC(ctx, count);
   const struct va_opcode_info info = valhall_opcodes[BI_OPCODE_FCMP_OR_F32];

   if (!lut || !uses || !multiple)
      goto out;

   bi_foreach_instr_global(ctx, I) {
      bi_foreach_dest(I, d)
         lut[I->dest[d].value] = I;
      bi_foreach_ssa_src(I, s)
         bi_record_use(uses, multiple, I, s);
   }

   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block_safe(block, I) {
         if ((I->op != BI_OPCODE_FMIN_F32 && I->op != BI_OPCODE_FMAX_F32) ||
             I->sem != BI_SEM_NAN_SUPPRESS || I->dest_mod)
            continue;

         for (unsigned s = 0; s < 2; s++) {
            bi_index t = I->src[s], c = I->src[1 - s];

            if (!bi_is_ssa(t) || t.swizzle != BI_SWIZZLE_H01 || t.abs || t.neg ||
                c.swizzle != BI_SWIZZLE_H01 || c.abs || c.neg ||
                BITSET_TEST(multiple, t.value))
               continue;

            bi_instr *inner = lut[t.value];
            if (!inner || inner->op != I->op || inner->sem != BI_SEM_NAN_SUPPRESS ||
                inner->dest_mod)
               continue;

            bool local = false;
            bi_foreach_instr_in_block(block, J) {
               if (J == I)
                  break;
               local |= J == inner;
            }
            if (!local)
               continue;

            bool ok = true;
            for (unsigned i = 0; i < 2; i++) {
               if ((inner->src[i].abs || inner->src[i].neg) && !info.srcs[i].absneg)
                  ok = false;
               if (inner->src[i].swizzle != BI_SWIZZLE_H01 && !info.srcs[i].widen)
                  ok = false;
            }
            if (!ok)
               continue;

            bi_builder b = bi_init_builder(ctx, bi_before_instr(I));
            bi_instr *m = bi_fcmp_or_f32_to(&b, I->dest[0], inner->src[0], inner->src[1], c,
                                            BI_CMPF_EQ, BI_RESULT_TYPE_I1);
            m->fclamp = I->op == BI_OPCODE_FMIN_F32 ? 2 : 3;
            lut[I->dest[0].value] = m;
            lut[t.value] = NULL;
            bi_remove_instruction(inner);
            bi_remove_instruction(I);
            break;
         }
      }
   }

out:
   ralloc_free(uses);
   ralloc_free(lut);
   ralloc_free(multiple);
}

void
va_optimize(bi_context *ctx)
{
   bi_foreach_instr_global(ctx, I) {
      va_fuse_add_imm(I);
   }

   va_optimize_forward(ctx);

   if (ctx->arch >= 15 && (pan_g2_isel() & 256))
      va_fuse_fclamp(ctx);
   if (ctx->arch >= 15 && (pan_g2_isel() & 131072))
      va_fuse_minmax3(ctx);
}
