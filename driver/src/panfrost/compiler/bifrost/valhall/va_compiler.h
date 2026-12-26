/*
 * Copyright (C) 2021 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#ifndef __VALHALL_COMPILER_H
#define __VALHALL_COMPILER_H

#include "compiler.h"
#include "valhall.h"

#ifdef __cplusplus
extern "C" {
#endif

bool va_validate_fau(bi_instr *I);
void va_validate(FILE *fp, bi_context *ctx);
void va_repair_fau(bi_builder *b, bi_instr *I);
void va_share_fau(bi_context *ctx);
void va_fuse_add_imm(bi_instr *I);
void va_lower_constants(bi_context *ctx, bi_instr *I, struct hash_table_u64 *counts, uint32_t min_fau_count,
                        unsigned *pair_budget);
void va_count_constants(bi_context *ctx, bi_instr *I, struct hash_table_u64 *counts);
void va_lower_isel(bi_context *ctx);
void va_assign_slots(bi_context *ctx);
void va_insert_flow_control_nops(bi_context *ctx);
void va_merge_flow(bi_context *ctx);
unsigned va_g2_validate_flow(bi_context *ctx);
void va_mark_last(bi_context *ctx);
void va_gather_hsr_info(bi_context *ctx, struct pan_shader_info *info);
uint64_t va_pack_instr(const bi_instr *I, unsigned arch);
bool va_v15_encode_from_valhall(uint64_t word, uint64_t *out);
unsigned va_v15_compute_preload_reg(unsigned reg);
uint64_t va_v15_compute_preload_mask(uint64_t preload);
unsigned va_v15_preload_reg(mesa_shader_stage stage, unsigned reg);
uint64_t va_v15_preload_regs(mesa_shader_stage stage);
uint64_t va_v15_preload_mask(mesa_shader_stage stage, uint64_t preload);

static inline unsigned
va_direct_tls_words(const bi_instr *I)
{
   unsigned addr;
   switch (I->op) {
   case BI_OPCODE_LOAD_I32:
   case BI_OPCODE_LOAD_I64:
   case BI_OPCODE_LOAD_I96:
   case BI_OPCODE_LOAD_I128:
      addr = 0;
      break;
   case BI_OPCODE_STORE_I32:
   case BI_OPCODE_STORE_I64:
   case BI_OPCODE_STORE_I96:
   case BI_OPCODE_STORE_I128:
      addr = 1;
      break;
   default:
      return 0;
   }

   if (I->seg != BI_SEG_TL || I->mem_access != VA_MEMORY_ACCESS_FORCE ||
       (unsigned)I->byte_offset >= 0x8000 || (I->byte_offset & 3) ||
       !bi_is_value_equiv(I->src[addr], bi_fau(BIR_FAU_TLS_PTR, false)) ||
       !bi_is_value_equiv(I->src[addr + 1], bi_fau(BIR_FAU_TLS_PTR, true)))
      return 0;

   unsigned words = addr ? bi_count_read_registers(I, 0) : bi_count_write_registers(I, 0);
   return (I->byte_offset & 15) + words * 4 <= 16 ? words : 0;
}

static inline unsigned
va_fau_page(enum bir_fau value)
{
   /* Uniform slots of FAU have a 7-bit index. The top 2-bits are the page; the
    * bottom 5-bits are specified in the source.
    */
   if (value & BIR_FAU_UNIFORM) {
      unsigned slot = value & ~BIR_FAU_UNIFORM;
      unsigned page = slot >> 5;

      assert(page <= 3);
      return page;
   }

   /* Special indices are also paginated */
   switch (value) {
   case BIR_FAU_TLS_PTR:
   case BIR_FAU_WLS_PTR:
      return 1;
   case BIR_FAU_LANE_ID:
   case BIR_FAU_CORE_ID:
   case BIR_FAU_SHADER_OUTPUT:
   case BIR_FAU_PROGRAM_COUNTER:
      return 3;
   default:
      return 0;
   }
}

static inline unsigned
va_select_fau_page(const bi_instr *I)
{
   if (I->op == BI_OPCODE_LSHIFT_AND_I32 &&
       I->src[0].type == BI_INDEX_FAU && (I->src[0].value & BIR_FAU_IMMEDIATE) &&
       bi_is_value_equiv(I->src[1], bi_fau(BIR_FAU_SHADER_OUTPUT, false)) &&
       bi_is_word_equiv(I->src[2], va_zero_lut()) &&
       (pan_g2_latency() & BITFIELD_BIT(20)))
      return va_fau_page(BIR_FAU_SHADER_OUTPUT);

   bi_foreach_src(I, s) {
      if (I->src[s].type == BI_INDEX_FAU)
         return va_fau_page((enum bir_fau)I->src[s].value);
   }

   return 0;
}

/** Cycle model for Valhall. Results need to be normalized */
struct va_stats {
   /** Counts per pipe */
   unsigned fma, cvt, sfu, v, ls, t;
   /** Mask of registers used */
   uint64_t reg_mask;
   /** number of uniform registers used */
   unsigned nr_fau_uniforms;
};

void va_count_instr_stats(bi_instr *I, struct va_stats *stats, unsigned arch);

#ifdef __cplusplus
} /* extern C */
#endif

#endif
