/*
 * Copyright (C) 2020,2026 Collabora Ltd.
 * Copyright (C) 2022 Alyssa Rosenzweig
 * Copyright (C) 2025 Arm Ltd.
 * SPDX-License-Identifier: MIT
 */

#include <inttypes.h>
#include "compiler/nir/nir_builder.h"
#include "panfrost/compiler/pan_compiler.h"
#include "util/u_debug.h"
#include "util/u_hexdump.h"
#include "util/u_qsort.h"

#include "bifrost/bi_debug.h"
#include "bifrost/disassemble.h"
#include "panfrost/lib/pan_props.h"
#include "valhall/disassemble.h"
#include "valhall/va_compiler.h"
#include "bi_builder.h"
#include "bi_quirks.h"
#include "bifrost_compile.h"
#include "bifrost_nir.h"
#include "pan_nir.h"
#include "compiler.h"

static void pan_stats_verbose(FILE *f, const char *prefix, bi_context *ctx,
                              const struct pan_stats *stats,
                              const struct pan_shader_info *info);


/* How many bytes are prefetched by the Bifrost shader core. From the final
 * clause of the shader, this range must be valid instructions or zero. */
#define BIFROST_SHADER_PREFETCH 128

static bi_block *emit_cf_list(bi_context *ctx, struct exec_list *list);

static bi_index
bi_preload(bi_builder *b, enum bi_preload val)
{
   unsigned reg = bi_preload_reg(val, b->shader->arch);
   if (bi_is_null(b->shader->preloaded[reg])) {
      /* Insert at the beginning of the shader */
      bi_builder b_ = *b;
      b_.cursor = bi_before_block(bi_start_block(&b->shader->blocks));

      /* Cache the result */
      b->shader->preloaded[reg] = bi_mov_i32(&b_, bi_register(reg));
   }

   return b->shader->preloaded[reg];
}

static bi_index
bi_coverage(bi_builder *b)
{
   if (bi_is_null(b->shader->coverage))
      b->shader->coverage = bi_preload(b, BI_PRELOAD_CUMULATIVE_COVERAGE);

   return b->shader->coverage;
}

/*
 * Vertex ID and Instance ID are preloaded registers. Where they are preloaded
 * changed from Bifrost to Valhall. Provide helpers that smooth over the
 * architectural difference.
 */
static inline bi_index
bi_vertex_id(bi_builder *b)
{
   return bi_preload(b, BI_PRELOAD_VERTEX_ID);
}

static inline bi_index
bi_instance_id(bi_builder *b)
{
   return bi_preload(b, BI_PRELOAD_INSTANCE_ID);
}

static inline bi_index
bi_draw_id(bi_builder *b)
{
   assert(b->shader->arch >= 9);
   return bi_preload(b, BI_PRELOAD_DRAW_ID);
}

static void
bi_emit_jump(bi_builder *b, nir_jump_instr *instr)
{
   bi_instr *branch = bi_jump(b, bi_zero());

   switch (instr->type) {
   case nir_jump_break:
      branch->branch_target = b->shader->break_block;

      /* We need branch reconvergence in the break block of a loop unless
       * the loop is warp-invariant.
       * TODO: check for warp-invariance
       */
      b->shader->current_block->needs_reconvergence_on_exit = true;
      break;
   case nir_jump_continue:
      branch->branch_target = b->shader->continue_block;
      break;
   default:
      UNREACHABLE("Unhandled jump type");
   }

   bi_block_add_successor(b->shader->current_block, branch->branch_target);
   b->shader->current_block->unconditional_jumps = true;
}

/* Builds a 64-bit hash table key for an index */
static uint64_t
bi_index_to_key(bi_index idx)
{
   static_assert(sizeof(idx) <= sizeof(uint64_t), "too much padding");

   uint64_t key = 0;
   memcpy(&key, &idx, sizeof(idx));
   return key;
}

/*
 * Extract a single channel out of a vector source. We split vectors with SPLIT
 * so we can use the split components directly, without emitting an extract.
 * This has advantages of RA, as the split can usually be optimized away.
 */
static bi_index
bi_extract(bi_builder *b, bi_index vec, unsigned channel)
{
   bi_index *components = _mesa_hash_table_u64_search(b->shader->allocated_vec,
                                                      bi_index_to_key(vec));

   /* No extract needed for scalars.
    *
    * This is a bit imprecise, but actual bugs (missing splits for vectors)
    * should be caught by the following assertion. It is too difficult to
    * ensure bi_extract is only called for real vectors.
    */
   if (components == NULL && channel == 0)
      return vec;

   assert(components != NULL && "missing bi_cache_collect()");
   return components[channel];
}

static void
bi_cache_collect(bi_builder *b, bi_index dst, bi_index *s, unsigned n)
{
   /* Lifetime of a hash table entry has to be at least as long as the table */
   bi_index *channels = ralloc_array(b->shader, bi_index, n);
   memcpy(channels, s, sizeof(bi_index) * n);

   _mesa_hash_table_u64_insert(b->shader->allocated_vec, bi_index_to_key(dst),
                               channels);
}

/*
 * Splits an n-component vector (vec) into n scalar destinations (dests) using a
 * split pseudo-instruction.
 *
 * Pre-condition: dests is filled with bi_null().
 */
static void
bi_emit_split_i32(bi_builder *b, bi_index *dests, bi_index vec, unsigned n)
{
   /* Up to 8 for the two results of a TEX_DUAL. */
   assert(n <= 8);
   /* Setup the destinations */
   for (unsigned i = 0; i < n; ++i) {
      dests[i] = bi_temp(b->shader);
   }

   /* Emit the split */
   if (n == 1) {
      bi_mov_i32_to(b, dests[0], vec);
   } else {
      bi_instr *I = bi_split_i32_to(b, n, vec);

      bi_foreach_dest(I, j)
         I->dest[j] = dests[j];
   }
}

static void
bi_emit_cached_split_i32(bi_builder *b, bi_index vec, unsigned n)
{
   bi_index dests[8] = {bi_null(), bi_null(), bi_null(), bi_null(),
                        bi_null(), bi_null(), bi_null(), bi_null()};
   bi_emit_split_i32(b, dests, vec, n);
   bi_cache_collect(b, vec, dests, n);
}

/*
 * Emit and cache a split for a vector of a given bitsize. The vector may not be
 * composed of 32-bit words, but it will be split at 32-bit word boundaries.
 */
static void
bi_emit_cached_split(bi_builder *b, bi_index vec, unsigned bits)
{
   bi_emit_cached_split_i32(b, vec, DIV_ROUND_UP(bits, 32));
}

static void
bi_split_def(bi_builder *b, nir_def *def)
{
   bi_emit_cached_split(b, bi_def_index(def),
                        def->bit_size * def->num_components);
}

static bi_instr *
bi_emit_collect_to(bi_builder *b, bi_index dst, bi_index *chan, unsigned n)
{
   /* Special case: COLLECT of a single value is a scalar move */
   if (n == 1)
      return bi_mov_i32_to(b, dst, chan[0]);

   bi_instr *I = bi_collect_i32_to(b, dst, n);

   bi_foreach_src(I, i)
      I->src[i] = chan[i];

   bi_cache_collect(b, dst, chan, n);
   return I;
}

static bi_instr *
bi_collect_v2i32_to(bi_builder *b, bi_index dst, bi_index s0, bi_index s1)
{
   return bi_emit_collect_to(b, dst, (bi_index[]){s0, s1}, 2);
}

static bi_instr *
bi_collect_v3i32_to(bi_builder *b, bi_index dst, bi_index s0, bi_index s1,
                    bi_index s2)
{
   return bi_emit_collect_to(b, dst, (bi_index[]){s0, s1, s2}, 3);
}

static bi_index
bi_collect_v2i32(bi_builder *b, bi_index s0, bi_index s1)
{
   bi_index dst = bi_temp(b->shader);
   bi_collect_v2i32_to(b, dst, s0, s1);
   return dst;
}

static void
bi_split_i64_for_shadd(bi_builder *b, bi_index src, bi_index out[2])
{
   bi_index tmp[4] = {bi_null(), bi_null(), bi_null(), bi_null()};
   bi_emit_split_i32(b, tmp, src, 2);
   out[0] = tmp[0];
   out[1] = tmp[1];
}

static bi_index
bi_materialize_i64_for_shadd(bi_builder *b, bi_index src)
{
   bi_index components[2] = {bi_null(), bi_null()};
   bi_split_i64_for_shadd(b, src, components);

   return bi_collect_v2i32(b, components[0], components[1]);
}

static inline bi_instr *
bi_f32_to_f16_to(bi_builder *b, bi_index dest, bi_index src)
{
   /* Use V2F32_TO_V2F16 on Bifrost, FADD otherwise */
   if (b->shader->arch < 9)
      return bi_v2f32_to_v2f16_to(b, dest, src, src);

   assert(dest.swizzle != BI_SWIZZLE_H01);

   /* FADD with -0 and force convertion to F16 on Valhall and later. Negative
    * zero is used to preserve signed zero, since 0 + -0 = 0 and -0 + -0 = -0.
    */
   bi_instr *I =  bi_fadd_f32_to(b, dest, src, bi_negzero());

   /* The builder defaults to 32-bit rounding mode */
   I->round = bi_round_mode(b->shader, 16);

   return I;
}

/* auto, 64-bit omitted */
static enum bi_register_format
bi_reg_fmt_for_nir(nir_alu_type T)
{
   switch (T) {
   case nir_type_float16:
      return BI_REGISTER_FORMAT_F16;
   case nir_type_float32:
      return BI_REGISTER_FORMAT_F32;
   case nir_type_int16:
      return BI_REGISTER_FORMAT_S16;
   case nir_type_uint16:
      return BI_REGISTER_FORMAT_U16;
   case nir_type_int32:
      return BI_REGISTER_FORMAT_S32;
   case nir_type_uint32:
      return BI_REGISTER_FORMAT_U32;
   default:
      UNREACHABLE("Invalid type for register format");
   }
}

static bool
va_is_valid_const_narrow_index(bi_index idx)
{
   if (idx.type != BI_INDEX_CONSTANT)
      return false;

   unsigned index = pan_res_handle_get_index(idx.value);
   unsigned table_index = pan_res_handle_get_table(idx.value);

   return index < 1024 && va_is_valid_const_table(table_index);
}

/* Checks if the _IMM variant of an intrinsic can be used, returning in imm the
 * immediate to be used (which applies even if _IMM can't be used) */

static bool
bi_is_intr_immediate(nir_intrinsic_instr *instr, unsigned *immediate,
                     unsigned max)
{
   nir_src *offset = nir_get_io_offset_src(instr);

   if (!nir_src_is_const(*offset))
      return false;

   *immediate = nir_intrinsic_base(instr) + nir_src_as_uint(*offset);
   return (*immediate) < max;
}

static bool
bi_is_imm_desc_handle(bi_builder *b, nir_intrinsic_instr *instr,
                      uint32_t *immediate, unsigned max)
{
   nir_src *offset = nir_get_io_offset_src(instr);

   if (!nir_src_is_const(*offset))
      return false;

   if (b->shader->arch >= 9) {
      uint32_t res_handle =
         nir_intrinsic_base(instr) + nir_src_as_uint(*offset);
      uint32_t table_index = pan_res_handle_get_table(res_handle);
      uint32_t res_index = pan_res_handle_get_index(res_handle);

      *immediate = res_handle;

      if (!va_is_valid_const_table(table_index) || res_index >= max)
         return false;

      return true;
   }

   return bi_is_intr_immediate(instr, immediate, max);
}

static bool
bi_is_imm_var_desc_handle(bi_builder *b, nir_intrinsic_instr *instr,
                          uint32_t *immediate)
{
   unsigned max = b->shader->arch >= 9 ? 256 : 20;

   return bi_is_imm_desc_handle(b, instr, immediate, max);
}

bi_instr *bi_make_vec_to(bi_builder *b, bi_index final_dst, bi_index *src,
                         unsigned *channel, unsigned count, unsigned bitsize);

/* Bifrost's load instructions lack a component offset despite operating in
 * terms of vec4 slots. Usually I/O vectorization avoids nonzero components,
 * but they may be unavoidable with separate shaders in use. To solve this, we
 * lower to a larger load and an explicit copy of the desired components. */

static void
bi_copy_component(bi_builder *b, nir_intrinsic_instr *instr, bi_index tmp)
{
   unsigned component = nir_intrinsic_component(instr);
   unsigned nr = instr->num_components;
   unsigned total = nr + component;
   unsigned bitsize = instr->def.bit_size;

   assert(total <= 4 && "should be vec4");
   bi_emit_cached_split(b, tmp, total * bitsize);

   if (component == 0)
      return;

   bi_index srcs[] = {tmp, tmp, tmp};
   unsigned channels[] = {component, component + 1, component + 2};

   bi_make_vec_to(b, bi_def_index(&instr->def), srcs, channels, nr,
                  instr->def.bit_size);
}

static void
bi_emit_load_attr(bi_builder *b, nir_intrinsic_instr *intr)
{
   assert(intr->intrinsic == nir_intrinsic_load_attr_pan);
   nir_alu_type dst_fmt = nir_intrinsic_dest_type(intr);

   bi_index vertex_id = bi_src_index(&intr->src[0]);
   bi_index instance_id = bi_src_index(&intr->src[1]);
   enum bi_register_format regfmt =
      dst_fmt == 32 ? BI_REGISTER_FORMAT_AUTO
                    : bi_reg_fmt_for_nir(dst_fmt);

   const enum bi_vecsize vecsize = intr->num_components - 1;

   /* Check if the index can fit in LEA_ATTR_IMM */
   uint32_t imm_res = 0;
   bool use_imm_form = false;
   if (nir_src_is_const(intr->src[2])) {
      imm_res = nir_src_as_uint(intr->src[2]);
      use_imm_form = pan_res_handle_get_index(imm_res) < 0x10;
   }

   bi_index dest = bi_def_index(&intr->def);
   if (use_imm_form) {
      bi_instr *I = bi_ld_attr_imm_to(b, dest, vertex_id, instance_id,
                                      regfmt, vecsize,
                                      pan_res_handle_get_index(imm_res));
      if (b->shader->arch >= 9)
         I->table = va_res_fold_table_idx(pan_res_handle_get_table(imm_res));
   } else {
      bi_index res = bi_src_index(&intr->src[2]);
      bi_ld_attr_to(b, dest, vertex_id, instance_id, res, regfmt, vecsize);
   }
   bi_split_def(b, &intr->def);
}

static void
bi_emit_lea_attr(bi_builder *b, nir_intrinsic_instr *intr)
{
   assert(intr->intrinsic == nir_intrinsic_lea_attr_pan);
   const nir_alu_type src_fmt = nir_intrinsic_src_type(intr);

   if (b->shader->arch < 9 &&
       b->shader->idvs == BI_IDVS_POSITION &&
       nir_intrinsic_desc_set(intr) == BI_TABLE_NONE &&
       nir_src_is_zero(intr->src[0])) {
      /* Bifrost position shaders have a fast path */
      assert(nir_src_is_zero(intr->src[0]));
      assert(src_fmt == nir_type_float32);
      unsigned regfmt = BI_REGISTER_FORMAT_F32;
      unsigned identity = (b->shader->arch == 6) ? 0x688 : 0;
      unsigned snap4 = 0x5E;
      uint32_t format = identity | (snap4 << 12) | (regfmt << 24);
      bi_collect_v3i32_to(b, bi_def_index(&intr->def),
                          bi_preload(b, BI_PRELOAD_POS_RESULT_PTR_LO),
                          bi_preload(b, BI_PRELOAD_POS_RESULT_PTR_HI),
                          bi_imm_u32(format));
      return;
   }

   bi_index vertex_id = bi_src_index(&intr->src[1]);
   bi_index instance_id = bi_src_index(&intr->src[2]);
   enum bi_register_format regfmt =
      src_fmt == 32 ? BI_REGISTER_FORMAT_AUTO
                    : bi_reg_fmt_for_nir(src_fmt);

   /* Check if the index can fit in LEA_ATTR_IMM */
   uint32_t imm_res = 0;
   bool use_imm_form = false;
   if (nir_src_is_const(intr->src[0])) {
      imm_res = nir_src_as_uint(intr->src[0]);
      use_imm_form = pan_res_handle_get_index(imm_res) < 0x10;
   }

   bi_index address = bi_def_index(&intr->def);
   if (use_imm_form) {
      bi_instr *I = bi_lea_attr_imm_to(b, address, vertex_id, instance_id,
                                       regfmt,
                                       pan_res_handle_get_index(imm_res));
      if (b->shader->arch >= 9)
         I->table = va_res_fold_table_idx(pan_res_handle_get_table(imm_res));
      else
         I->table = nir_intrinsic_desc_set(intr);
   } else {
      bi_index res = bi_src_index(&intr->src[0]);
      bi_instr *I = bi_lea_attr_to(b, address, vertex_id, instance_id, res,
                                   regfmt);
      if (b->shader->arch < 9)
         I->table = nir_intrinsic_desc_set(intr);
   }
   bi_split_def(b, &intr->def);
}

static void
bi_emit_lea_buf(bi_builder *b, nir_intrinsic_instr *intr)
{
   assert(intr->intrinsic == nir_intrinsic_lea_buf_pan);
   assert(b->shader->arch >= 9);
   bi_index index = bi_src_index(&intr->src[1]);

   uint32_t imm_res;
   bool use_imm_form = false;
   if (nir_src_is_const(intr->src[0])) {
      imm_res = nir_src_as_uint(intr->src[0]);
      uint32_t table_index = pan_res_handle_get_table(imm_res);
      uint32_t res_index = pan_res_handle_get_index(imm_res);
      use_imm_form = va_is_valid_const_table(table_index) && res_index < 256;
   }

   bi_index address = bi_def_index(&intr->def);
   if (use_imm_form) {
      bi_instr *I = bi_lea_buf_imm_to(b, address, index);
      I->table = va_res_fold_table_idx(pan_res_handle_get_table(imm_res));
      I->index = pan_res_handle_get_index(imm_res);
   } else {
      bi_index res = bi_src_index(&intr->src[0]);
      bi_lea_buf_to(b, address, index, res);
   }
   bi_split_def(b, &intr->def);
}

static enum bi_sample
bi_sample_from_nir(enum pan_bi_sample_loc loc)
{
   switch (loc) {
   case PAN_SAMPLE_LOC_CENTER:   return BI_SAMPLE_CENTER;
   case PAN_SAMPLE_LOC_CENTROID: return BI_SAMPLE_CENTROID;
   case PAN_SAMPLE_LOC_SAMPLE:   return BI_SAMPLE_SAMPLE;
   case PAN_SAMPLE_LOC_EXPLICIT: return BI_SAMPLE_EXPLICIT;
   }
   UNREACHABLE("Invalid sample loc");
   return BI_SAMPLE_CENTER;
}

static void
bi_emit_load_var(bi_builder *b, nir_intrinsic_instr *intr)
{
   assert(intr->intrinsic == nir_intrinsic_load_var_pan ||
          intr->intrinsic == nir_intrinsic_load_var_flat_pan);
   const bool flat = intr->intrinsic == nir_intrinsic_load_var_flat_pan;

   enum bi_sample sample = BI_SAMPLE_CENTER;
   bi_index src0 = bi_null();

   const nir_alu_type dest_type = nir_intrinsic_dest_type(intr);
   ASSERTED const nir_alu_type base_type = nir_alu_type_get_base_type(dest_type);
   const unsigned sz = nir_alu_type_get_type_size(dest_type);
   assert(intr->def.bit_size == sz);
   enum bi_register_format regfmt;

   if (flat) {
      b->shader->info.bifrost->uses_flat_shading = true;

      /* Flat loading with i16/u16 is not encodable */
      assert(base_type == nir_type_float || sz == 32);
      regfmt = bi_reg_fmt_for_nir(dest_type);
   } else {
      sample = bi_sample_from_nir(nir_intrinsic_flags(intr));
      src0 = bi_src_index(&intr->src[1]);
      if (sample == BI_SAMPLE_CENTER)
         src0 = bi_dontcare(b);

      /* Smooth ints don't exist */
      assert(base_type == nir_type_float);
      regfmt = (sz == 16) ? BI_REGISTER_FORMAT_F16 : BI_REGISTER_FORMAT_F32;
   }

   const enum bi_vecsize vecsize = intr->num_components - 1;
   bi_index dest = bi_def_index(&intr->def);

   uint32_t imm_res = 0;
   bool use_imm_form = false;
   if (nir_src_is_const(intr->src[0])) {
      imm_res = nir_src_as_uint(intr->src[0]);
      if (b->shader->arch >= 9) {
         uint32_t table_index = pan_res_handle_get_table(imm_res);
         uint32_t res_index = pan_res_handle_get_index(imm_res);
         use_imm_form = va_is_valid_const_table(table_index) &&
                        res_index < 256;
      } else {
         use_imm_form = imm_res < 20;
      }
   }

   if (use_imm_form) {
      bi_instr *I;
      if (flat) {
         I = bi_ld_var_flat_imm_to(b, dest, BI_FUNCTION_NONE, regfmt, vecsize,
                                   pan_res_handle_get_index(imm_res));
      } else {
         I = bi_ld_var_imm_to(b, dest, src0, regfmt, sample, BI_UPDATE_STORE,
                              vecsize, pan_res_handle_get_index(imm_res));
      }

      if (b->shader->arch >= 9)
         I->table = va_res_fold_table_idx(pan_res_handle_get_table(imm_res));
   } else {
      bi_index res = bi_src_index(&intr->src[0]);
      if (flat) {
         bi_ld_var_flat_to(b, dest, res, BI_FUNCTION_NONE, regfmt, vecsize);
      } else {
         bi_ld_var_to(b, dest, src0, res, regfmt, sample,
                      BI_UPDATE_STORE, vecsize);
      }
   }
   bi_split_def(b, &intr->def);
}

static void
bi_emit_load_var_buf(bi_builder *b, nir_intrinsic_instr *intr)
{
   assert(intr->intrinsic == nir_intrinsic_load_var_buf_pan ||
          intr->intrinsic == nir_intrinsic_load_var_buf_flat_pan);

   const unsigned arch = b->shader->arch;

   /* These are only available on Valhall+ */
   assert(arch >= 9);

   const bool flat = intr->intrinsic == nir_intrinsic_load_var_buf_flat_pan;
   const nir_alu_type src_type = nir_intrinsic_src_type(intr);
   ASSERTED const nir_alu_type base_type = nir_alu_type_get_base_type(src_type);
   const nir_alu_type src_sz = nir_alu_type_get_type_size(src_type);
   const unsigned sz = intr->def.bit_size;
   assert(src_sz == 16 || src_sz == 32);
   assert(sz == 16 || sz == 32);

   enum bi_sample sample = BI_SAMPLE_CENTER;
   bi_index src0 = bi_null();

   if (flat) {
      /* The source is not used for flat loads but we still need to encode
       * something.
       */
      src0 = bi_zero();

      /* Gather info as we go */
      b->shader->info.bifrost->uses_flat_shading = true;
   } else {
      sample = bi_sample_from_nir(nir_intrinsic_flags(intr));
      src0 = bi_src_index(&intr->src[1]);
      if (sample == BI_SAMPLE_CENTER)
         src0 = bi_dontcare(b);
   }

   enum bi_source_format source_format;
   enum bi_register_format regfmt;
   if (flat) {
      /* conversion MUST be a noop for int varyings to work correctly */
      assert(base_type == nir_type_float || src_sz == sz);
      /* integer regfmt are not supported by LD_VAR_BUF, but using float
       * src_types for integers is okay if the source_format is flat and uses
       * the same bit size.  The conversion is a no-op. */
      regfmt = (sz == 16) ? BI_REGISTER_FORMAT_F16 : BI_REGISTER_FORMAT_F32;
      source_format = (src_sz == 16) ? BI_SOURCE_FORMAT_FLAT16 :
                                       BI_SOURCE_FORMAT_FLAT32;
   } else {
      /* Smooth ints don't exist */
      assert(base_type == nir_type_float);
      regfmt = (sz == 16) ? BI_REGISTER_FORMAT_F16 : BI_REGISTER_FORMAT_F32;
      source_format = (src_sz == 16) ? BI_SOURCE_FORMAT_F16 :
                                       BI_SOURCE_FORMAT_F32;
   }

   const enum bi_vecsize vecsize = intr->num_components - 1;
   bi_index dest = bi_def_index(&intr->def);

   uint32_t imm_offset = 0;
   bool use_imm_form = false;
   if (nir_src_is_const(intr->src[0])) {
      imm_offset = nir_src_as_uint(intr->src[0]);
      assert(imm_offset < pan_ld_var_buf_off_size(arch));

      use_imm_form = true;
   }

   /* On v14+, flat source formats are removed from LD_VAR_BUF/LD_VAR_BUF_IMM,
    * so flat buffer varyings must use the dedicated LD_VAR_BUF_FLAT*.
    */
   if (use_imm_form) {
      if (arch >= 14 && flat) {
         bi_ld_var_buf_flat_imm_to(b, dest, regfmt, vecsize, imm_offset);
      } else {
         bi_ld_var_buf_imm_to(b, sz, dest, src0, regfmt, sample, source_format,
                           BI_UPDATE_STORE, vecsize, imm_offset);
      }
   } else {
      bi_index offset = bi_src_index(&intr->src[0]);
      if (arch >= 14 && flat) {
         bi_ld_var_buf_flat_to(b, dest, offset, regfmt, vecsize);
      } else {
         bi_ld_var_buf_to(b, sz, dest, src0, offset, regfmt, sample,
                          source_format, BI_UPDATE_STORE, vecsize);
      }
   }

   /* LD_VAR_BUF_FLAT* only support register formats F16 and F32. */
   assert(
      arch < 14 || !flat ||
      (regfmt == BI_REGISTER_FORMAT_F16 || regfmt == BI_REGISTER_FORMAT_F32));

   bi_split_def(b, &intr->def);
}

bi_instr *
bi_make_vec_to(bi_builder *b, bi_index dst, bi_index *src, unsigned *channel,
               unsigned count, unsigned bitsize)
{
   assert(DIV_ROUND_UP(count * bitsize, 32) <= BI_MAX_SRCS &&
          "unnecessarily large vector should have been lowered");

   assert(count <= BI_MAX_VEC);
   bi_index srcs[BI_MAX_VEC];

   if (bitsize == 64) {
      for (unsigned i = 0; i < count; i++) {
         const unsigned c = channel ? channel[i] : 0;
         srcs[i * 2 + 0] = bi_extract(b, src[i], c * 2 + 0);
         srcs[i * 2 + 1] = bi_extract(b, src[i], c * 2 + 1);
      }
      return bi_emit_collect_to(b, dst, srcs, count * 2);
   } else if (bitsize == 32) {
      for (unsigned i = 0; i < count; i++) {
         const unsigned c = channel ? channel[i] : 0;
         srcs[i] = bi_extract(b, src[i], c);
      }
      return bi_emit_collect_to(b, dst, srcs, count);
   } else if (bitsize == 16) {
      for (unsigned i = 0; i < count; i++) {
         const unsigned c = channel ? channel[i] : 0;
         srcs[i] = bi_half(bi_extract(b, src[i], c >> 1), c & 1);
      }

      for (unsigned i = count; i < align(count, 2); i++)
         srcs[i] = bi_imm_u16(0);

      for (unsigned i = 0; i < count; i += 2)
         srcs[i / 2] =  bi_mkvec_v2i16(b, srcs[i], srcs[i + 1]);

      return bi_emit_collect_to(b, dst, srcs, DIV_ROUND_UP(count, 2));
   } else if (bitsize == 8) {
      for (unsigned i = 0; i < count; i++) {
         const unsigned c = channel ? channel[i] : 0;
         srcs[i] = bi_byte(bi_extract(b, src[i], c >> 2), c & 3);
      }

      for (unsigned i = count; i < align(count, 4); i++)
         srcs[i] = bi_imm_u8(0);

      for (unsigned i = 0; i < count; i += 4) {
         srcs[i / 4] =  bi_mkvec_v4i8(b, srcs[i], srcs[i + 1],
                                      srcs[i + 2], srcs[i + 3]);
      }

      return bi_emit_collect_to(b, dst, srcs, DIV_ROUND_UP(count, 4));
   } else {
      UNREACHABLE("Unsupported bit size");
   }
}

static inline bi_instr *
bi_load_ubo_to(bi_builder *b, unsigned bitsize, bi_index dest0, bi_index src0,
               bi_index src1)
{
   bi_instr *I;

   if (b->shader->arch >= 9) {
      I = bi_ld_pka_to(b, bitsize, dest0, src0, src1);
      I->seg = BI_SEG_UBO;
   } else {
      I = bi_load_to(b, bitsize, dest0, src0, src1, BI_SEG_UBO, 0);
   }

   bi_emit_cached_split(b, dest0, bitsize);
   return I;
}

static void
bi_load_sample_id_to(bi_builder *b, bi_index dst)
{
   /* v15 no longer passes the sample ID, only the coverage. Shading per sample that is the bit
    * of the sample. Otherwise this is the first sample covered, and 0 without coverage. */
   if (b->shader->arch >= 15) {
      bi_index coverage = bi_u16_to_u32(
         b, bi_half(bi_preload(b, BI_PRELOAD_RASTERIZER_COVERAGE), false));
      bi_index ctz = bi_clz_u32(b, bi_bitrev_i32(b, coverage), false);
      bi_lshift_and_i32_to(b, dst, ctz, bi_imm_u32(0x1f), bi_imm_u8(0));
      return;
   }

   /* r61[16:23] contains the sampleID, mask it out. Upper bits
    * seem to read garbage (despite being architecturally defined
    * as zero), so use a 5-bit mask instead of 8-bits */

   bi_rshift_and_i32_to(b, dst, bi_preload(b, BI_PRELOAD_SAMPLE_ID),
                        bi_imm_u32(0x1f), bi_imm_u8(16), false);
}

static bi_index
bi_load_sample_id(bi_builder *b)
{
   bi_index sample_id = bi_temp(b->shader);
   bi_load_sample_id_to(b, sample_id);
   return sample_id;
}

static bi_index
bi_pixel_indices(bi_builder *b, unsigned rt, unsigned sample)
{
   /* We want to load the current pixel. */
   struct bifrost_pixel_indices pix = {
      .y = BIFROST_CURRENT_PIXEL,
      .rt = rt,
      .sample = sample,
   };

   uint32_t indices_u32 = 0;
   memcpy(&indices_u32, &pix, sizeof(indices_u32));
   return bi_imm_u32(indices_u32);
}

/* Source color is passed through r0-r3, or r4-r7 for the second source when
 * dual-source blending. Preload the corresponding vector.
 */
static void
bi_emit_load_blend_input(bi_builder *b, nir_intrinsic_instr *instr)
{
   nir_io_semantics sem = nir_intrinsic_io_semantics(instr);
   unsigned size = nir_alu_type_get_type_size(nir_intrinsic_dest_type(instr));
   assert(size == 16 || size == 32);

   bi_index srcs[4];
   switch (sem.dual_source_blend_index) {
   case 0:
      srcs[0] = bi_preload(b, BI_PRELOAD_BLEND_SRC0_C0);
      srcs[1] = bi_preload(b, BI_PRELOAD_BLEND_SRC0_C1);
      srcs[2] = bi_preload(b, BI_PRELOAD_BLEND_SRC0_C2);
      srcs[3] = bi_preload(b, BI_PRELOAD_BLEND_SRC0_C3);
      break;
   case 1:
      srcs[0] = bi_preload(b, BI_PRELOAD_BLEND_SRC1_C0);
      srcs[1] = bi_preload(b, BI_PRELOAD_BLEND_SRC1_C1);
      srcs[2] = bi_preload(b, BI_PRELOAD_BLEND_SRC1_C2);
      srcs[3] = bi_preload(b, BI_PRELOAD_BLEND_SRC1_C3);
      break;
   }

   bi_emit_collect_to(b, bi_def_index(&instr->def), srcs, size == 32 ? 4 : 2);
}

static bi_index
bi_src_color_vec4(bi_builder *b, nir_src *src, nir_alu_type T)
{
   unsigned num_components = nir_src_num_components(*src);
   bi_index base = bi_src_index(src);

   /* short-circuit the common case */
   if (num_components == 4)
      return base;

   unsigned size = nir_alu_type_get_type_size(T);
   assert(size == 16 || size == 32);

   bi_index src_vals[4];

   unsigned i;
   for (i = 0; i < num_components; i++)
      src_vals[i] = bi_extract(b, base, i);

   for (; i < 3; i++)
      src_vals[i] = (size == 16) ? bi_imm_f16(0.0) : bi_imm_f32(0.0);
   src_vals[3] = (size == 16) ? bi_imm_f16(1.0) : bi_imm_f32(1.0);
   bi_index temp = bi_temp(b->shader);
   bi_make_vec_to(b, temp, src_vals, NULL, 4, size);
   return temp;
}

static unsigned
bi_is_zs(unsigned location)
{
   return location == FRAG_RESULT_DEPTH || location == FRAG_RESULT_STENCIL;
}

static void
bi_emit_load_ubo(bi_builder *b, nir_intrinsic_instr *instr)
{
   nir_src *offset = nir_get_io_offset_src(instr);

   bool offset_is_const = nir_src_is_const(*offset);
   bi_index dyn_offset = bi_src_index(offset);
   uint32_t const_offset = offset_is_const ? nir_src_as_uint(*offset) : 0;

   bi_load_ubo_to(b, instr->num_components * instr->def.bit_size,
                  bi_def_index(&instr->def),
                  offset_is_const ? bi_imm_u32(const_offset) : dyn_offset,
                  bi_src_index(&instr->src[0]));
}

static void
bi_emit_load_push_constant(bi_builder *b, nir_intrinsic_instr *instr)
{
   assert(!b->shader->inputs->fau.pushable_ubos &&
          "can't mix push constant forms");

   nir_src *offset = &instr->src[0];
   assert(!nir_intrinsic_base(instr) && "base must be zero");
   assert(!nir_intrinsic_range(instr) && "range must be zero");
   assert(nir_src_is_const(*offset) && "no indirect push constants");
   uint32_t base = nir_src_as_uint(*offset);
   assert((base & 3) == 0 && "unaligned push constants");

   unsigned bits = instr->def.bit_size * instr->def.num_components;

   unsigned n = DIV_ROUND_UP(bits, 32);
   assert(n <= 4);
   bi_index channels[4] = {bi_null()};

   for (unsigned i = 0; i < n; ++i) {
      unsigned word = (base >> 2) + i;

      channels[i] = bi_fau(BIR_FAU_UNIFORM | (word >> 1), word & 1);
   }

   bi_emit_collect_to(b, bi_def_index(&instr->def), channels, n);

   ASSERTED struct pan_fau_layout *fau = b->shader->info.fau;
   assert((base / 4) + n <= fau->reserved);
}

/* Split a 32/64-bit address into low and high parts. 64-bit addresses are
 * checked to be split and cached. 64-bit address happens on `store_scratch`
 * produced by `nir_lower_vars_to_scratch`
 */

static void
bi_addr_split(bi_builder *b, nir_src *src, bi_index *addr_lo, bi_index *addr_hi)
{
   bi_index addr = bi_src_index(src);
   if (nir_src_bit_size(*src) == 32) {
      *addr_lo = addr;
      *addr_hi = bi_zero();
      return;
   }
   bi_index *components = _mesa_hash_table_u64_search(b->shader->allocated_vec,
                                                      bi_index_to_key(addr));
   if (components == NULL) {
      bi_emit_cached_split(b, addr, 64);
   }
   *addr_lo = bi_extract(b, addr, 0);
   *addr_hi = bi_extract(b, addr, 1);
}

static void
bi_handle_segment(bi_builder *b, bi_index *addr_lo, bi_index *addr_hi,
                  enum bi_seg seg, int16_t *offset)
{
   /* Not needed on Bifrost or for global accesses */
   if (b->shader->arch < 9 || seg == BI_SEG_NONE)
      return;

   /* There is no segment modifier on Valhall. Instead, we need to
    * emit the arithmetic ourselves. We do have an offset
    * available, which saves an instruction for constant offsets.
    */
   bool wls = (seg == BI_SEG_WLS);
   assert(wls || (seg == BI_SEG_TL));

   enum bir_fau fau = wls ? BIR_FAU_WLS_PTR : BIR_FAU_TLS_PTR;

   bi_index base_lo = bi_fau(fau, false);

   if (offset && addr_lo->type == BI_INDEX_CONSTANT &&
       addr_lo->value == (int16_t)addr_lo->value) {
      *offset = addr_lo->value;
      *addr_lo = base_lo;
   } else {
      *addr_lo = bi_iadd_u32(b, base_lo, *addr_lo, false);
   }

   /* Do not allow overflow for WLS or TLS */
   *addr_hi = bi_fau(fau, true);
}

/* PAN_G2_BDA_PUSH bit 9: a workgroup memory address x + constant is accessed as wls_ptr + x
 * with the constant as the message's own offset, so accesses around one x share one address.
 * The sum of the low words wraps while the offset is added to all 64 bits: with x "negative"
 * the result is still right because the driver keeps the low word of wls_ptr at or above
 * PAN_G2_WLS_MIN_LO, which is more than the largest offset. */
static void
bi_split_shared_offset(bi_builder *b, nir_src *src, bi_index *addr_lo,
                       int16_t *offset)
{
   if (b->shader->arch != 15 || b->shader->stage != MESA_SHADER_COMPUTE ||
       !(pan_g2_bda_push() & BITFIELD_BIT(9)) || nir_src_bit_size(*src) != 32)
      return;

   nir_scalar addr = nir_scalar_chase_movs(nir_get_scalar(src->ssa, 0));
   if (!nir_scalar_is_alu(addr) || nir_scalar_alu_op(addr) != nir_op_iadd)
      return;

   for (unsigned i = 0; i < 2; i++) {
      nir_scalar c = nir_scalar_chase_alu_src(addr, i);
      nir_scalar x = nir_scalar_chase_alu_src(addr, 1 - i);

      if (nir_scalar_is_const(c) && !nir_scalar_is_const(x) &&
          nir_scalar_as_uint(c) < PAN_G2_WLS_MIN_LO &&
          x.def->num_components == 1) {
         *offset = nir_scalar_as_uint(c);
         *addr_lo = bi_get_index(x.def->index);
         return;
      }
   }
}

static void
bi_emit_load(bi_builder *b, nir_intrinsic_instr *instr, enum bi_seg seg,
             enum va_memory_access mem_access)
{
   int16_t offset = 0;
   unsigned bits = instr->num_components * instr->def.bit_size;
   bi_index dest = bi_def_index(&instr->def);
   bi_index addr_lo, addr_hi;
   bi_addr_split(b, &instr->src[0], &addr_lo, &addr_hi);

   /* PAN_G2_ISEL bit 7: a pointer put together from two 32-bit words with a small constant
    * added to the low one (Xenia/DXC RawBufferLoad(ptr + imm)) is read with the constant as
    * the load's own offset. The two words are then usually a uniform pair the load reads
    * directly, without an add and two moves. Like PAN_G2_BDA_PUSH this takes the add as not
    * wrapping: the load adds the offset to all 64 bits. */
   if (b->shader->arch >= 15 && (pan_g2_isel() & 128) && seg == BI_SEG_NONE &&
       nir_src_bit_size(instr->src[0]) == 64) {
      nir_scalar addr = nir_scalar_chase_movs(nir_get_scalar(instr->src[0].ssa, 0));

      if (nir_scalar_is_alu(addr) &&
          nir_scalar_alu_op(addr) == nir_op_pack_64_2x32_split) {
         nir_scalar lo = nir_scalar_chase_alu_src(addr, 0);

         if (nir_scalar_is_alu(lo) && nir_scalar_alu_op(lo) == nir_op_iadd) {
            for (unsigned i = 0; i < 2; i++) {
               nir_scalar c = nir_scalar_chase_alu_src(lo, i);
               nir_scalar x = nir_scalar_chase_alu_src(lo, 1 - i);

               bi_index xi = bi_get_index(x.def->index);

               if (nir_scalar_is_const(c) && nir_scalar_as_uint(c) < 0x8000 &&
                   (x.def->num_components == 1 ||
                    _mesa_hash_table_u64_search(b->shader->allocated_vec,
                                                bi_index_to_key(xi)))) {
                  offset = nir_scalar_as_uint(c);
                  addr_lo = bi_extract(b, xi, x.comp);
                  break;
               }
            }
         }
      }
   }

   if (seg == BI_SEG_WLS)
      bi_split_shared_offset(b, &instr->src[0], &addr_lo, &offset);

   bi_handle_segment(b, &addr_lo, &addr_hi, seg, &offset);

   bi_instr *I = bi_load_to(b, bits, dest, addr_lo, addr_hi, seg, offset);
   I->mem_access = mem_access;
   bi_emit_cached_split(b, dest, bits);
}

static bi_instr *
bi_emit_store(bi_builder *b, nir_intrinsic_instr *instr, enum bi_seg seg,
              enum va_memory_access mem_access)
{
   /* Require contiguous masks, gauranteed by nir_lower_wrmasks */
   assert(nir_intrinsic_write_mask(instr) ==
          BITFIELD_MASK(instr->num_components));

   int16_t offset = 0;
   bi_index addr_lo, addr_hi;
   nir_src addr = instr->src[1];

   /* PAN_G2_ISEL2 bit 6: a constant added to a 64-bit address goes into the store */
   if (b->shader->arch == 15 && (pan_g2_isel2() & BITFIELD_BIT(6)) && seg == BI_SEG_NONE &&
       nir_src_bit_size(addr) == 64) {
      nir_scalar sum = nir_scalar_chase_movs(nir_get_scalar(addr.ssa, 0));

      if (nir_scalar_is_alu(sum) && nir_scalar_alu_op(sum) == nir_op_iadd) {
         for (unsigned i = 0; i < 2; i++) {
            nir_scalar c = nir_scalar_chase_alu_src(sum, i);
            nir_scalar x = nir_scalar_chase_alu_src(sum, 1 - i);

            if (nir_scalar_is_const(c) && nir_scalar_as_int(c) >= INT16_MIN &&
                nir_scalar_as_int(c) <= INT16_MAX && x.def->num_components == 1) {
               offset = nir_scalar_as_int(c);
               addr = nir_src_for_ssa(x.def);
               break;
            }
         }
      }
   }
   bi_addr_split(b, &addr, &addr_lo, &addr_hi);

   if (seg == BI_SEG_WLS)
      bi_split_shared_offset(b, &instr->src[1], &addr_lo, &offset);

   bi_handle_segment(b, &addr_lo, &addr_hi, seg, &offset);

   bi_instr *I =
      bi_store(b, instr->num_components * nir_src_bit_size(instr->src[0]),
               bi_src_index(&instr->src[0]), addr_lo, addr_hi, seg, offset);
   I->mem_access = mem_access;
   return I;
}

/* Exchanges the staging register with memory */

static void
bi_emit_axchg_to(bi_builder *b, bi_index dst, bi_index addr, nir_src *arg,
                 enum bi_seg seg)
{
   assert(seg == BI_SEG_NONE || seg == BI_SEG_WLS);

   unsigned sz = nir_src_bit_size(*arg);
   assert(sz == 32 || sz == 64);

   bi_index data = bi_src_index(arg);

   bi_index addr_hi = (seg == BI_SEG_WLS) ? bi_zero() : bi_extract(b, addr, 1);

   if (b->shader->arch >= 9)
      bi_handle_segment(b, &addr, &addr_hi, seg, NULL);
   else if (seg == BI_SEG_WLS)
      addr_hi = bi_zero();

   bi_axchg_to(b, sz, dst, data, bi_extract(b, addr, 0), addr_hi, seg);
}

/* Exchanges the second staging register with memory if comparison with first
 * staging register passes */

static void
bi_emit_acmpxchg_to(bi_builder *b, bi_index dst, bi_index addr, nir_src *arg_1,
                    nir_src *arg_2, enum bi_seg seg)
{
   assert(seg == BI_SEG_NONE || seg == BI_SEG_WLS);

   /* hardware is swapped from NIR */
   bi_index src0 = bi_src_index(arg_2);
   bi_index src1 = bi_src_index(arg_1);

   unsigned sz = nir_src_bit_size(*arg_1);
   assert(sz == 32 || sz == 64);

   bi_index data_words[] = {
      bi_extract(b, src0, 0),
      sz == 32 ? bi_extract(b, src1, 0) : bi_extract(b, src0, 1),

      /* 64-bit */
      bi_extract(b, src1, 0),
      sz == 32 ? bi_extract(b, src1, 0) : bi_extract(b, src1, 1),
   };

   bi_index in = bi_temp(b->shader);
   bi_emit_collect_to(b, in, data_words, 2 * (sz / 32));
   bi_index addr_hi = (seg == BI_SEG_WLS) ? bi_zero() : bi_extract(b, addr, 1);

   if (b->shader->arch >= 9)
      bi_handle_segment(b, &addr, &addr_hi, seg, NULL);
   else if (seg == BI_SEG_WLS)
      addr_hi = bi_zero();

   bi_index out = bi_acmpxchg(b, sz, in, bi_extract(b, addr, 0), addr_hi, seg);
   bi_emit_cached_split(b, out, sz);

   bi_index inout_words[] = {bi_extract(b, out, 0),
                             sz == 64 ? bi_extract(b, out, 1) : bi_null()};

   bi_make_vec_to(b, dst, inout_words, NULL, sz / 32, 32);
}

static enum bi_atom_opc
bi_atom_opc_for_nir(nir_atomic_op op)
{
   /* clang-format off */
   switch (op) {
   case nir_atomic_op_iadd: return BI_ATOM_OPC_AADD;
   case nir_atomic_op_imin: return BI_ATOM_OPC_ASMIN;
   case nir_atomic_op_umin: return BI_ATOM_OPC_AUMIN;
   case nir_atomic_op_imax: return BI_ATOM_OPC_ASMAX;
   case nir_atomic_op_umax: return BI_ATOM_OPC_AUMAX;
   case nir_atomic_op_iand: return BI_ATOM_OPC_AAND;
   case nir_atomic_op_ior:  return BI_ATOM_OPC_AOR;
   case nir_atomic_op_ixor: return BI_ATOM_OPC_AXOR;
   case nir_atomic_op_xchg: return BI_ATOM_OPC_AXCHG;
   case nir_atomic_op_cmpxchg: return BI_ATOM_OPC_AXCHG;
   default: UNREACHABLE("Unexpected computational atomic");
   }
   /* clang-format on */
}

/* Optimized unary atomics are available with an implied #1 argument */

static bool
bi_promote_atom_c1(enum bi_atom_opc op, bi_index arg, enum bi_atom_opc *out)
{
   /* Check we have a compatible constant */
   if (arg.type != BI_INDEX_CONSTANT)
      return false;

   if (!(arg.value == 1 || (arg.value == -1 && op == BI_ATOM_OPC_AADD)))
      return false;

   /* Check for a compatible operation */
   switch (op) {
   case BI_ATOM_OPC_AADD:
      *out = (arg.value == 1) ? BI_ATOM_OPC_AINC : BI_ATOM_OPC_ADEC;
      return true;
   case BI_ATOM_OPC_ASMAX:
      *out = BI_ATOM_OPC_ASMAX1;
      return true;
   case BI_ATOM_OPC_AUMAX:
      *out = BI_ATOM_OPC_AUMAX1;
      return true;
   case BI_ATOM_OPC_AOR:
      *out = BI_ATOM_OPC_AOR1;
      return true;
   default:
      return false;
   }
}

static void
bi_emit_load_tex_to(bi_builder *b, bi_index dest, nir_intrinsic_instr *instr)
{
   bi_index coords = bi_src_index(&instr->src[0]);
   bi_index xy = bi_extract(b, coords, 0);
   bi_index zw = bi_extract(b, coords, 1);

   nir_src handle = instr->src[1];

   enum bi_register_format regfmt =
      bi_reg_fmt_for_nir(nir_intrinsic_dest_type(instr));
   enum bi_vecsize vecsize = instr->num_components - 1;

   if (b->shader->arch >= 9) {
      uint32_t imm_res = 0;
      bool use_imm_form = false;

      if (nir_src_is_const(handle)) {
         imm_res = nir_src_as_uint(handle);
         const unsigned table_index = pan_res_handle_get_table(imm_res);
         const unsigned res_index = pan_res_handle_get_index(imm_res);
         use_imm_form = va_is_valid_const_table(table_index) && res_index < 16;
      }

      if (use_imm_form) {
         bi_instr *I = bi_ld_tex_imm_to(b, dest, xy, zw, regfmt, vecsize,
                                        pan_res_handle_get_index(imm_res));
         I->table = va_res_fold_table_idx(pan_res_handle_get_table(imm_res));
      } else {
         bi_ld_tex_to(b, dest, xy, zw, bi_src_index(&handle), regfmt, vecsize);
      }
   } else {
      bi_ld_attr_tex_to(b, dest, xy, zw, bi_src_index(&handle), regfmt,
                        vecsize);
   }

   bi_split_def(b, &instr->def);
}

static void
bi_emit_lea_tex_to(bi_builder *b, bi_index dest, nir_intrinsic_instr *instr)
{
   bi_index coords = bi_src_index(&instr->src[0]);
   bi_index xy = bi_extract(b, coords, 0);
   bi_index zw = bi_extract(b, coords, 1);

   nir_src handle = instr->src[1];
   nir_alu_type src_type = nir_intrinsic_src_type(instr);
   enum bi_register_format type =
      src_type == 32 ? BI_REGISTER_FORMAT_AUTO : bi_reg_fmt_for_nir(src_type);

   if (b->shader->arch >= 9) {
      uint32_t imm_res = 0;
      bool use_imm_form = false;

      if (nir_src_is_const(handle)) {
         imm_res = nir_src_as_uint(handle);
         const unsigned table_index = pan_res_handle_get_table(imm_res);
         const unsigned res_index = pan_res_handle_get_index(imm_res);
         use_imm_form = va_is_valid_const_table(table_index) && res_index < 16;
      }

      if (use_imm_form) {
         bi_instr *I = bi_lea_tex_imm_to(b, dest, xy, zw, false,
                                         pan_res_handle_get_index(imm_res));
         I->table = va_res_fold_table_idx(pan_res_handle_get_table(imm_res));
      } else {
         bi_lea_tex_to(b, dest, xy, zw, bi_src_index(&handle), false);
      }
   } else {
      bi_instr *I = bi_lea_attr_tex_to(b, dest, xy, zw,
                                       bi_src_index(&handle), type);

      /* LEA_ATTR_TEX defaults to the secondary attribute table, but
       * our ABI has all images in the primary attribute table
       */
      I->table = BI_TABLE_ATTRIBUTE_1;
   }

   bi_emit_cached_split(b, dest, 3 * 32);
}

static void
bi_emit_load_cvt(bi_builder *b, bi_index dst, nir_intrinsic_instr *instr,
                 enum va_memory_access mem_access)
{
   bi_index addr = bi_src_index(&instr->src[0]);
   bi_index icd = bi_src_index(&instr->src[1]);

   bi_instr *I =
      bi_ld_cvt_to(b, dst, bi_extract(b, addr, 0), bi_extract(b, addr, 1), icd,
                   bi_reg_fmt_for_nir(nir_intrinsic_dest_type(instr)),
                   instr->def.num_components - 1);
   I->mem_access = mem_access;
   bi_emit_cached_split_i32(b, dst, instr->def.num_components);
}

static void
bi_emit_store_cvt(bi_builder *b, nir_intrinsic_instr *instr,
                  enum va_memory_access mem_access)
{
   bi_index value = bi_src_index(&instr->src[0]);
   bi_index addr = bi_src_index(&instr->src[1]);
   bi_index icd = bi_src_index(&instr->src[2]);

   const nir_alu_type src_type = nir_intrinsic_src_type(instr);
   enum bi_register_format regfmt;
   if (src_type == 32) {
      assert(nir_src_bit_size(instr->src[0]) == 32);
      regfmt = BI_REGISTER_FORMAT_AUTO;
   } else {
      assert(nir_src_bit_size(instr->src[0]) ==
             nir_alu_type_get_type_size(src_type));
      regfmt = bi_reg_fmt_for_nir(src_type);
   }

   bi_instr *I =
      bi_st_cvt(b, value, bi_extract(b, addr, 0), bi_extract(b, addr, 1), icd,
                regfmt, instr->num_components - 1);
   I->mem_access = mem_access;
}

static void
bi_emit_atomic_i64_to(bi_builder *b, bi_index dst, bi_index addr, bi_index arg,
                      nir_atomic_op op)
{
   enum bi_atom_opc opc = bi_atom_opc_for_nir(op);
   enum bi_atom_opc post_opc = opc;
   bool bifrost = b->shader->arch <= 8;

   /* ATOM_C.i64 takes a vector with {arg, coalesced}, ATOM_C1.i64 doesn't
    * take any vector but can still output in RETURN mode */
   bi_index tmp_dest = bifrost ? bi_temp(b->shader) : dst;
   unsigned sr_count = bifrost ? 4 : 2;

   /* Generate either ATOM or ATOM1 as required */
   if (bi_promote_atom_c1(opc, arg, &opc)) {
      bi_atom1_return_i64_to(b, tmp_dest, bi_extract(b, addr, 0),
                             bi_extract(b, addr, 1), opc, sr_count);
   } else {
      bi_atom_return_i64_to(b, tmp_dest, arg, bi_extract(b, addr, 0),
                            bi_extract(b, addr, 1), opc, sr_count);
   }

   if (bifrost) {
      /* Post-process it */
      bi_emit_cached_split(b, tmp_dest, 64 * 2);
      bi_atom_post_i64_to(b, dst, bi_extract(b, tmp_dest, 0),
                          bi_extract(b, tmp_dest, 2), post_opc);
      bi_emit_cached_split(b, dst, 64);
   }
}
static void
bi_emit_atomic_i32_to(bi_builder *b, bi_index dst, bi_index addr, bi_index arg,
                      nir_atomic_op op)
{
   enum bi_atom_opc opc = bi_atom_opc_for_nir(op);
   enum bi_atom_opc post_opc = opc;
   bool bifrost = b->shader->arch <= 8;

   /* ATOM_C.i32 takes a vector with {arg, coalesced}, ATOM_C1.i32 doesn't
    * take any vector but can still output in RETURN mode */
   bi_index tmp_dest = bifrost ? bi_temp(b->shader) : dst;
   unsigned sr_count = bifrost ? 2 : 1;

   /* Generate either ATOM or ATOM1 as required */
   if (bi_promote_atom_c1(opc, arg, &opc)) {
      bi_atom1_return_i32_to(b, tmp_dest, bi_extract(b, addr, 0),
                             bi_extract(b, addr, 1), opc, sr_count);
   } else {
      bi_atom_return_i32_to(b, tmp_dest, arg, bi_extract(b, addr, 0),
                            bi_extract(b, addr, 1), opc, sr_count);
   }

   if (bifrost) {
      /* Post-process it */
      bi_emit_cached_split_i32(b, tmp_dest, 2);
      bi_atom_post_i32_to(b, dst, bi_extract(b, tmp_dest, 0),
                          bi_extract(b, tmp_dest, 1), post_opc);
   }
}

static enum bi_varying_name
bi_varying_name_from_nir(enum pan_bi_varying_name name)
{
   switch (name) {
      case PAN_VARYING_NAME_POINT:  return BI_VARYING_NAME_POINT;
      case PAN_VARYING_NAME_FRAG_W: return BI_VARYING_NAME_FRAG_W;
      case PAN_VARYING_NAME_FRAG_Z: return BI_VARYING_NAME_FRAG_Z;
   }
   UNREACHABLE("Invalid varying name");
   return BI_VARYING_NAME_POINT;
}

static void
bi_emit_load_var_special_pan(bi_builder *b, nir_intrinsic_instr *instr)
{
   bi_index dst = bi_def_index(&instr->def);
   uint32_t flags_raw = nir_intrinsic_flags(instr);
   struct pan_bi_var_special_flags flags;
   memcpy(&flags, &flags_raw, sizeof(flags));

   enum bi_varying_name var_name = bi_varying_name_from_nir(flags.name);
   enum bi_sample sample = bi_sample_from_nir(flags.sample_loc);
   bi_index src0 = bi_src_index(&instr->src[0]);
   if (sample == BI_SAMPLE_CENTER)
      src0 = bi_dontcare(b);
   unsigned nr = instr->num_components;
   assert(instr->def.bit_size == 32);


   /* .explicit is not supported with frag_z */
   if (var_name == BI_VARYING_NAME_FRAG_Z)
      assert(sample != BI_SAMPLE_EXPLICIT);

   /* TODO: v10 adds BI_UPDATE_NONE and v14 introduces store/retrieve updates
    * and the barycentric coordinate special varying */
   bi_ld_var_special_to(
      b, dst, src0, BI_REGISTER_FORMAT_F32, sample, BI_UPDATE_CLOBBER,
      (enum bi_varying_name) var_name, nr - 1);
   bi_emit_cached_split_i32(b, dst, nr);
}

static void
bi_emit_ld_tile(bi_builder *b, nir_intrinsic_instr *instr)
{
   bi_index dest = bi_def_index(&instr->def);
   nir_alu_type T = nir_intrinsic_dest_type(instr);
   nir_io_semantics sem = nir_intrinsic_io_semantics(instr);
   enum bi_register_format regfmt = bi_reg_fmt_for_nir(T);
   unsigned size = instr->def.bit_size;
   unsigned nr = instr->num_components;

   bi_index pi = bi_src_index(&instr->src[0]);
   bi_index coverage = bi_src_index(&instr->src[1]);
   bi_index conversion = bi_src_index(&instr->src[2]);

   bi_instr *I = bi_ld_tile_to(b, dest, pi, coverage, conversion,
                               regfmt, nr - 1);
   I->z_stencil = bi_is_zs(sem.location);

   if (instr->intrinsic == nir_intrinsic_load_tile_res_pan)
      I->wait_resource = true;

   bi_emit_cached_split(b, dest, size * nr);
}

static void
bi_emit_st_tile(bi_builder *b, nir_intrinsic_instr *instr)
{
   nir_alu_type T = nir_intrinsic_src_type(instr);
   assert(!bi_is_zs(nir_intrinsic_io_semantics(instr).location));
   enum bi_register_format regfmt = bi_reg_fmt_for_nir(T);
   unsigned nr = instr->num_components;

   bi_index rgba = bi_src_index(&instr->src[0]);
   bi_index pi = bi_src_index(&instr->src[1]);
   bi_index coverage = bi_src_index(&instr->src[2]);
   bi_index conversion = bi_src_index(&instr->src[3]);

   bi_st_tile(b, rgba, pi, coverage, conversion, regfmt, nr - 1);
}

/*
 * Older Bifrost hardware has a limited CLPER instruction. Add a safe helper
 * that uses the hardware functionality if available and lowers otherwise.
 */
static bi_index
bi_clper(bi_builder *b, bi_index s0, bi_index s1, enum bi_lane_op lop)
{
   if (b->shader->quirks & BIFROST_LIMITED_CLPER) {
      if (lop == BI_LANE_OP_XOR) {
         bi_index lane_id = bi_fau(BIR_FAU_LANE_ID, false);
         s1 = bi_lshift_xor_i32(b, lane_id, s1, bi_imm_u8(0));
      } else {
         assert(lop == BI_LANE_OP_NONE);
      }

      return bi_clper_old_i32(b, s0, s1);
   } else {
      return bi_clper_i32(b, s0, s1, BI_INACTIVE_RESULT_ZERO, lop,
                          BI_SUBGROUP_SUBGROUP4);
   }
}

static void
bi_emit_derivative(bi_builder *b, bi_index dst, nir_intrinsic_instr *instr,
                   unsigned axis, bool coarse)
{
   assert(axis == 1 || axis == 2);

   bi_index left, right;
   bi_index s0 = bi_src_index(&instr->src[0]);

   unsigned sz = instr->def.bit_size;

   /* If all uses are fabs, the sign of the derivative doesn't matter. This is
    * inherently based on fine derivatives so we can't do it for coarse.
    */
   if (coarse) {
      left = bi_clper(b, s0, bi_imm_u8(0), BI_LANE_OP_NONE);
      right = bi_clper(b, s0, bi_imm_u8(axis), BI_LANE_OP_NONE);
   } else {
      left = s0;
      right = bi_clper(b, s0, bi_imm_u8(axis), BI_LANE_OP_XOR);
   }

   if (!coarse && !nir_def_all_uses_ignore_sign_bit(&instr->def)) {
      /* If the user cares about the sign, we need to take into account the fact
       * left/right (or top/bottom) might be inverted. Instead of using a couple
       * CSEL, we just invert the sign bit with
       *
       *    sign_bit = XOR(sign_bit, axis_bit(lane_id)).
       */
      bi_index res = bi_fadd(b, sz, right, bi_neg(left));
      bi_index lane = bi_fau(BIR_FAU_LANE_ID, false);
      bi_index lane_shift = bi_imm_u8(sz - ffs(axis));

      /* Clear the low bit before the shift if this is the Y-axis we want.
       * We skip it on the X-axis, because the lshift-by-31 will get us a
       * clean mask. */
      if (axis == 2)
         lane = bi_lshift_and_i32(b, lane, bi_imm_u32(2), bi_imm_u8(0));

      if (sz == 16)
         lane = bi_half(lane, false);

      /* And here comes the final XOR on the sign bit. */
      bi_lshift_xor_to(b, sz, dst, lane, res, lane_shift);
   } else {
      bi_fadd_to(b, sz, dst, right, bi_neg(left));
   }
}

static enum bi_subgroup
bi_subgroup_from_cluster_size(unsigned cluster_size)
{
   switch (cluster_size) {
   case 2: return BI_SUBGROUP_SUBGROUP2;
   case 4: return BI_SUBGROUP_SUBGROUP4;
   case 8: return BI_SUBGROUP_SUBGROUP8;
   case 16: return BI_SUBGROUP_SUBGROUP16;
   default: UNREACHABLE("Unsupported cluster size");
   }
}

static enum va_memory_access
va_memory_access_from_nir(const nir_intrinsic_instr *intr)
{
   const enum gl_access_qualifier access = nir_intrinsic_access(intr);
   if (access & ACCESS_ISTREAM_PAN)
      return VA_MEMORY_ACCESS_ISTREAM;
   if (access & ACCESS_ESTREAM_PAN)
      return VA_MEMORY_ACCESS_ESTREAM;
   return VA_MEMORY_ACCESS_NONE;
}

static void
bi_emit_intrinsic(bi_builder *b, nir_intrinsic_instr *instr)
{
   bi_index dst = nir_intrinsic_infos[instr->intrinsic].has_dest
                     ? bi_def_index(&instr->def)
                     : bi_null();
   mesa_shader_stage stage = b->shader->stage;

   switch (instr->intrinsic) {
   case nir_intrinsic_load_barycentric_pixel:
   case nir_intrinsic_load_barycentric_centroid:
   case nir_intrinsic_load_barycentric_sample:
   case nir_intrinsic_load_barycentric_at_sample:
   case nir_intrinsic_load_barycentric_at_offset:
      /* handled later via load_fs_input */
      break;

   case nir_intrinsic_load_attr_pan:
      assert(stage == MESA_SHADER_VERTEX || stage == MESA_SHADER_COMPUTE);
      bi_emit_load_attr(b, instr);
      break;

   case nir_intrinsic_load_blend_input_pan:
      bi_emit_load_blend_input(b, instr);
      break;

   case nir_intrinsic_load_var_pan:
   case nir_intrinsic_load_var_flat_pan:
      bi_emit_load_var(b, instr);
      break;

   case nir_intrinsic_load_var_buf_pan:
   case nir_intrinsic_load_var_buf_flat_pan:
      bi_emit_load_var_buf(b, instr);
      break;

   case nir_intrinsic_load_cumulative_coverage_pan:
      bi_mov_i32_to(b, dst, bi_preload(b, BI_PRELOAD_CUMULATIVE_COVERAGE));
      break;

   case nir_intrinsic_load_sample_centroid_pan:
      /* v15 passes neither, see sample_src_from_coverage() */
      assert(b->shader->arch < 15);

      /* They're the same register */
      bi_mov_i32_to(b, dst, bi_preload(b, BI_PRELOAD_SAMPLE_ID));
      break;

   case nir_intrinsic_load_blend_descriptor_pan: {
      unsigned rt = nir_intrinsic_base(instr);
      bi_collect_v2i32_to(b, dst, bi_fau(BIR_FAU_BLEND_0 + rt, false),
                                  bi_fau(BIR_FAU_BLEND_0 + rt, true));
      break;
   }

   case nir_intrinsic_atest_pan: {
      unsigned alpha_bit_size = instr->src[1].ssa->bit_size;
      assert(alpha_bit_size == 16 || alpha_bit_size == 32);

      bi_index coverage = bi_src_index(&instr->src[0]);
      bi_index alpha = bi_src_index(&instr->src[1]);

      if (alpha_bit_size == 16)
         alpha = bi_half(alpha, false);

      bi_atest_to(b, dst, coverage, alpha, bi_fau(BIR_FAU_ATEST_PARAM, false));
      break;
   }

   case nir_intrinsic_zs_emit_pan: {
      bi_index coverage = bi_src_index(&instr->src[0]);
      unsigned flags = nir_intrinsic_flags(instr);
      uint32_t has_z = flags & BITFIELD_BIT(FRAG_RESULT_DEPTH);
      uint32_t has_s = flags & BITFIELD_BIT(FRAG_RESULT_STENCIL);
      bi_index z = has_z ? bi_src_index(&instr->src[1]) : bi_dontcare(b);
      bi_index s = has_s ? bi_src_index(&instr->src[2]) : bi_dontcare(b);
      bi_zs_emit_to(b, dst, z, s, coverage, has_s, has_z);
      break;
   }

   case nir_intrinsic_blend_pan:
   case nir_intrinsic_blend2_pan: {
      bi_index coverage = bi_src_index(&instr->src[0]);
      bi_index desc = bi_src_index(&instr->src[1]);
      bi_index rgba = bi_src_index(&instr->src[2]);
      nir_alu_type T = nir_intrinsic_src_type(instr);

      bi_index rgba2 = bi_null();
      nir_alu_type T2 = nir_type_invalid;
      if (instr->intrinsic == nir_intrinsic_blend2_pan) {
         rgba2 = bi_src_index(&instr->src[3]);
         T2 = nir_intrinsic_dest_type(instr);
      }

      unsigned size = nir_alu_type_get_type_size(T);
      unsigned size_2 = nir_alu_type_get_type_size(T2);
      const unsigned comps = instr->src[2].ssa->num_components;
      unsigned sr_count = (size <= 16) ? 2 : comps;
      unsigned sr_count_2 = (size_2 <= 16) ? 2 : 4;

      enum bi_register_format regfmt = bi_reg_fmt_for_nir(T);
      if (b->shader->nir->info.fs.untyped_color_outputs)
         regfmt = BI_REGISTER_FORMAT_AUTO;

      /* If we have more than one color target, explicit copy since BLEND
       * inputs are precoloured to R0-R3.
       *
       * TODO: maybe schedule around this or implement in RA as a spill
       */
      if (b->shader->nir->info.outputs_written >> FRAG_RESULT_DATA1) {
         bi_index srcs[4] = {rgba, rgba, rgba, rgba};
         unsigned channels[4] = {0, 1, 2, 3};
         rgba = bi_temp(b->shader);
         bi_make_vec_to(b, rgba, srcs, channels, comps, size);
      }

      nir_io_semantics io = nir_intrinsic_io_semantics(instr);
      assert(io.location >= FRAG_RESULT_DATA0);
      assert(io.location <= FRAG_RESULT_DATA7);
      unsigned rt = io.location - FRAG_RESULT_DATA0;

      bi_instr *I = bi_blend_to(b, bi_temp(b->shader), rgba, coverage,
                                bi_extract(b, desc, 0), bi_extract(b, desc, 1),
                                rgba2, regfmt, sr_count, sr_count_2);
      I->blend_target = rt;
      if (comps < 4 && size == 32)
         I->g2_blend_comps = comps;

      if (b->shader->arch == 15 && b->shader->stage == MESA_SHADER_FRAGMENT) {
         struct bifrost_shader_info *info = b->shader->info.bifrost;
         nir_def *color = instr->src[2].ssa;
         if (info->blend[rt].type == nir_type_invalid &&
             instr->intrinsic == nir_intrinsic_blend_pan &&
             (T == nir_type_float32 || T == nir_type_float16) &&
             color->num_components == 4 && color->bit_size == size &&
             !b->shader->nir->info.fs.untyped_color_outputs) {
            nir_scalar alpha = nir_scalar_resolved(color, 3);
            if (nir_scalar_is_const(alpha) && nir_scalar_as_float(alpha) == 1.0)
               info->g2_alpha_one |= BITFIELD_BIT(rt);
         } else {
            info->g2_alpha_one &= ~BITFIELD_BIT(rt);
         }
      }
      b->shader->info.bifrost->blend[rt].type = T;
      if (instr->intrinsic == nir_intrinsic_blend2_pan) {
         assert(b->shader->info.bifrost->blend_src1_type == nir_type_invalid);
         b->shader->info.bifrost->blend_src1_type = T2;
      }
      break;
   }

   case nir_intrinsic_blend_return_pan:
      /* Jump back to the fragment shader. On Valhall, only jump if the address
       * is nonzero. The check is free there and it implements the "jump to 0
       * terminates the blend shader" that's automatic on Bifrost.
       */
      if (b->shader->arch >= 9)
         bi_branchzi(b, bi_preload(b, BI_PRELOAD_BLEND_LINK),
                     bi_preload(b, BI_PRELOAD_BLEND_LINK), BI_CMPF_NE);
      else
         bi_jump(b, bi_preload(b, BI_PRELOAD_BLEND_LINK));
      break;

   case nir_intrinsic_load_ubo:
      bi_emit_load_ubo(b, instr);
      break;

   case nir_intrinsic_load_push_constant:
      bi_emit_load_push_constant(b, instr);
      break;

   case nir_intrinsic_load_global:
   case nir_intrinsic_load_global_constant:
      bi_emit_load(b, instr, BI_SEG_NONE, va_memory_access_from_nir(instr));
      break;

   case nir_intrinsic_store_global:
   case nir_intrinsic_store_global_psiz_pan: {
      bi_instr *I = bi_emit_store(b, instr, BI_SEG_NONE,
                                  va_memory_access_from_nir(instr));
      if (I->mem_access == VA_MEMORY_ACCESS_ESTREAM &&
          (b->shader->g2_latency & BITFIELD_BIT(18)) &&
          b->shader->arch == 15 && stage == MESA_SHADER_VERTEX &&
          b->shader->idvs == BI_IDVS_ALL && !b->shader->nir->info.internal) {
         const struct pan_varying_layout *layout = b->shader->inputs->varying_layout;
         if (layout && (layout->known & PAN_VARYING_LAYOUT_KNOWN) &&
             layout->generic_size_B >= 96)
            I->mem_access = VA_MEMORY_ACCESS_ISTREAM;
      }
      I->is_psiz_write = instr->intrinsic == nir_intrinsic_store_global_psiz_pan;
      /* Only pan_nir_lower_vs_outputs() uses these hints on plain stores */
      I->g2_vs_out = (b->shader->g2_latency & BITFIELD_BIT(1)) &&
                     b->shader->stage == MESA_SHADER_VERTEX &&
                     (nir_intrinsic_access(instr) & (ACCESS_ESTREAM_PAN | ACCESS_ISTREAM_PAN));
      break;
   }

   case nir_intrinsic_load_scratch:
      bi_emit_load(b, instr, BI_SEG_TL, VA_MEMORY_ACCESS_FORCE);
      break;

   case nir_intrinsic_store_scratch:
      bi_emit_store(b, instr, BI_SEG_TL, VA_MEMORY_ACCESS_FORCE);
      break;

   case nir_intrinsic_load_shared:
      bi_emit_load(b, instr, BI_SEG_WLS, VA_MEMORY_ACCESS_NONE);
      break;

   case nir_intrinsic_store_shared:
      bi_emit_store(b, instr, BI_SEG_WLS, VA_MEMORY_ACCESS_NONE);
      break;

   case nir_intrinsic_barrier:
      switch (nir_intrinsic_execution_scope(instr)) {
      case SCOPE_NONE:
      case SCOPE_SUBGROUP:
         /*
          * To implement none and subgroup barriers, we only need to prevent
          * the scheduler from reordering operations with side-effects around
          * the barrier. Avail and vis are trivially established.
          */
         bi_nop(b)->scheduling_barrier = true;
         break;

      case SCOPE_WORKGROUP:
         assert(mesa_shader_stage_is_compute(b->shader->stage));
         bi_barrier(b);
         /*
          * Blob doesn't seem to do anything for memory barriers, so no need to
          * check nir_intrinsic_memory_scope().
          */
         break;

      default:
         UNREACHABLE("Unsupported barrier scope");
      }

      break;

   case nir_intrinsic_shared_atomic: {
      nir_atomic_op op = nir_intrinsic_atomic_op(instr);

      bi_index addr = bi_src_index(&instr->src[0]);
      bi_index addr_hi;

      if (b->shader->arch >= 9) {
         bi_handle_segment(b, &addr, &addr_hi, BI_SEG_WLS, NULL);
         addr = bi_collect_v2i32(b, addr, addr_hi);

         if (nir_src_bit_size(instr->src[1]) == 32) {
            bi_emit_atomic_i32_to(b, dst, addr, bi_src_index(&instr->src[1]), op);
         } else {
            bi_emit_atomic_i64_to(b, dst, addr, bi_src_index(&instr->src[1]), op);
         }
      } else {
         if (op == nir_atomic_op_xchg) {
            bi_emit_axchg_to(b, dst, addr, &instr->src[1],
                             BI_SEG_WLS);
         } else {
            addr = bi_seg_add_i64(b, addr, bi_zero(), false, BI_SEG_WLS);
            bi_emit_cached_split(b, addr, 64);

            if (nir_src_bit_size(instr->src[1]) == 32) {
               bi_emit_atomic_i32_to(b, dst, addr, bi_src_index(&instr->src[1]), op);
            } else {
               bi_emit_atomic_i64_to(b, dst, addr, bi_src_index(&instr->src[1]), op);
            }
         }
      }

      bi_split_def(b, &instr->def);
      break;
   }

   case nir_intrinsic_global_atomic: {
      nir_atomic_op op = nir_intrinsic_atomic_op(instr);

      if (b->shader->arch >= 9) {
         if (nir_src_bit_size(instr->src[1]) == 32) {
            bi_emit_atomic_i32_to(b, dst, bi_src_index(&instr->src[0]),
                                  bi_src_index(&instr->src[1]), op);
         } else {
            bi_emit_atomic_i64_to(b, dst, bi_src_index(&instr->src[0]),
                                  bi_src_index(&instr->src[1]), op);
         }
      } else {

         if (op == nir_atomic_op_xchg) {
            bi_emit_axchg_to(b, dst, bi_src_index(&instr->src[0]), &instr->src[1], BI_SEG_NONE);
         } else {
            if (nir_src_bit_size(instr->src[1]) == 32) {
               bi_emit_atomic_i32_to(b, dst, bi_src_index(&instr->src[0]),
                                     bi_src_index(&instr->src[1]), op);
            } else {
               bi_emit_atomic_i64_to(b, dst, bi_src_index(&instr->src[0]),
                                     bi_src_index(&instr->src[1]), op);
            }
         }
      }

      bi_split_def(b, &instr->def);
      break;
   }

   case nir_intrinsic_load_tex_pan:
      bi_emit_load_tex_to(b, dst, instr);
      break;

   case nir_intrinsic_lea_tex_pan:
      bi_emit_lea_tex_to(b, dst, instr);
      break;

   case nir_intrinsic_global_atomic_swap:
      bi_emit_acmpxchg_to(b, dst, bi_src_index(&instr->src[0]), &instr->src[1],
                          &instr->src[2], BI_SEG_NONE);
      bi_split_def(b, &instr->def);
      break;

   case nir_intrinsic_shared_atomic_swap:
      bi_emit_acmpxchg_to(b, dst, bi_src_index(&instr->src[0]), &instr->src[1],
                          &instr->src[2], BI_SEG_WLS);
      bi_split_def(b, &instr->def);
      break;

   case nir_intrinsic_texs_2d_pan: {
      struct pan_bi_tex_flags flags =
         nir_intrinsic_pan_bi_tex_flags(instr);

      bi_instr *I = bi_texs_2d_to(b, instr->def.bit_size,
                                  bi_def_index(&instr->def),
                                  bi_src_index(&instr->src[0]),
                                  bi_src_index(&instr->src[1]),
                                  flags.explicit_lod,
                                  flags.sampler_idx,
                                  flags.texture_idx);
      I->skip = flags.skip;

      bi_split_def(b, &instr->def);
      break;
   }

   case nir_intrinsic_texs_cube_pan: {
      struct pan_bi_tex_flags flags =
         nir_intrinsic_pan_bi_tex_flags(instr);
      assert(!flags.explicit_lod);

      bi_instr *I = bi_texs_cube_to(b, instr->def.bit_size,
                                    bi_def_index(&instr->def),
                                    bi_src_index(&instr->src[0]),
                                    bi_src_index(&instr->src[1]),
                                    bi_src_index(&instr->src[2]),
                                    flags.sampler_idx,
                                    flags.texture_idx);
      I->skip = flags.skip;

      bi_split_def(b, &instr->def);
      break;
   }

   case nir_intrinsic_texc0_pan:
   case nir_intrinsic_texc1_pan:
   case nir_intrinsic_texc2_pan: {
      bi_index cx = bi_src_index(&instr->src[0]);
      bi_index cy = bi_src_index(&instr->src[1]);
      bi_index desc = bi_src_index(&instr->src[2]);
      struct pan_bi_tex_flags flags =
         nir_intrinsic_pan_bi_tex_flags(instr);

      bi_index sr_comps[8];
      unsigned sr_count = 0;

      if (instr->intrinsic != nir_intrinsic_texc0_pan) {
         bi_index sr0 = bi_src_index(&instr->src[3]);
         for (unsigned i = 0; i < nir_src_num_components(instr->src[3]); i++)
            sr_comps[sr_count++] = bi_extract(b, sr0, i);
      }
      if (instr->intrinsic == nir_intrinsic_texc2_pan) {
         bi_index sr1 = bi_src_index(&instr->src[4]);
         for (unsigned i = 0; i < nir_src_num_components(instr->src[4]); i++)
            sr_comps[sr_count++] = bi_extract(b, sr1, i);
      }

      bi_index sr = bi_null();
      if (sr_count > 0) {
         sr = bi_temp(b->shader);
         bi_emit_collect_to(b, sr, sr_comps, sr_count);
      }

      bi_instr *I = bi_texc_to(b, bi_def_index(&instr->def), sr, cx, cy,
                               desc, flags.explicit_lod, sr_count, 0);
      I->register_format = bi_reg_fmt_for_nir(nir_intrinsic_dest_type(instr));
      I->skip = flags.skip;

      bi_split_def(b, &instr->def);
      break;
   }

   case nir_intrinsic_load_pixel_coord:
      /* Vectorized load of the preloaded i16vec2 */
      bi_mov_i32_to(b, dst, bi_preload(b, BI_PRELOAD_POSITION_XY));
      break;

   case nir_intrinsic_load_global_cvt_pan:
      bi_emit_load_cvt(b, dst, instr, va_memory_access_from_nir(instr));
      break;

   case nir_intrinsic_store_global_cvt_pan:
      bi_emit_store_cvt(b, instr, va_memory_access_from_nir(instr));
      break;

   case nir_intrinsic_load_idvs_output_buf_index_pan:
      bi_mov_i32_to(b, dst, bi_preload(b, BI_PRELOAD_INTERNAL_ID));
      break;

   case nir_intrinsic_lea_attr_pan:
      bi_emit_lea_attr(b, instr);
      break;

   case nir_intrinsic_lea_buf_pan:
      bi_emit_lea_buf(b, instr);
      break;

   case nir_intrinsic_load_tile_pan:
   case nir_intrinsic_load_tile_res_pan:
      bi_emit_ld_tile(b, instr);
      break;

   case nir_intrinsic_store_tile_pan:
      bi_emit_st_tile(b, instr);
      break;

   case nir_intrinsic_demote_if: {
      bi_index src0 = bi_src_index(&instr->src[0]);
      unsigned bs = nir_src_bit_size(instr->src[0]);
      assert(bs == 16 || bs == 32);

      if (bs == 16)
         src0 = bi_half(src0, false);
      bi_discard_b32(b, src0);
      break;
   }

   case nir_intrinsic_demote:
      bi_discard_f32(b, bi_zero(), bi_zero(), BI_CMPF_EQ);
      break;

   case nir_intrinsic_load_sample_positions_pan:
      bi_collect_v2i32_to(b, dst, bi_fau(BIR_FAU_SAMPLE_POS_ARRAY, false),
                          bi_fau(BIR_FAU_SAMPLE_POS_ARRAY, true));
      break;

   case nir_intrinsic_load_sample_mask_in:
      /* [0:15] contains the coverage bitmap */
      bi_u16_to_u32_to(
         b, dst, bi_half(bi_preload(b, BI_PRELOAD_RASTERIZER_COVERAGE), false));
      break;

   case nir_intrinsic_load_sample_mask:
      bi_mov_i32_to(b, dst, bi_coverage(b));
      break;

   case nir_intrinsic_load_sample_id:
      bi_load_sample_id_to(b, dst);
      break;

   case nir_intrinsic_load_primitive_id:
      bi_mov_i32_to(b, dst, bi_preload(b, BI_PRELOAD_PRIMITIVE_ID));
      break;

   case nir_intrinsic_load_front_face: {
      /* (primitive_flags & 1) == 0 means primitive is front facing */
      bi_index primitive_facing = bi_preload(b, BI_PRELOAD_PRIMITIVE_FLAGS);

      /* Starting with v11, there is more fields defined in the primitive flags */
      if (b->shader->arch >= 11)
         primitive_facing =
            bi_lshift_and_i32(b, primitive_facing, bi_imm_u32(1), bi_imm_u8(0));

      bi_icmp_i32_to(b, dst, primitive_facing, bi_zero(), BI_CMPF_EQ,
                     BI_RESULT_TYPE_M1);
      break;
   }

   case nir_intrinsic_load_var_special_pan:
      bi_emit_load_var_special_pan(b, instr);
      break;

   /* It appears vertex_id is zero-based with Bifrost geometry flows, but
    * not with Valhall's memory-allocation IDVS geometry flow. We only support
    * the new flow on Valhall so this is lowered in NIR.
    */
   case nir_intrinsic_load_vertex_id:
      assert(b->shader->malloc_idvs);
      bi_mov_i32_to(b, dst, bi_vertex_id(b));
      break;

   case nir_intrinsic_load_raw_vertex_id:
      bi_mov_i32_to(b, dst, bi_vertex_id(b));
      break;

   case nir_intrinsic_load_instance_id:
      bi_mov_i32_to(b, dst, bi_instance_id(b));
      break;

   case nir_intrinsic_load_draw_id:
      bi_mov_i32_to(b, dst, bi_draw_id(b));
      break;

   case nir_intrinsic_load_subgroup_invocation:
      bi_mov_i32_to(b, dst, bi_fau(BIR_FAU_LANE_ID, false));
      break;

   case nir_intrinsic_cmat_muladd_pan: {
      bi_index a = bi_src_index(&instr->src[0]);
      bi_index b_mat = bi_src_index(&instr->src[1]);
      bi_index c = bi_src_index(&instr->src[2]);

      switch (nir_intrinsic_src_type(instr)) {
      case nir_type_float32:
         bi_mmul_f32_to(b, dst, a, b_mat, c);
         break;
      case nir_type_float16:
         bi_mmul_v2f16_to(b, dst, a, b_mat, c);
         break;
      case nir_type_int8:
         bi_mmul_v4s8_to(b, dst, a, b_mat, c);
         break;
      case nir_type_uint8:
         bi_mmul_v4u8_to(b, dst, a, b_mat, c);
         break;
      default:
         UNREACHABLE("invalid cmat_muladd_pan type");
      }
      break;
   }

   case nir_intrinsic_ballot:
   case nir_intrinsic_ballot_relaxed: {
      assert(instr->src[0].ssa->bit_size == 32);
      enum bi_subgroup subgroup =
         bi_subgroup_from_cluster_size(pan_subgroup_size(b->shader->arch));
      bi_wmask_to(b, dst, bi_src_index(&instr->src[0]), subgroup, 0);
      break;
   }

   /* From g2_lower_quad_ops() */
   case nir_intrinsic_quad_swap_horizontal:
   case nir_intrinsic_quad_swap_vertical:
   case nir_intrinsic_quad_swap_diagonal:
   case nir_intrinsic_quad_broadcast: {
      const bool swap = instr->intrinsic != nir_intrinsic_quad_broadcast;
      const unsigned lane = instr->intrinsic == nir_intrinsic_quad_swap_horizontal ? 1
                            : instr->intrinsic == nir_intrinsic_quad_swap_vertical ? 2
                            : swap ? 3 : nir_src_as_uint(instr->src[1]);

      assert(instr->def.bit_size == 32 && instr->def.num_components == 1);
      bi_clper_i32_to(b, dst, bi_src_index(&instr->src[0]), bi_imm_u8(lane),
                      BI_INACTIVE_RESULT_ZERO, swap ? BI_LANE_OP_XOR : BI_LANE_OP_NONE,
                      BI_SUBGROUP_SUBGROUP4);
      break;
   }

   case nir_intrinsic_clper_pan: /* PAN_G2_QUAD_CLPER bit 1 */
      bi_clper_i32_to(b, dst, bi_src_index(&instr->src[0]),
                      nir_src_is_const(instr->src[1])
                         ? bi_imm_u8(nir_src_as_uint(instr->src[1]))
                         : bi_byte(bi_src_index(&instr->src[1]), 0),
                      (enum bi_inactive_result)(nir_intrinsic_base(instr) >> 4),
                      (enum bi_lane_op)(nir_intrinsic_base(instr) & 15),
                      bi_subgroup_from_cluster_size(pan_subgroup_size(b->shader->arch)));
      break;

   case nir_intrinsic_read_invocation: {
      assert(instr->src[0].ssa->bit_size <= 32);
      enum bi_inactive_result inactive_result = BI_INACTIVE_RESULT_ZERO;
      enum bi_lane_op lane_op = BI_LANE_OP_NONE;
      enum bi_subgroup subgroup =
         bi_subgroup_from_cluster_size(pan_subgroup_size(b->shader->arch));
      bi_clper_i32_to(b, dst,
                      bi_src_index(&instr->src[0]),
                      bi_byte(bi_src_index(&instr->src[1]), 0),
                      inactive_result, lane_op, subgroup);
      break;
   }

   case nir_intrinsic_load_local_invocation_id:
      bi_collect_v3i32_to(
         b, dst,
         bi_u16_to_u32(b, bi_half(bi_preload(b, BI_PRELOAD_LOCAL_ID_0), 0)),
         bi_u16_to_u32(b, bi_half(bi_preload(b, BI_PRELOAD_LOCAL_ID_1), 1)),
         bi_u16_to_u32(b, bi_half(bi_preload(b, BI_PRELOAD_LOCAL_ID_2), 0)));
      break;

   case nir_intrinsic_load_workgroup_id:
      bi_collect_v3i32_to(b, dst, bi_preload(b, BI_PRELOAD_WORKGROUP_ID_0),
                          bi_preload(b, BI_PRELOAD_WORKGROUP_ID_1),
                          bi_preload(b, BI_PRELOAD_WORKGROUP_ID_2));
      break;

   case nir_intrinsic_load_global_invocation_id:
      bi_collect_v3i32_to(b, dst, bi_preload(b, BI_PRELOAD_GLOBAL_ID_0),
                          bi_preload(b, BI_PRELOAD_GLOBAL_ID_1),
                          bi_preload(b, BI_PRELOAD_GLOBAL_ID_2));
      break;

   case nir_intrinsic_shader_clock:
      bi_ld_gclk_u64_to(b, dst,
                        nir_intrinsic_memory_scope(instr) == SCOPE_SUBGROUP
                           ? BI_SOURCE_CYCLE_COUNTER
                           : BI_SOURCE_SYSTEM_TIMESTAMP);
      bi_split_def(b, &instr->def);
      b->shader->info.has_ld_gclk_instr = true;
      break;

   case nir_intrinsic_cubeface_pan: {
      bi_index x = bi_src_index(&instr->src[0]);
      bi_index y = bi_src_index(&instr->src[1]);
      bi_index z = bi_src_index(&instr->src[2]);

      bi_index max_xyz = bi_temp(b->shader);
      bi_index inf_face = bi_temp(b->shader);

      /* Use a pseudo op on Bifrost due to tuple restrictions */
      if (b->shader->arch <= 8) {
         bi_cubeface_to(b, max_xyz, inf_face, x, y, z);
      } else {
         bi_cubeface1_to(b, max_xyz, x, y, z);
         bi_cubeface2_v9_to(b, inf_face, x, y, z);
      }
      bi_collect_v2i32_to(b, dst, max_xyz, inf_face);
      break;
   }

   case nir_intrinsic_cube_ssel_pan:
      bi_cube_ssel_to(b, dst, bi_src_index(&instr->src[0]),
                              bi_src_index(&instr->src[1]),
                              bi_src_index(&instr->src[2]));
      break;

   case nir_intrinsic_cube_tsel_pan:
      bi_cube_tsel_to(b, dst, bi_src_index(&instr->src[0]),
                              bi_src_index(&instr->src[1]),
                              bi_src_index(&instr->src[2]));
      break;

   case nir_intrinsic_ddx:
   case nir_intrinsic_ddx_fine:
      bi_emit_derivative(b, dst, instr, 1, false);
      break;
   case nir_intrinsic_ddx_coarse:
      bi_emit_derivative(b, dst, instr, 1, true);
      break;
   case nir_intrinsic_ddy:
   case nir_intrinsic_ddy_fine:
      bi_emit_derivative(b, dst, instr, 2, false);
      break;
   case nir_intrinsic_ddy_coarse:
      bi_emit_derivative(b, dst, instr, 2, true);
      break;

   case nir_intrinsic_load_view_index:
      assert(b->shader->arch >= 14);
      assert(b->shader->stage == MESA_SHADER_VERTEX);
      bi_mov_i32_to(b, dst, bi_preload(b, BI_PRELOAD_VIEW_ID));
      break;

   case nir_intrinsic_load_frame_arg_pan:
      assert(b->shader->arch >= 9);
      bi_collect_v2i32_to(b, dst, bi_preload(b, BI_PRELOAD_FRAME_ARG_LO),
                                  bi_preload(b, BI_PRELOAD_FRAME_ARG_HI));
      break;

   case nir_intrinsic_load_ssbo_address:
      assert(b->shader->arch >= 9);
      bi_lea_pka_to(b, dst, bi_src_index(&instr->src[1]),
                    bi_src_index(&instr->src[0]));
      bi_emit_cached_split(b, dst, 64);
      break;

   case nir_intrinsic_load_ssbo: {
      assert(b->shader->arch >= 9);
      unsigned dst_bits = instr->num_components * instr->def.bit_size;
      bi_ld_pka_to(b, dst_bits, dst, bi_src_index(&instr->src[1]),
                   bi_src_index(&instr->src[0]));
      bi_emit_cached_split(b, dst, dst_bits);
      break;
   }

   case nir_intrinsic_as_uniform:
      /*
       * We don't have uniform registers (registers shared by all threads in the
       * warp) like some other hardware does so this is just a simple mov for
       * us.
       */
      bi_mov_i32_to(b, dst, bi_src_index(&instr->src[0]));
      break;

   case nir_intrinsic_load_shader_output_pan:
      assert(b->shader->arch >= 12 && "load_shader_output_pan should have been lowered!");
      bi_mov_i32_to(b, dst, bi_fau(BIR_FAU_SHADER_OUTPUT, false));
      break;

   case nir_intrinsic_load_constant_base_ptr: {
      assert(b->shader->arch >= 9);
      bi_index lo = bi_temp(b->shader);
      bi_instr *I =
         bi_iadd_imm_i32_to(b, lo, bi_fau(BIR_FAU_PROGRAM_COUNTER, false), 0);
      I->patch_imm_const_offset = true;
      bi_collect_v2i32_to(b, dst, lo,
                          bi_mov_i32(b, bi_fau(BIR_FAU_PROGRAM_COUNTER, true)));
      break;
   }

   case nir_intrinsic_load_core_id:
      assert(b->shader->arch >= 9);
      bi_mov_i32_to(b, dst, bi_fau(BIR_FAU_CORE_ID, false));
      break;

   case nir_intrinsic_load_core_count_arm:
      assert(b->shader->arch >= 9);
      bi_mov_i32_to(b, dst, bi_iadd_u32(b, bi_fau(BIR_FAU_CORE_ID, true), bi_imm_u32(1), false));
      break;

   case nir_intrinsic_load_warp_id_arm:
      assert(b->shader->arch >= 9);
      bi_mov_i32_to(b, dst, bi_fau(BIR_FAU_WARP_ID, false));
      break;

   case nir_intrinsic_load_warp_max_id_arm:
      assert(b->shader->arch >= 9);
      bi_mov_i32_to(b, dst, bi_fau(BIR_FAU_WARP_ID, true));
      break;

   default:
      fprintf(stderr, "Unhandled intrinsic %s\n",
              nir_intrinsic_infos[instr->intrinsic].name);
      assert(0);
   }
}

static void
bi_emit_load_const(bi_builder *b, nir_load_const_instr *instr)
{
   const unsigned sz = instr->def.bit_size;
   const unsigned comps = instr->def.num_components;
   bi_index temp[BI_MAX_VEC];

   if (sz == 64) {
      for (unsigned i = 0; i < comps; ++i) {
         uint64_t v = nir_const_value_as_uint(instr->value[i], 64);
         temp[i * 2 + 0] = bi_mov_i32(b, bi_imm_u32(v));
         temp[i * 2 + 1] = bi_mov_i32(b, bi_imm_u32(v >> 32));
      }
      bi_emit_collect_to(b, bi_get_index(instr->def.index), temp, comps * 2);
   } else {
      assert(sz == 8 || sz == 16 || sz == 32);
      const unsigned comps_per_word = 32 / sz;
      const unsigned words = DIV_ROUND_UP(comps, comps_per_word);
      for (unsigned w = 0; w < words; w++) {
         uint32_t acc = 0;
         for (unsigned i = 0; i < comps_per_word; i++) {
            unsigned c = w * comps_per_word + i;
            if (c >= comps)
               break;

            uint32_t v = nir_const_value_as_uint(instr->value[c], sz);
            acc |= v << (i * sz);
         }
         temp[w] = bi_mov_i32(b, bi_imm_u32(acc));
      }
      bi_emit_collect_to(b, bi_get_index(instr->def.index), temp, words);
   }
}

static bi_index
bi_alu_src_index(bi_builder *b, nir_alu_src src, unsigned comps)
{
   unsigned bitsize = nir_src_bit_size(src.src);

   if (b->shader->arch >= 9 && bitsize == 64) {
      /* For Valhall, 64-bit instructions only encode one register but will read
       * the adjacent register that comes right after as well. Therefore we
       * don't need to extract a single register here.
       */
      assert(comps == 1);
      return bi_src_index(&src.src);
   }

   /* the bi_index carries the 32-bit (word) offset separate from the
    * subword swizzle, first handle the offset */

   unsigned offset = 0;

   assert(bitsize == 8 || bitsize == 16 || bitsize == 32 || bitsize == 64);
   for (unsigned i = 0; i < comps; ++i) {
      unsigned new_offset = (src.swizzle[i] * bitsize) / 32;

      if (i > 0)
         assert(offset == new_offset && "wrong vectorization");

      offset = new_offset;
   }

   bi_index idx = bi_extract(b, bi_src_index(&src.src), offset);

   /* Compose the subword swizzle with existing (identity) swizzle */
   assert(idx.swizzle == BI_SWIZZLE_H01);

   if (bitsize == 16) {
      unsigned c0 = src.swizzle[0] & 1;
      unsigned c1 = (comps > 1) ? src.swizzle[1] & 1 : c0;
      idx.swizzle = BI_SWIZZLE_H00 + c1 + (c0 << 1);
   } else if (bitsize == 8 && comps == 1) {
      idx.swizzle = BI_SWIZZLE_B0000 + (src.swizzle[0] & 3);
   } else if (bitsize == 8) {
      bool has_swizzle = false;
      enum bi_swizzle swizzle = BI_SWIZZLE_H01;
      if (comps == 3) {
         unsigned c[4];
         for (unsigned i = 0; i < 3; ++i)
            c[i] = src.swizzle[i] & 3;

         /* Try to find a swizzle that starts with the given v3i8 swizzle */
         for (unsigned i = 0; i < 4; i++) {
            c[3] = i;
            if (bi_swizzle_from_byte_channels(c, &swizzle)) {
               has_swizzle = true;
               break;
            }
         }
      } else {
         /* For 1 and 2-component, repeat the swizzle to increase the chances
          * that it's a valid bi_swizzle.
          */
         unsigned c[4];
         for (unsigned i = 0; i < 4; ++i)
            c[i] = src.swizzle[i % comps] & 3;
         has_swizzle = bi_swizzle_from_byte_channels(c, &swizzle);
      }

      if (has_swizzle) {
         idx.swizzle = swizzle;
         return idx;
      }

      bi_index v4_srcs[4];
      for (unsigned i = 0; i < comps; i++) {
         v4_srcs[i] = idx;
         v4_srcs[i].swizzle = BI_SWIZZLE_B0 + src.swizzle[i];
      }
      for (unsigned i = comps; i < 4; i++)
         v4_srcs[i] = bi_imm_u8(0);

      bi_index temp = bi_mkvec_v4i8(b, v4_srcs[0], v4_srcs[1],
                                    v4_srcs[2], v4_srcs[3]);

      static const enum bi_swizzle swizzle_lut[] = {
         BI_SWIZZLE_B0000, BI_SWIZZLE_B0101, BI_SWIZZLE_B0123, BI_SWIZZLE_B0123
      };
      assert(comps - 1 < ARRAY_SIZE(swizzle_lut));

      /* Assign a coherent swizzle for the vector */
      temp.swizzle = swizzle_lut[comps - 1];

      return temp;
   }

   return idx;
}

static bi_index
bi_swiz_b01(bi_index idx)
{
   enum bi_swizzle swizzle;
   bool valid = bi_try_compose_swizzles(&swizzle, BI_SWIZZLE_B01, idx.swizzle);
   assert(valid);

   idx.swizzle = swizzle;
   return idx;
}

static enum bi_round
bi_nir_round(nir_op op)
{
   switch (op) {
   case nir_op_fround_even:
      return BI_ROUND_NONE;
   case nir_op_ftrunc:
      return BI_ROUND_RTZ;
   case nir_op_fceil:
      return BI_ROUND_RTP;
   case nir_op_ffloor:
      return BI_ROUND_RTN;
   default:
      UNREACHABLE("invalid nir round op");
   }
}

/* Convenience for lowered transcendentals */

static bi_index
bi_fmul_f32(bi_builder *b, bi_index s0, bi_index s1)
{
   return bi_fma_f32(b, s0, s1, bi_imm_f32(-0.0f));
}

/* Approximate with FRCP_APPROX.f32 and apply a single iteration of
 * Newton-Raphson to improve precision */

static void
bi_lower_frcp_32(bi_builder *b, bi_index dst, bi_index s0)
{
   bi_index x1 = bi_frcp_approx_f32(b, s0);
   bi_index m = bi_frexpm_f32(b, s0, false, false);
   bi_index e = bi_frexpe_f32(b, bi_neg(s0), false, false);
   bi_index t1 = bi_fma_rscale_f32(b, m, bi_neg(x1), bi_imm_f32(1.0), bi_zero(),
                                   BI_SPECIAL_N);
   bi_fma_rscale_f32_to(b, dst, t1, x1, x1, e, BI_SPECIAL_NONE);
}

static void
bi_lower_frsq_32(bi_builder *b, bi_index dst, bi_index s0)
{
   bi_index x1 = bi_frsq_approx_f32(b, s0);
   bi_index m = bi_frexpm_f32(b, s0, false, true);
   bi_index e = bi_frexpe_f32(b, bi_neg(s0), false, true);
   bi_index t1 = bi_fmul_f32(b, x1, x1);
   bi_index t2 = bi_fma_rscale_f32(b, m, bi_neg(t1), bi_imm_f32(1.0),
                                   bi_imm_u32(-1), BI_SPECIAL_N);
   bi_fma_rscale_f32_to(b, dst, t2, x1, x1, e, BI_SPECIAL_N);
}

/* More complex transcendentals, see
 * https://gitlab.freedesktop.org/panfrost/mali-isa-docs/-/blob/master/Bifrost.adoc
 * for documentation */

static void
bi_lower_fexp2_32(bi_builder *b, bi_index dst, bi_index s0)
{
   bi_index t1 = bi_temp(b->shader);
   bi_instr *t1_instr = bi_fadd_f32_to(b, t1, s0, bi_imm_u32(0x49400000));
   t1_instr->clamp = BI_CLAMP_CLAMP_0_INF;

   bi_index t2 = bi_fadd_f32(b, t1, bi_imm_u32(0xc9400000));

   bi_instr *a2 = bi_fadd_f32_to(b, bi_temp(b->shader), s0, bi_neg(t2));
   a2->clamp = BI_CLAMP_CLAMP_M1_1;

   bi_index a1t = bi_fexp_table_u4(b, t1, BI_ADJ_NONE);
   bi_index t3 = bi_isub_u32(b, t1, bi_imm_u32(0x49400000), false);
   bi_index a1i = bi_arshift_i32(b, t3, bi_null(), bi_imm_u8(4));
   bi_index p1 = bi_fma_f32(b, a2->dest[0], bi_imm_u32(0x3d635635),
                            bi_imm_u32(0x3e75fffa));
   bi_index p2 = bi_fma_f32(b, p1, a2->dest[0], bi_imm_u32(0x3f317218));
   bi_index p3 = bi_fmul_f32(b, a2->dest[0], p2);
   bi_instr *x = bi_fma_rscale_f32_to(b, bi_temp(b->shader), p3, a1t, a1t, a1i,
                                      BI_SPECIAL_NONE);
   x->clamp = BI_CLAMP_CLAMP_0_INF;

   bi_instr *max = bi_fmax_f32_to(b, dst, x->dest[0], s0);
   max->sem = BI_SEM_NAN_PROPAGATE;
}

static bool bi_v15_table(bi_builder *b);
static void bi_v15_table_to(bi_builder *b, bi_index dst, bi_index s0, unsigned table);

static void
bi_fexp_32(bi_builder *b, bi_index dst, bi_index s0, bi_index log2_base)
{
   if (bi_v15_table(b)) {
      bool one = log2_base.type == BI_INDEX_CONSTANT && log2_base.value == fui(1.0f);
      bi_v15_table_to(b, dst, one ? s0 : bi_fmul_f32(b, s0, log2_base), 2);
      return;
   }

   /* Scale by base, Multiply by 2*24 and convert to integer to get a 8:24
    * fixed-point input */
   bi_index scale = bi_fma_rscale_f32(b, s0, log2_base, bi_negzero(),
                                      bi_imm_u32(24), BI_SPECIAL_NONE);
   bi_instr *fixed_pt = bi_f32_to_s32_to(b, bi_temp(b->shader), scale);
   fixed_pt->round = BI_ROUND_NONE; // XXX

   /* Compute the result for the fixed-point input, but pass along
    * the floating-point scale for correct NaN propagation */
   bi_fexp_f32_to(b, dst, fixed_pt->dest[0], scale);
}

static void
bi_lower_flog2_32(bi_builder *b, bi_index dst, bi_index s0)
{
   /* s0 = a1 * 2^e, with a1 in [0.75, 1.5) */
   bi_index a1 = bi_frexpm_f32(b, s0, true, false);
   bi_index ei = bi_frexpe_f32(b, s0, true, false);
   bi_index ef = bi_s32_to_f32(b, ei);

   /* xt estimates -log(r1), a coarse approximation of log(a1) */
   bi_index r1 = bi_flog_table_f32(b, s0, BI_MODE_RED, BI_PRECISION_NONE);
   bi_index xt = bi_flog_table_f32(b, s0, BI_MODE_BASE2, BI_PRECISION_NONE);

   /* log(s0) = log(a1 * 2^e) = e + log(a1) = e + log(a1 * r1) -
    * log(r1), so let x1 = e - log(r1) ~= e + xt and x2 = log(a1 * r1),
    * and then log(s0) = x1 + x2 */
   bi_index x1 = bi_fadd_f32(b, ef, xt);

   /* Since a1 * r1 is close to 1, x2 = log(a1 * r1) may be computed by
    * polynomial approximation around 1. The series is expressed around
    * 1, so set y = (a1 * r1) - 1.0 */
   bi_index y = bi_fma_f32(b, a1, r1, bi_imm_f32(-1.0));

   /* x2 = log_2(1 + y) = log_e(1 + y) * (1/log_e(2)), so approximate
    * log_e(1 + y) by the Taylor series (lower precision than the blob):
    * y - y^2/2 + O(y^3) = y(1 - y/2) + O(y^3) */
   bi_index loge =
      bi_fmul_f32(b, y, bi_fma_f32(b, y, bi_imm_f32(-0.5), bi_imm_f32(1.0)));

   bi_index x2 = bi_fmul_f32(b, loge, bi_imm_f32(1.0 / logf(2.0)));

   /* log(s0) = x1 + x2 */
   bi_fadd_f32_to(b, dst, x1, x2);
}

/* PAN_G2_ISEL bit 19: v15 has FLOG.f32 and FEXPF.f32, one SFU instruction each for log2 and
 * exp2 (the vendor compiler's pow is FLOG, FMUL, FEXPF). v9-v14 build log2 from five
 * instructions and exp2 from three (a fixed-point FEXP). They are encoded as FRCP.f32 with
 * another opcode2 (va_pack). The same bit uses FSQRT.f32 for rcp(rsq(x)). */
static bool
bi_v15_table(bi_builder *b)
{
   return b->shader->arch >= 15 && (pan_g2_isel() & 524288);
}

static void
bi_v15_table_to(bi_builder *b, bi_index dst, bi_index s0, unsigned table)
{
   bi_instr *I = bi_frcp_f32_to(b, dst, s0);
   I->v15_table = table;
}

static void
bi_flog2_32(bi_builder *b, bi_index dst, bi_index s0)
{
   if (bi_v15_table(b)) {
      bi_v15_table_to(b, dst, s0, 1);
      return;
   }

   bi_index frexp = bi_frexpe_f32(b, s0, true, false);
   bi_index frexpi = bi_s32_to_f32(b, frexp);
   bi_index add = bi_fadd_lscale_f32(b, bi_imm_f32(-1.0f), s0);
   bi_fma_f32_to(b, dst, bi_flogd_f32(b, s0), add, frexpi);
}

static void
bi_lower_fpow_32(bi_builder *b, bi_index dst, bi_index base, bi_index exp)
{
   bi_index log2_base = bi_null();

   if (base.type == BI_INDEX_CONSTANT) {
      log2_base = bi_imm_f32(log2f(uif(base.value)));
   } else {
      log2_base = bi_temp(b->shader);
      bi_lower_flog2_32(b, log2_base, base);
   }

   return bi_lower_fexp2_32(b, dst, bi_fmul_f32(b, exp, log2_base));
}

static void
bi_fpow_32(bi_builder *b, bi_index dst, bi_index base, bi_index exp)
{
   bi_index log2_base = bi_null();

   if (base.type == BI_INDEX_CONSTANT) {
      log2_base = bi_imm_f32(log2f(uif(base.value)));
   } else {
      log2_base = bi_temp(b->shader);
      bi_flog2_32(b, log2_base, base);
   }

   return bi_fexp_32(b, dst, exp, log2_base);
}

/* Bifrost has extremely coarse tables for approximating sin/cos, accessible as
 * FSIN/COS_TABLE.u6, which multiplies the bottom 6-bits by pi/32 and
 * calculates the results. We use them to calculate sin/cos via a Taylor
 * approximation:
 *
 * f(x + e) = f(x) + e f'(x) + (e^2)/2 f''(x)
 * sin(x + e) = sin(x) + e cos(x) - (e^2)/2 sin(x)
 * cos(x + e) = cos(x) - e sin(x) - (e^2)/2 cos(x)
 */

#define TWO_OVER_PI  bi_imm_f32(2.0f / 3.14159f)
#define MPI_OVER_TWO bi_imm_f32(-3.14159f / 2.0)
#define SINCOS_BIAS  bi_imm_u32(0x49400000)

static void
bi_lower_fsincos_32(bi_builder *b, bi_index dst, bi_index s0, bool cos)
{
   /* PAN_G2_ISEL2 bit 0: v15 has FSINCOS.f32(e, q), the sine or cosine of e + q * pi/2 for e
    * within pi/4, q being the low bits of the float: with a bias whose last bit is worth one,
    * unlike the table's below, where it is worth 1/16. Encoded as FATAN_ASSIST.f32, which has the
    * same layout, with another opcode3 (va_pack). The rounded pi above makes the result drift by
    * 8e-7 times the argument, so this path takes the exact constants, as the vendor's does. */
   if (b->shader->arch >= 15 && (pan_g2_isel2() & BITFIELD_BIT(0))) {
      const bi_index bias = bi_imm_u32(0x4b400000);
      bi_index q = bi_fma_f32(b, s0, bi_imm_f32(M_2_PI), bias);
      bi_index e = bi_fma_f32(b, bi_fadd_f32(b, q, bi_neg(bias)), bi_imm_f32(-M_PI_2), s0);
      bi_instr *I = bi_fatan_assist_f32_to(b, dst, e, q);

      I->v15_table = cos ? 5 : 4;
      return;
   }

   /* bottom 6-bits of result times pi/32 approximately s0 mod 2pi */
   bi_index x_u6 = bi_fma_f32(b, s0, TWO_OVER_PI, SINCOS_BIAS);

   /* Approximate domain error (small) */
   bi_index e = bi_fma_f32(b, bi_fadd_f32(b, x_u6, bi_neg(SINCOS_BIAS)),
                           MPI_OVER_TWO, s0);

   /* Lookup sin(x), cos(x) */
   bi_index sinx = bi_fsin_table_u6(b, x_u6, false);
   bi_index cosx = bi_fcos_table_u6(b, x_u6, false);

   /* e^2 / 2 */
   bi_index e2_over_2 =
      bi_fma_rscale_f32(b, e, e, bi_negzero(), bi_imm_u32(-1), BI_SPECIAL_NONE);

   /* (-e^2)/2 f''(x) */
   bi_index quadratic =
      bi_fma_f32(b, bi_neg(e2_over_2), cos ? cosx : sinx, bi_negzero());

   /* e f'(x) - (e^2/2) f''(x) */
   bi_instr *I = bi_fma_f32_to(b, bi_temp(b->shader), e,
                               cos ? bi_neg(sinx) : cosx, quadratic);
   I->clamp = BI_CLAMP_CLAMP_M1_1;

   /* f(x) + e f'(x) - (e^2/2) f''(x) */
   bi_fadd_f32_to(b, dst, I->dest[0], cos ? cosx : sinx);
}

static enum bi_cmpf
bi_translate_cmpf(nir_op op)
{
   switch (op) {
   case nir_op_ieq_pan:
   case nir_op_feq_pan:
      return BI_CMPF_EQ;

   case nir_op_ine_pan:
   case nir_op_fneu_pan:
      return BI_CMPF_NE;

   case nir_op_ilt_pan:
   case nir_op_ult_pan:
   case nir_op_flt_pan:
      return BI_CMPF_LT;

   case nir_op_ige_pan:
   case nir_op_uge_pan:
   case nir_op_fge_pan:
      return BI_CMPF_GE;

   default:
      UNREACHABLE("invalid comparison");
   }
}

static bool
bi_nir_is_replicated(nir_alu_src *src)
{
   for (unsigned i = 1; i < nir_src_num_components(src->src); ++i) {
      if (src->swizzle[0] != src->swizzle[i])
         return false;
   }

   return true;
}

static unsigned
g2_pack_shift(nir_alu_instr *alu)
{
   if (!alu || alu->def.num_components != 1 ||
       (alu->op != nir_op_ishl && alu->op != nir_op_insert_u16) ||
       !nir_src_is_const(alu->src[1].src))
      return 0;

   unsigned n = nir_alu_src_as_uint(alu->src[1]);
   if (alu->op == nir_op_insert_u16)
      return n == 1 ? 16 : 0;
   return (n == 8 || n == 16 || n == 24) ? n : 0;
}

static bool
g2_fits_packed_field(nir_scalar s, unsigned bits)
{
   if (nir_scalar_is_const(s))
      return nir_scalar_as_uint(s) < BITFIELD_BIT(bits);
   if (!nir_scalar_is_alu(s) || s.def->bit_size != 32 || s.def->num_components != 1)
      return false;

   nir_alu_instr *alu = nir_scalar_as_alu(s);
   switch (alu->op) {
   case nir_op_iand:
      for (unsigned i = 0; i < 2; i++) {
         nir_scalar mask = nir_scalar_chase_alu_src(s, i);
         if (nir_scalar_is_const(mask) && nir_scalar_as_uint(mask) < BITFIELD_BIT(bits))
            return true;
      }
      return false;
   case nir_op_u2u32:
      return nir_src_bit_size(alu->src[0].src) <= bits;
   case nir_op_f2u32: {
      nir_scalar f = nir_scalar_chase_alu_src(s, 0);
      if (!nir_scalar_is_alu(f) || f.def->bit_size != 32 || nir_scalar_alu_op(f) != nir_op_ffma)
         return false;

      /* Truncating 255 * saturate(x) + 0.5 gives at most 255. */
      nir_scalar bias = nir_scalar_chase_alu_src(f, 2);
      if (!nir_scalar_is_const(bias) || nir_scalar_as_float(bias) != 0.5)
         return false;
      for (unsigned i = 0; i < 2; i++) {
         nir_scalar scale = nir_scalar_chase_alu_src(f, i);
         nir_scalar x = nir_scalar_chase_alu_src(f, 1 - i);
         if (nir_scalar_is_const(scale) && nir_scalar_as_float(scale) == 255.0 &&
             nir_scalar_is_alu(x) && nir_scalar_alu_op(x) == nir_op_fsat)
            return true;
      }
      return false;
   }
   case nir_op_ior:
   case nir_op_iadd:
      for (unsigned i = 0; i < 2; i++) {
         nir_alu_instr *hi = nir_def_as_alu_or_null(alu->src[i].src.ssa);
         unsigned shift = g2_pack_shift(hi);
         if (shift && shift < bits &&
             g2_fits_packed_field(nir_scalar_chase_alu_src(s, 1 - i), shift) &&
             g2_fits_packed_field(nir_scalar_chase_alu_src(nir_get_scalar(&hi->def, 0), 0),
                                  bits - shift))
            return true;
      }
      return false;
   default:
      return false;
   }
}

static bool
g2_emit_packed_add(bi_builder *b, nir_alu_instr *alu, bi_index dst, bi_index a, bi_index c)
{
   for (unsigned i = 0; i < 2; i++) {
      nir_alu_instr *hi = nir_def_as_alu_or_null(alu->src[i].src.ssa);
      unsigned shift = g2_pack_shift(hi);
      if (!shift || !list_is_singular(&hi->def.uses))
         continue;
      nir_scalar lo = nir_scalar_chase_alu_src(nir_get_scalar(&alu->def, 0), 1 - i);
      if (!g2_fits_packed_field(lo, shift))
         continue;

      bi_lshift_or_i32_to(b, dst, bi_alu_src_index(b, hi->src[0], 1),
                          i ? a : c, bi_imm_u8(shift));
      return true;
   }
   return false;
}

static void
bi_emit_alu(bi_builder *b, nir_alu_instr *instr)
{
   bi_index dst = bi_def_index(&instr->def);
   unsigned srcs = nir_op_infos[instr->op].num_inputs;
   unsigned sz = instr->def.bit_size;
   unsigned comps = instr->def.num_components;
   unsigned src_sz = srcs > 0 ? nir_src_bit_size(instr->src[0].src) : 0;

   /* Indicate scalarness */
   if (sz == 16 && comps == 1)
      dst.swizzle = BI_SWIZZLE_H00;

   /* First, match against the various moves in NIR. These are
    * special-cased because they can operate on vectors even after
    * lowering ALU to scalar. For Bifrost, bi_alu_src_index assumes the
    * instruction is no "bigger" than SIMD-within-a-register. These moves
    * are the exceptions that need to handle swizzles specially. */

   switch (instr->op) {
   case nir_op_mov: {
      bi_index idx = bi_src_index(&instr->src[0].src);
      bi_index unoffset_srcs[4] = {idx, idx, idx, idx};

      unsigned channels[4] = {
         comps > 0 ? instr->src[0].swizzle[0] : 0,
         comps > 1 ? instr->src[0].swizzle[1] : 0,
         comps > 2 ? instr->src[0].swizzle[2] : 0,
         comps > 3 ? instr->src[0].swizzle[3] : 0,
      };

      bi_make_vec_to(b, dst, unoffset_srcs, channels, comps, src_sz);
      return;
   }

   case nir_op_vec2:
   case nir_op_vec3:
   case nir_op_vec4:
   case nir_op_vec8:
   case nir_op_vec16:
   case nir_op_pack_32_2x16_split:
   case nir_op_pack_32_4x8_split:
   case nir_op_pack_64_2x32_split: {
      bi_index unoffset_srcs[16] = {bi_null()};
      unsigned channels[16] = {0};

      for (unsigned i = 0; i < srcs; ++i) {
         assert(nir_src_bit_size(instr->src[i].src) == src_sz);
         unoffset_srcs[i] = bi_src_index(&instr->src[i].src);
         channels[i] = instr->src[i].swizzle[0];
      }

      bi_make_vec_to(b, dst, unoffset_srcs, channels, srcs, src_sz);
      return;
   }

   case nir_op_pack_32_2x16:
   case nir_op_pack_32_4x8:
   case nir_op_pack_64_2x32:
   case nir_op_pack_64_4x16: {
      bi_index idx = bi_src_index(&instr->src[0].src);
      bi_index unoffset_srcs[4] = { idx, idx, idx, idx };

      unsigned src_comps = nir_op_infos[instr->op].input_sizes[0];
      assert(src_sz * src_comps == sz);

      unsigned channels[4] = { 0 };
      for (uint32_t i = 0; i < src_comps; i++)
         channels[i] = instr->src[0].swizzle[i];

      bi_make_vec_to(b, dst, unoffset_srcs, channels, src_comps, src_sz);
      return;
   }

   case nir_op_unpack_32_2x16:
   case nir_op_unpack_32_4x8:
   case nir_op_unpack_64_2x32:
   case nir_op_unpack_64_4x16: {
      assert(comps * sz == src_sz);
      bi_index idx = bi_src_index(&instr->src[0].src);
      unsigned chan = instr->src[0].swizzle[0];
      bi_make_vec_to(b, dst, &idx, &chan, 1, src_sz);
      return;
   }

   case nir_op_unpack_32_2x16_split_x:
   case nir_op_unpack_32_2x16_split_y: {
      assert(comps <= 2);

      bi_index idx = bi_src_index(&instr->src[0].src);
      bi_index srcs[2] = {idx, idx};

      unsigned offset = instr->op == nir_op_unpack_32_2x16_split_x ? 0 : 1;
      unsigned channels[2] = {
         comps > 0 ? instr->src[0].swizzle[0] * 2 + offset : 0,
         comps > 1 ? instr->src[0].swizzle[1] * 2 + offset : 0,
      };

      bi_make_vec_to(b, dst, srcs, channels, comps, 16);
      return;
   }

   case nir_op_unpack_64_2x32_split_x:
   case nir_op_unpack_64_2x32_split_y: {
      bi_index idx = bi_src_index(&instr->src[0].src);

      unsigned offset = instr->op == nir_op_unpack_64_2x32_split_x ? 0 : 1;
      unsigned chan = instr->src[0].swizzle[0] * 2 + offset;

      bi_mov_i32_to(b, dst, bi_extract(b, idx, chan));
      return;
   }

   case nir_op_pack_uvec2_to_uint: {
      bi_index src = bi_src_index(&instr->src[0].src);

      assert(sz == 32 && src_sz == 32);
      bi_mkvec_v2i16_to(
         b, dst, bi_half(bi_extract(b, src, instr->src[0].swizzle[0]), false),
         bi_half(bi_extract(b, src, instr->src[0].swizzle[1]), false));
      return;
   }

   case nir_op_pack_uvec4_to_uint: {
      bi_index src = bi_src_index(&instr->src[0].src);

      assert(sz == 32 && src_sz == 32);

      bi_index srcs[4] = {
         bi_extract(b, src, instr->src[0].swizzle[0]),
         bi_extract(b, src, instr->src[0].swizzle[1]),
         bi_extract(b, src, instr->src[0].swizzle[2]),
         bi_extract(b, src, instr->src[0].swizzle[3]),
      };
      unsigned channels[4] = {0};
      bi_make_vec_to(b, dst, srcs, channels, 4, 8);
      return;
   }

   case nir_op_f2f16:
   case nir_op_f2f16_rtz:
   case nir_op_f2f16_rtne: {
      /* Starting with v11, we don't have V2XXX_TO_V2F16, this should have been
       * lowered before if there is more than one components */
      assert(b->shader->arch < 11 || comps == 1);
      assert(src_sz == 32);
      bi_index idx = bi_src_index(&instr->src[0].src);
      bi_index s0 = bi_extract(b, idx, instr->src[0].swizzle[0]);

      bi_instr *I;

      /* Use V2F32_TO_V2F16 if vectorized */
      if (comps == 2) {
         /* Starting with v11, we don't have V2F32_TO_V2F16, this should have
          * been lowered before if there is more than one components */
         assert(b->shader->arch < 11);
         bi_index s1 = bi_extract(b, idx, instr->src[0].swizzle[1]);
         I = bi_v2f32_to_v2f16_to(b, dst, s0, s1);
      } else {
         assert(comps == 1);
         I = bi_f32_to_f16_to(b, dst, s0);
      }

      /* Override rounding if explicitly requested. Otherwise, the
       * default rounding mode is selected by the builder. Depending
       * on the float controls required by the shader, the default
       * mode may not be nearest-even.
       */
      if (instr->op == nir_op_f2f16_rtz)
         I->round = BI_ROUND_RTZ;
      else if (instr->op == nir_op_f2f16_rtne)
         I->round = BI_ROUND_NONE; /* Nearest even */

      return;
   }

   /* Vectorized downcasts */
   case nir_op_u2u16:
   case nir_op_i2i16: {
      if (!(src_sz == 32 && comps == 2))
         break;

      bi_index idx = bi_src_index(&instr->src[0].src);
      bi_index s0 = bi_extract(b, idx, instr->src[0].swizzle[0]);
      bi_index s1 = bi_extract(b, idx, instr->src[0].swizzle[1]);

      bi_mkvec_v2i16_to(b, dst, bi_half(s0, false), bi_half(s1, false));
      return;
   }

   /* Pre-v11, we can get vector i2f32 by lowering 32-bit vector i2f16 to
    * i2f32 + f2f16 in bifrost_nir_lower_algebraic_late, which runs after
    * nir_opt_vectorize. We don't scalarize i2f32 earlier because we have
    * vector V2F16_TO_V2F32. */
   case nir_op_i2f32:
   case nir_op_u2f32: {
      if (!(src_sz == 32 && comps == 2))
         break;

      assert(b->shader->arch < 11);

      nir_alu_src *src = &instr->src[0];
      bi_index idx = bi_src_index(&src->src);
      bi_index s0 = bi_extract(b, idx, src->swizzle[0]);
      bi_index s1 = bi_extract(b, idx, src->swizzle[1]);

      bi_index d0, d1;
      if (instr->op == nir_op_i2f32) {
         d0 = bi_s32_to_f32(b, s0);
         d1 = bi_s32_to_f32(b, s1);
      } else {
         d0 = bi_u32_to_f32(b, s0);
         d1 = bi_u32_to_f32(b, s1);
      }

      bi_collect_v2i32_to(b, dst, d0, d1);

      return;
   }

   case nir_op_i2i8:
   case nir_op_u2u8: {
      /* Acts like an 8-bit swizzle */
      bi_index idx = bi_src_index(&instr->src[0].src);
      unsigned factor = src_sz / 8;
      unsigned chan[4] = {0};
      bi_index idxs[4];

      for (unsigned i = 0; i < comps; ++i) {
         idxs[i] = idx;
         chan[i] = instr->src[0].swizzle[i] * factor;
      }

      bi_make_vec_to(b, dst, idxs, chan, comps, 8);
      return;
   }

   default:
      break;
   }

   bi_index s0 =
      srcs > 0 ? bi_alu_src_index(b, instr->src[0], comps) : bi_null();
   bi_index s1 =
      srcs > 1 ? bi_alu_src_index(b, instr->src[1], comps) : bi_null();
   bi_index s2 =
      srcs > 2 ? bi_alu_src_index(b, instr->src[2], comps) : bi_null();

   switch (instr->op) {
   case nir_op_ffma:
      bi_fma_to(b, sz, dst, s0, s1, s2);
      break;

   case nir_op_fmul:
      bi_fma_to(b, sz, dst, s0, s1, bi_negzero());
      break;

   case nir_op_fadd:
      bi_fadd_to(b, sz, dst, s0, s1);
      break;

   case nir_op_fsat: {
      bi_instr *I = bi_fclamp_to(b, sz, dst, s0);
      I->clamp = BI_CLAMP_CLAMP_0_1;
      break;
   }

   case nir_op_fsat_signed: {
      bi_instr *I = bi_fclamp_to(b, sz, dst, s0);
      I->clamp = BI_CLAMP_CLAMP_M1_1;
      break;
   }

   case nir_op_fclamp_pos: {
      bi_instr *I = bi_fclamp_to(b, sz, dst, s0);
      I->clamp = BI_CLAMP_CLAMP_0_INF;
      break;
   }

   case nir_op_fneg:
      bi_fabsneg_to(b, sz, dst, bi_neg(s0));
      break;

   case nir_op_fabs:
      bi_fabsneg_to(b, sz, dst, bi_abs(s0));
      break;

   case nir_op_fsin:
      bi_lower_fsincos_32(b, dst, s0, false);
      break;

   case nir_op_fcos:
      bi_lower_fsincos_32(b, dst, s0, true);
      break;

   case nir_op_fexp2:
      assert(sz == 32); /* should've been lowered */

      if (b->shader->quirks & BIFROST_NO_FP32_TRANSCENDENTALS)
         bi_lower_fexp2_32(b, dst, s0);
      else
         bi_fexp_32(b, dst, s0, bi_imm_f32(1.0f));

      break;

   case nir_op_flog2:
      assert(sz == 32); /* should've been lowered */

      if (b->shader->quirks & BIFROST_NO_FP32_TRANSCENDENTALS)
         bi_lower_flog2_32(b, dst, s0);
      else
         bi_flog2_32(b, dst, s0);

      break;

   case nir_op_fpow:
      assert(sz == 32); /* should've been lowered */

      if (b->shader->quirks & BIFROST_NO_FP32_TRANSCENDENTALS)
         bi_lower_fpow_32(b, dst, s0, s1);
      else
         bi_fpow_32(b, dst, s0, s1);

      break;

   case nir_op_frexp_exp:
      /* v11 removed FREXPE.v2f16 */
      assert(src_sz == 32 || (b->shader->arch < 11 && src_sz == 16));
      bi_frexpe_to(b, sz, dst, s0, false, false);
      break;

   case nir_op_frexp_sig:
      /* v11 removed FREXPM.v2f16 */
      assert(src_sz == 32 || (b->shader->arch < 11 && src_sz == 16));
      bi_frexpm_to(b, sz, dst, s0, false, false);
      break;

   case nir_op_ldexp:
      assert(sz == 32 && "should be lowered");
      bi_ldexp_to(b, sz, dst, s0, s1);
      break;

   case nir_op_ldexp16_pan:
      assert(sz == 16);
      bi_ldexp_to(b, sz, dst, s0, s1);
      break;

   case nir_op_bcsel_pan:
      assert(sz <= 32);
      bi_mux_to(b, sz, dst, s2, s1, s0, BI_MUX_INT_ZERO);
      break;

   case nir_op_extract_u8:
   case nir_op_extract_i8: {
      if (sz == 32) {
         assert(comps == 1 && "should be scalarized");
         unsigned byte = nir_alu_src_as_uint(instr->src[1]);
         if (instr->op == nir_op_extract_i8)
            bi_s8_to_s32_to(b, dst, bi_byte(s0, byte));
         else
            bi_u8_to_u32_to(b, dst, bi_byte(s0, byte));
      } else if (sz == 16) {
         assert(comps <= 2);
         const unsigned byte_x = nir_alu_src_comp_as_uint(instr->src[1], 0);
         const unsigned byte_y = comps == 1 ? byte_x :
                                 nir_alu_src_comp_as_uint(instr->src[1], 1);
         assert(byte_x < 2 && byte_y < 2);

         /* Construct the swizzle for the select.  We know it's valid because
          * it's guaranteed to be a BXXYY swizzle, even when composed with
          * s0.swizzle.
          */
         enum bi_swizzle swizzle = BI_SWIZZLE_H01;
         const unsigned bytes[4] = { byte_x, byte_x, 2 + byte_y, 2 + byte_y };
         bool valid = bi_swizzle_from_byte_channels(bytes, &swizzle);
         assert(valid);

         valid = bi_try_compose_swizzles(&swizzle, swizzle, s0.swizzle);
         assert(valid);

         bi_index src = s0;
         src.swizzle = swizzle;

         if (instr->op == nir_op_extract_i8)
            bi_v2s8_to_v2s16_to(b, dst, src);
         else
            bi_v2u8_to_v2u16_to(b, dst, src);
      } else {
         UNREACHABLE("should be lowered");
      }
      break;
   }

   case nir_op_extract_u16:
   case nir_op_extract_i16: {
      assert(comps == 1 && "should be scalarized");
      assert(src_sz == 32 && "should be lowered");
      unsigned half = nir_alu_src_as_uint(instr->src[1]);
      assert(half == 0 || half == 1);

      if (instr->op == nir_op_extract_i16)
         bi_s16_to_s32_to(b, dst, bi_half(s0, half));
      else
         bi_u16_to_u32_to(b, dst, bi_half(s0, half));
      break;
   }

   case nir_op_insert_u16: {
      assert(comps == 1 && "should be scalarized");
      unsigned half = nir_alu_src_as_uint(instr->src[1]);
      assert(half == 0 || half == 1);

      if (half == 0)
         bi_u16_to_u32_to(b, dst, bi_half(s0, 0));
      else
         bi_mkvec_v2i16_to(b, dst, bi_imm_u16(0), bi_half(s0, 0));
      break;
   }

   case nir_op_pack_half_2x16_split:
      /* On v11+, V2F32_TO_V2F16 is gone. This should be lowered in
       * bifrost_nir_lower_algebraic_late. */
      assert(b->shader->arch < 11);

      bi_v2f32_to_v2f16_to(b, dst, s0, s1);
      break;

   case nir_op_ishl:
      bi_lshift_or_to(b, sz, dst, s0, bi_zero(), bi_byte(s1, 0));
      break;
   case nir_op_ushr:
      bi_rshift_or_to(b, sz, dst, s0, bi_zero(), bi_byte(s1, 0), false);
      break;

   case nir_op_ishr:
      if (b->shader->arch >= 9)
         bi_rshift_or_to(b, sz, dst, s0, bi_zero(), bi_byte(s1, 0), true);
      else
         bi_arshift_to(b, sz, dst, s0, bi_null(), bi_byte(s1, 0));
      break;

   case nir_op_imin:
   case nir_op_umin:
      bi_csel_to(b, nir_op_infos[instr->op].input_types[0], sz, dst, s0, s1, s0,
                 s1, BI_CMPF_LT);
      break;

   case nir_op_imax:
   case nir_op_umax:
      bi_csel_to(b, nir_op_infos[instr->op].input_types[0], sz, dst, s0, s1, s0,
                 s1, BI_CMPF_GT);
      break;

   case nir_op_f2f32:
      bi_f16_to_f32_to(b, dst, s0);
      break;

   case nir_op_fquantize2f16: {
      bi_instr *f16 =
         bi_f32_to_f16_to(b, bi_half(bi_temp(b->shader), false), s0);

      if (b->shader->arch < 9) {
         /* Bifrost has psuedo-ftz on conversions, that is lowered to an ftz
          * flag in the clause header */
         f16->ftz = true;
      } else {
         /* Valhall doesn't have clauses, and uses a separate flush
          * instruction */
         f16 = bi_flush_to(b, 16, bi_half(bi_temp(b->shader), false), f16->dest[0]);
         f16->ftz = true;
      }

      bi_instr *f32 = bi_f16_to_f32_to(b, dst, f16->dest[0]);

      if (b->shader->arch < 9)
         f32->ftz = true;

      break;
   }

   case nir_op_f2i32:
   case nir_op_f2i32_rtne: {
      /* v11 removed F16_TO_S32 */
      assert(src_sz == 32 || (b->shader->arch < 11 && src_sz == 16));

      bi_instr *I;
      if (src_sz == 32)
         I = bi_f32_to_s32_to(b, dst, s0);
      else
         I = bi_f16_to_s32_to(b, dst, s0);

      if (instr->op == nir_op_f2i32_rtne)
         I->round = BI_ROUND_NONE;
      break;
   }

   /* Note 32-bit sources => no vectorization, so 32-bit works */
   case nir_op_f2u16:
      /* v11 removed V2F16_TO_V2U16 */
      assert(src_sz == 32 || (b->shader->arch < 11 && src_sz == 16));

      if (src_sz == 32)
         bi_f32_to_u32_to(b, dst, s0);
      else
         bi_v2f16_to_v2u16_to(b, dst, s0);
      break;

   case nir_op_f2i16:
      /* v11 removed V2F16_TO_V2S16 */
      assert(src_sz == 32 || (b->shader->arch < 11 && src_sz == 16));

      if (src_sz == 32)
         bi_f32_to_s32_to(b, dst, s0);
      else
         bi_v2f16_to_v2s16_to(b, dst, s0);
      break;

   case nir_op_f2u32:
   case nir_op_f2u32_rtne: {
      /* v11 removed F16_TO_U32 */
      assert(src_sz == 32 || (b->shader->arch < 11 && src_sz == 16));

      bi_instr *I;
      if (src_sz == 32)
         I = bi_f32_to_u32_to(b, dst, s0);
      else
         I = bi_f16_to_u32_to(b, dst, s0);

      if (instr->op == nir_op_f2u32_rtne)
         I->round = BI_ROUND_NONE;
      break;
   }

   case nir_op_u2f16:
      /* Starting with v11, we don't have V2XXX_TO_V2F16, this should have been
       * lowered before by algebraic. */
      assert(b->shader->arch < 11);

      /* V2I32_TO_V2F16 does not exist */
      assert((src_sz == 16 || src_sz == 8) && "should be lowered");

      if (src_sz == 16)
         bi_v2u16_to_v2f16_to(b, dst, s0);
      else if (src_sz == 8)
         bi_v2u8_to_v2f16_to(b, dst, bi_swiz_b01(s0));
      break;

   case nir_op_u2f32:
      /* v11 removed U16_TO_F32 and U8_TO_F32 */
      assert(src_sz == 32 || (b->shader->arch < 11 && (src_sz == 16 || src_sz == 8)));

      if (src_sz == 32)
         bi_u32_to_f32_to(b, dst, s0);
      else if (src_sz == 16)
         bi_u16_to_f32_to(b, dst, s0);
      else
         bi_u8_to_f32_to(b, dst, s0);
      break;

   case nir_op_i2f16:
      /* Starting with v11, we don't have V2XXX_TO_V2F16, this should have been
       * lowered before by algebraic. */
      assert(b->shader->arch < 11);

      /* V2I32_TO_V2F16 does not exist */
      assert((src_sz == 16 || src_sz == 8) && "should be lowered");

      if (src_sz == 16)
         bi_v2s16_to_v2f16_to(b, dst, s0);
      else if (src_sz == 8)
         bi_v2s8_to_v2f16_to(b, dst, bi_swiz_b01(s0));
      break;

   case nir_op_i2f32:
      /* v11 removed S16_TO_F32 and S8_TO_F32 */
      assert(src_sz == 32 || (b->shader->arch < 11 && (src_sz == 16 || src_sz == 8)));

      if (src_sz == 32)
         bi_s32_to_f32_to(b, dst, s0);
      else if (src_sz == 16)
         bi_s16_to_f32_to(b, dst, s0);
      else if (src_sz == 8)
         bi_s8_to_f32_to(b, dst, s0);
      break;

   case nir_op_i2i32:
      assert(src_sz == 32 || src_sz == 16 || src_sz == 8);

      if (src_sz == 32)
         bi_mov_i32_to(b, dst, s0);
      else if (src_sz == 16)
         bi_s16_to_s32_to(b, dst, s0);
      else if (src_sz == 8)
         bi_s8_to_s32_to(b, dst, s0);
      break;

   case nir_op_u2u32:
      assert(src_sz == 32 || src_sz == 16 || src_sz == 8);

      if (src_sz == 32)
         bi_mov_i32_to(b, dst, s0);
      else if (src_sz == 16)
         bi_u16_to_u32_to(b, dst, s0);
      else if (src_sz == 8)
         bi_u8_to_u32_to(b, dst, s0);

      break;

   case nir_op_i2i16:
      assert(src_sz == 8 || src_sz == 32);

      if (src_sz == 8)
         bi_v2s8_to_v2s16_to(b, dst, bi_swiz_b01(s0));
      else
         bi_mov_i32_to(b, dst, s0);
      break;

   case nir_op_u2u16:
      assert(src_sz == 8 || src_sz == 32);

      if (src_sz == 8)
         bi_v2u8_to_v2u16_to(b, dst, bi_swiz_b01(s0));
      else
         bi_mov_i32_to(b, dst, s0);
      break;

   case nir_op_b2i8:
   case nir_op_b2i16:
   case nir_op_b2i32:
      bi_mux_to(b, sz, dst, bi_imm_u8(0), bi_imm_uintN(1, sz), s0,
                BI_MUX_INT_ZERO);
      break;

   case nir_op_ieq_pan:
   case nir_op_ine_pan:
   case nir_op_ilt_pan:
   case nir_op_ige_pan:
      bi_icmp_to(b, nir_type_int, sz, dst, s0, s1, bi_translate_cmpf(instr->op),
                 BI_RESULT_TYPE_M1);
      break;

   case nir_op_ult_pan:
   case nir_op_uge_pan:
      bi_icmp_to(b, nir_type_uint, sz, dst, s0, s1,
                 bi_translate_cmpf(instr->op), BI_RESULT_TYPE_M1);
      break;

   case nir_op_feq_pan:
   case nir_op_fneu_pan:
   case nir_op_flt_pan:
   case nir_op_fge_pan:
      bi_fcmp_to(b, sz, dst, s0, s1, bi_translate_cmpf(instr->op),
                 BI_RESULT_TYPE_M1);
      break;

   case nir_op_fround_even:
   case nir_op_fceil:
   case nir_op_ffloor:
   case nir_op_ftrunc: {
      /* On v11+, FROUND.v2s16 is gone, we lower this in nir_lower_bit_size */
      assert(sz != 16 || b->shader->arch < 11);

      enum bi_round round = bi_nir_round(instr->op);

      /* On v11+, FROUND does not flush subnormals to zero even when configured
       * in the shader program header */
      if (b->shader->arch >= 11 &&
          (round == BI_ROUND_RTP || round == BI_ROUND_RTN) &&
          b->shader->ftz_fp32) {
         bi_instr *flush = bi_flush_to(b, 32, bi_temp(b->shader), s0);
         flush->ftz = true;
         s0 = flush->dest[0];
      }

      bi_fround_to(b, sz, dst, s0, round);
      break;
   }

   case nir_op_fmin:
      bi_fmin_to(b, sz, dst, s0, s1);
      break;

   case nir_op_fmax:
      bi_fmax_to(b, sz, dst, s0, s1);
      break;

   case nir_op_iadd:
      if (sz == 32 && comps == 1 && b->shader->arch == 15 &&
          !b->shader->nir->info.internal && (pan_g2_latency() & BITFIELD_BIT(25)) &&
          g2_emit_packed_add(b, instr, dst, s0, s1))
         break;
      if (sz == 64) {
         assert(b->shader->arch >= 9);
         s0 = bi_materialize_i64_for_shadd(b, s0);
         s1 = bi_materialize_i64_for_shadd(b, s1);
         bi_shaddx_s64_to(b, dst, s0, s1, 0);
         bi_index dsts[4] = {bi_null(), bi_null(), bi_null(), bi_null()};
         bi_emit_split_i32(b, dsts, dst, 2);
         bi_cache_collect(b, dst, dsts, 2);
      } else
         bi_iadd_to(b, nir_type_int, sz, dst, s0, s1, false);
      break;

   case nir_op_iadd_sat:
      bi_iadd_to(b, nir_type_int, sz, dst, s0, s1, true);
      break;

   case nir_op_uadd_sat:
      bi_iadd_to(b, nir_type_uint, sz, dst, s0, s1, true);
      break;

   case nir_op_ihadd:
      /* v11 removed HADD */
      assert(b->shader->arch < 11);
      bi_hadd_to(b, nir_type_int, sz, dst, s0, s1, BI_ROUND_RTN);
      break;

   case nir_op_irhadd:
      /* v11 removed HADD */
      assert(b->shader->arch < 11);
      bi_hadd_to(b, nir_type_int, sz, dst, s0, s1, BI_ROUND_RTP);
      break;

   case nir_op_uhadd:
      /* v11 removed HADD */
      assert(b->shader->arch < 11);
      bi_hadd_to(b, nir_type_uint, sz, dst, s0, s1, BI_ROUND_RTN);
      break;

   case nir_op_urhadd:
      /* v11 removed HADD */
      assert(b->shader->arch < 11);
      bi_hadd_to(b, nir_type_uint, sz, dst, s0, s1, BI_ROUND_RTP);
      break;

   case nir_op_ineg:
      bi_isub_to(b, nir_type_int, sz, dst, bi_zero(), s0, false);
      break;

   case nir_op_isub:
      bi_isub_to(b, nir_type_int, sz, dst, s0, s1, false);
      break;

   case nir_op_isub_sat:
      bi_isub_to(b, nir_type_int, sz, dst, s0, s1, true);
      break;

   case nir_op_usub_sat:
      bi_isub_to(b, nir_type_uint, sz, dst, s0, s1, true);
      break;

   case nir_op_imul:
      bi_imul_to(b, sz, dst, s0, s1);
      break;

   case nir_op_iabs:
      bi_iabs_to(b, sz, dst, s0);
      break;

   case nir_op_iand: {
      /* PAN_G2_ISEL2 bit 7: a small mask of the output word reads the word in place. Only a
       * constant from the table may stand next to a special FAU word. */
      if (b->shader->arch == 15 && sz == 32 && (pan_g2_isel2() & BITFIELD_BIT(7))) {
         bool done = false;
         for (unsigned i = 0; i < 2 && !done; i++) {
            nir_intrinsic_instr *word = nir_src_as_intrinsic(instr->src[i].src);
            if (!word || word->intrinsic != nir_intrinsic_load_shader_output_pan ||
                !nir_src_is_const(instr->src[1 - i].src))
               continue;

            const uint32_t mask =
               nir_src_comp_as_uint(instr->src[1 - i].src, instr->src[1 - i].swizzle[0]);
            if (mask < 0x80 && !bi_is_null(va_lut_index_8(mask))) {
               bi_lshift_and_i32_to(b, dst, bi_imm_u32(mask),
                                    bi_fau(BIR_FAU_SHADER_OUTPUT, false), bi_imm_u8(0));
               done = true;
            }
         }
         if (done)
            break;
      }
      bi_lshift_and_to(b, sz, dst, s0, s1, bi_imm_u8(0));
      break;
   }

   case nir_op_ior:
      bi_lshift_or_to(b, sz, dst, s0, s1, bi_imm_u8(0));
      break;

   case nir_op_ixor:
      bi_lshift_xor_to(b, sz, dst, s0, s1, bi_imm_u8(0));
      break;

   case nir_op_inot:
      bi_lshift_or_to(b, sz, dst, bi_zero(), bi_not(s0), bi_imm_u8(0));
      break;

   case nir_op_frsq:
      if (sz == 32 && b->shader->quirks & BIFROST_NO_FP32_TRANSCENDENTALS)
         bi_lower_frsq_32(b, dst, s0);
      else
         bi_frsq_to(b, sz, dst, s0);
      break;

   case nir_op_frcp: {
      /* NIR lowers sqrt(x) to rcp(rsq(x)); v15 has FSQRT.f32 (bit 19 as for FLOG). */
      nir_alu_instr *rsq = nir_def_as_alu_or_null(instr->src[0].src.ssa);
      if (sz == 32 && bi_v15_table(b) && rsq && rsq->op == nir_op_frsq &&
          rsq->def.bit_size == 32 && rsq->def.num_components == 1) {
         bi_v15_table_to(b, dst, bi_alu_src_index(b, rsq->src[0], 1), 3);
         break;
      }
      if (sz == 32 && b->shader->quirks & BIFROST_NO_FP32_TRANSCENDENTALS)
         bi_lower_frcp_32(b, dst, s0);
      else
         bi_frcp_to(b, sz, dst, s0);
      break;
   }

   case nir_op_uclz:
      bi_clz_to(b, sz, dst, s0, false);
      break;

   case nir_op_bit_count:
      assert(sz == 32 && src_sz == 32 && "should've been lowered");
      bi_popcount_i32_to(b, dst, s0);
      break;

   case nir_op_bitfield_reverse:
      assert(sz == 32 && src_sz == 32 && "should've been lowered");
      bi_bitrev_i32_to(b, dst, s0);
      break;

   case nir_op_bitfield_select:
      /* Bifrost doesn't have MUX.v4i8.bit but that's okay because MUX.v4i8
       * can't swizzle on Bifrost anyway so we can just use MUX.i32.
       */
      if (b->shader->arch < 9 && sz == 8)
         bi_mux_i32_to(b, dst, s1, s2, s0, BI_MUX_BIT);
      else
         bi_mux_to(b, sz, dst, s1, s2, s0, BI_MUX_BIT);
      break;

   case nir_op_ufind_msb: {
      bi_index clz = bi_clz(b, src_sz, s0, false);

      if (sz == 8)
         clz = bi_byte(clz, 0);
      else if (sz == 16)
         clz = bi_half(clz, false);

      bi_isub_u32_to(b, dst, bi_imm_u32(src_sz - 1), clz, false);
      break;
   }
   case nir_op_udot_4x8_uadd_sat:
   case nir_op_udot_4x8_uadd: {
      assert(b->shader->arch >= 9);
      bi_idpadd_v4u8_to(b, dst, s0, s1, s2,
                        instr->op == nir_op_udot_4x8_uadd_sat);
      break;
   }
   case nir_op_sdot_4x8_iadd_sat:
   case nir_op_sdot_4x8_iadd: {
      assert(b->shader->arch >= 9);
      bi_idpadd_v4s8_to(b, dst, s0, s1, s2,
                        instr->op == nir_op_sdot_4x8_iadd_sat);
      break;
   }

   default:
      fprintf(stderr, "Unhandled ALU op %s\n", nir_op_infos[instr->op].name);
      UNREACHABLE("Unknown ALU op");
   }
}

static enum bi_dimension
valhall_tex_dimension(enum glsl_sampler_dim dim)
{
   switch (dim) {
   case GLSL_SAMPLER_DIM_1D:
   case GLSL_SAMPLER_DIM_BUF:
      return BI_DIMENSION_1D;

   case GLSL_SAMPLER_DIM_2D:
   case GLSL_SAMPLER_DIM_MS:
   case GLSL_SAMPLER_DIM_EXTERNAL:
   case GLSL_SAMPLER_DIM_RECT:
   case GLSL_SAMPLER_DIM_SUBPASS:
   case GLSL_SAMPLER_DIM_SUBPASS_MS:
      return BI_DIMENSION_2D;

   case GLSL_SAMPLER_DIM_3D:
      return BI_DIMENSION_3D;

   case GLSL_SAMPLER_DIM_CUBE:
      return BI_DIMENSION_CUBE;

   default:
      UNREACHABLE("Unknown sampler dim type");
   }
}

static bool
g2_pair_fetch_enabled(const bi_context *ctx)
{
   return ctx->arch == 15 && ctx->stage == MESA_SHADER_COMPUTE &&
          !ctx->nir->info.internal && !ctx->nir->info.workgroup_size_variable &&
          ctx->nir->info.workgroup_size[0] >= 8 && (pan_g2_latency() & BITFIELD_BIT(24));
}

/* Locality hint only. Accept the corresponding global ID component plus
 * uniform offsets, optionally wrapped with a uniform mask. Mixing X and Y
 * or indexing from an earlier sample can make adjacent reads much slower.
 */
static bool
g2_fetch_axis(nir_scalar coord, unsigned axis)
{
   for (unsigned i = 0; i < 8 && nir_scalar_is_alu(coord); ++i) {
      nir_op op = nir_scalar_alu_op(coord);
      if (op != nir_op_iadd && (i || op != nir_op_iand))
         return false;

      nir_alu_instr *alu = nir_scalar_as_alu(coord);
      bool a = nir_src_is_divergent(&alu->src[0].src);
      bool b = nir_src_is_divergent(&alu->src[1].src);
      if (a == b)
         return false;
      coord = nir_scalar_chase_alu_src(coord, a ? 0 : 1);
   }

   return nir_scalar_is_intrinsic(coord) &&
          nir_scalar_intrinsic_op(coord) == nir_intrinsic_load_global_invocation_id &&
          coord.comp == axis;
}

static void
bi_emit_tex_valhall(bi_builder *b, nir_tex_instr *tex)
{
   nir_def *tex_h = NULL, *sr0 = NULL, *sr1 = NULL;
   for (unsigned i = 0; i < tex->num_srcs; i++) {
      switch (tex->src[i].src_type) {
      case nir_tex_src_texture_handle: tex_h =  tex->src[i].src.ssa; break;
      case nir_tex_src_backend1:       sr0 =    tex->src[i].src.ssa; break;
      case nir_tex_src_backend2:       sr1 =    tex->src[i].src.ssa; break;
      default: UNREACHABLE("Unknown texture source");
      }
   }

   struct pan_va_tex_flags flags;
   STATIC_ASSERT(sizeof(tex->backend_flags) == sizeof(flags));
   memcpy(&flags, &tex->backend_flags, sizeof(flags));
   assert(!flags.projection_enable);

   bi_index src0 = bi_extract(b, bi_def_index(tex_h), 0);
   bi_index src1 = bi_extract(b, bi_def_index(tex_h), 1);

   unsigned sr_count = 0;
   bi_index sr_comps[8];
   for (unsigned i = 0; i < sr0->num_components; i++)
      sr_comps[sr_count++] = bi_extract(b, bi_def_index(sr0), i);
   if (sr1 != NULL) {
      for (unsigned i = 0; i < sr1->num_components; i++)
         sr_comps[sr_count++] = bi_extract(b, bi_def_index(sr1), i);
   }

   bi_index sr = bi_temp(b->shader);
   bi_emit_collect_to(b, sr, sr_comps, sr_count);

   const enum bi_dimension dim = valhall_tex_dimension(tex->sampler_dim);
   const enum bi_register_format regfmt = bi_reg_fmt_for_nir(tex->dest_type);
   const unsigned read = nir_def_components_read(&tex->def);
   unsigned mask = read;
   bi_index dest = bi_temp(b->shader);

   /* TEX_DUAL: the low half of the def is the first texture, written with any mask; the
    * high half is the second, written as its first dual_comps components from the next
    * register on. */
   unsigned comps = tex->def.num_components, dual_comps = 0;
   if (tex->op == nir_texop_dual_pan) {
      comps /= 2;
      dual_comps = MAX2(util_last_bit(read >> comps), 1);
      mask = (read & BITFIELD_MASK(comps)) ? (read & BITFIELD_MASK(comps)) : 1;
   }

   switch (tex->op) {
   case nir_texop_dual_pan: {
      bi_instr *I =
         bi_tex_single_to(b, dest, sr, src0, src1, flags.array_enable, dim,
                          regfmt, flags.compare_enable, flags.texel_offset,
                          flags.lod_mode, flags.wide_indices, mask, sr_count);
      I->tex_dual_comps = dual_comps;
      break;
   }
   case nir_texop_tex:
   case nir_texop_txb:
   case nir_texop_txl:
   case nir_texop_txd:
      bi_tex_single_to(b, dest, sr, src0, src1, flags.array_enable, dim,
                       regfmt, flags.compare_enable, flags.texel_offset,
                       flags.lod_mode, flags.wide_indices,
                       mask, sr_count);
      break;
   case nir_texop_txf:
   case nir_texop_txf_ms: {
      bi_instr *I = bi_tex_fetch_to(b, dest, sr, src0, src1, flags.array_enable, dim,
                                    regfmt, flags.texel_offset, flags.wide_indices,
                                    mask, sr_count);
      if (tex->op == nir_texop_txf && sr0->num_components == 2 &&
          g2_pair_fetch_enabled(b->shader) && !tex->instr.block->divergent)
         I->g2_linear_fetch = g2_fetch_axis(nir_scalar_resolved(sr0, 0), 0) &&
                              g2_fetch_axis(nir_scalar_resolved(sr0, 1), 1);
      break;
   }
   case nir_texop_tg4:
      bi_tex_gather_to(b, dest, sr, src0, src1, flags.array_enable, dim,
                       tex->component, false, regfmt, flags.compare_enable,
                       flags.texel_offset, flags.wide_indices,
                       mask, sr_count);
      break;
   case nir_texop_gradient_pan: {
      bi_instr *I =
         bi_tex_gradient_to(b, dest, sr, src0, src1, dim,
                            flags.wide_indices,
                            mask, sr_count);
      I->force_delta_enable = flags.force_delta_enable;
      I->derivative_enable = flags.derivative_enable;
      I->lod_clamp_disable = flags.lod_clamp_disable;
      I->lod_bias_disable = flags.lod_bias_disable;
      I->register_format = BI_REGISTER_FORMAT_U32;
      break;
   }
   default:
      UNREACHABLE("Unhandled Valhall texture op");
   }

   unsigned bits = util_bitcount(mask) * tex->def.bit_size;
   const unsigned dual_base = DIV_ROUND_UP(bits, 32) * (32 / tex->def.bit_size);
   if (dual_comps)
      bits = ALIGN_POT(bits, 32) + dual_comps * tex->def.bit_size;

   bi_emit_cached_split(b, dest, bits);
   bi_index dest8[8] = { dest, dest, dest, dest, dest, dest, dest, dest };

   unsigned channel[8] = { };
   for (unsigned i = 0; i < tex->def.num_components; i++) {
      if (!(read & BITFIELD_BIT(i)))
         continue;
      if (i < comps)
         channel[i] = util_bitcount(mask & BITFIELD_MASK(i));
      else
         channel[i] = dual_base + (i - comps);
   }

   bi_make_vec_to(b, bi_def_index(&tex->def), dest8, channel,
                  tex->def.num_components, tex->def.bit_size);
}

static void
bi_emit_phi(bi_builder *b, nir_phi_instr *instr)
{
   unsigned nr_srcs = exec_list_length(&instr->srcs);
   bi_instr *I = bi_phi_to(b, bi_def_index(&instr->def), nr_srcs);

   /* Deferred */
   I->phi = instr;
}

/* Look up the AGX block corresponding to a given NIR block. Used when
 * translating phi nodes after emitting all blocks.
 */
static bi_block *
bi_from_nir_block(bi_context *ctx, nir_block *block)
{
   return ctx->indexed_nir_blocks[block->index];
}

static void
bi_emit_phi_deferred(bi_context *ctx, bi_block *block, bi_instr *I)
{
   nir_phi_instr *phi = I->phi;

   /* Guaranteed by lower_phis_to_scalar */
   assert(phi->def.bit_size * phi->def.num_components <= 32);

   nir_foreach_phi_src(src, phi) {
      bi_block *pred = bi_from_nir_block(ctx, src->pred);
      unsigned i = bi_predecessor_index(block, pred);
      assert(i < I->nr_srcs);

      I->src[i] = bi_src_index(&src->src);
   }

   I->phi = NULL;
}

static void
bi_emit_phis_deferred(bi_context *ctx)
{
   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block(block, I) {
         if (I->op == BI_OPCODE_PHI)
            bi_emit_phi_deferred(ctx, block, I);
      }
   }
}

static void
bi_emit_instr(bi_builder *b, struct nir_instr *instr)
{
   switch (instr->type) {
   case nir_instr_type_load_const:
      bi_emit_load_const(b, nir_instr_as_load_const(instr));
      break;

   case nir_instr_type_intrinsic:
      bi_emit_intrinsic(b, nir_instr_as_intrinsic(instr));
      break;

   case nir_instr_type_alu:
      bi_emit_alu(b, nir_instr_as_alu(instr));
      break;

   case nir_instr_type_tex:
      assert(b->shader->arch >= 9);
      bi_emit_tex_valhall(b, nir_instr_as_tex(instr));
      break;

   case nir_instr_type_jump:
      bi_emit_jump(b, nir_instr_as_jump(instr));
      break;

   case nir_instr_type_phi:
      bi_emit_phi(b, nir_instr_as_phi(instr));
      break;

   default:
      UNREACHABLE("should've been lowered");
   }
}

static bi_block *
create_empty_block(bi_context *ctx)
{
   bi_block *blk = rzalloc(ctx, bi_block);

   util_dynarray_init(&blk->predecessors, blk);


   return blk;
}

static bi_block *
emit_block(bi_context *ctx, nir_block *block)
{
   if (ctx->after_block) {
      ctx->current_block = ctx->after_block;
      ctx->after_block = NULL;
   } else {
      ctx->current_block = create_empty_block(ctx);
   }

   list_addtail(&ctx->current_block->link, &ctx->blocks);
   list_inithead(&ctx->current_block->instructions);

   bi_builder _b = bi_init_builder(ctx, bi_after_block(ctx->current_block));

   ctx->indexed_nir_blocks[block->index] = ctx->current_block;

   nir_foreach_instr(instr, block) {
      _b.debug_info = instr->has_debug_info ? nir_instr_get_debug_info(instr) : NULL;
      bi_emit_instr(&_b, instr);
   }

   return ctx->current_block;
}

static void
emit_if(bi_context *ctx, nir_if *nif)
{
   bi_block *before_block = ctx->current_block;

   /* Speculatively emit the branch, but we can't fill it in until later */
   bi_builder _b = bi_init_builder(ctx, bi_after_block(ctx->current_block));
   bi_index cond = bi_half(bi_src_index(&nif->condition), false);
   enum bi_cmpf cmpf = BI_CMPF_EQ;

   /* PAN_G2_ISEL bit 0: the branch can test all 32 bits of a word, so a condition that only
    * compares a word with zero needs no compare. The compare is left for DCE. */
   nir_instr *def = nir_def_instr(nif->condition.ssa);
   if (ctx->arch >= 15 && (pan_g2_isel() & 1) &&
       def->type == nir_instr_type_alu) {
      nir_alu_instr *alu = nir_instr_as_alu(def);

      if ((alu->op == nir_op_ine_pan || alu->op == nir_op_ieq_pan) &&
          alu->def.num_components == 1 &&
          nir_src_bit_size(alu->src[0].src) == 32) {
         for (unsigned s = 0; s < 2; s++) {
            if (nir_src_is_const(alu->src[s].src) &&
                nir_src_comp_as_uint(alu->src[s].src,
                                     alu->src[s].swizzle[0]) == 0) {
               cond = bi_alu_src_index(&_b, alu->src[1 - s], 1);
               cmpf = alu->op == nir_op_ine_pan ? BI_CMPF_EQ : BI_CMPF_NE;
               break;
            }
         }
      }
   }

   bi_instr *then_branch = bi_branchz_i16(&_b, cond, bi_zero(), cmpf);

   /* Emit the two subblocks. */
   bi_block *then_block = emit_cf_list(ctx, &nif->then_list);
   bi_block *end_then_block = ctx->current_block;

   /* Emit second block */

   bi_block *else_block = emit_cf_list(ctx, &nif->else_list);
   bi_block *end_else_block = ctx->current_block;
   ctx->after_block = create_empty_block(ctx);

   /* Now that we have the subblocks emitted, fix up the branches */

   assert(then_block);
   assert(else_block);

   then_branch->branch_target = else_block;

   /* Emit a jump from the end of the then block to the end of the else */
   _b.cursor = bi_after_block(end_then_block);
   bi_instr *then_exit = bi_jump(&_b, bi_zero());
   then_exit->branch_target = ctx->after_block;

   bi_block_add_successor(end_then_block, then_exit->branch_target);
   bi_block_add_successor(end_else_block, ctx->after_block); /* fallthrough */

   bi_block_add_successor(before_block,
                          then_branch->branch_target); /* then_branch */
   bi_block_add_successor(before_block, then_block);   /* fallthrough */
}

static void
emit_loop(bi_context *ctx, nir_loop *nloop)
{
   assert(!nir_loop_has_continue_construct(nloop));

   /* Remember where we are */
   bi_block *start_block = ctx->current_block;

   bi_block *saved_break = ctx->break_block;
   bi_block *saved_continue = ctx->continue_block;

   ctx->continue_block = create_empty_block(ctx);
   ctx->break_block = create_empty_block(ctx);
   ctx->after_block = ctx->continue_block;
   ctx->after_block->loop_header = true;

   /* Emit the body itself */
   emit_cf_list(ctx, &nloop->body);

   /* Branch back to loop back */
   bi_builder _b = bi_init_builder(ctx, bi_after_block(ctx->current_block));
   bi_instr *I = bi_jump(&_b, bi_zero());
   I->branch_target = ctx->continue_block;
   bi_block_add_successor(start_block, ctx->continue_block);
   bi_block_add_successor(ctx->current_block, ctx->continue_block);

   ctx->after_block = ctx->break_block;

   /* Pop off */
   ctx->break_block = saved_break;
   ctx->continue_block = saved_continue;
   ++ctx->loop_count;
}

static bi_block *
emit_cf_list(bi_context *ctx, struct exec_list *list)
{
   bi_block *start_block = NULL;

   foreach_list_typed(nir_cf_node, node, node, list) {
      switch (node->type) {
      case nir_cf_node_block: {
         bi_block *block = emit_block(ctx, nir_cf_node_as_block(node));

         if (!start_block)
            start_block = block;

         break;
      }

      case nir_cf_node_if:
         emit_if(ctx, nir_cf_node_as_if(node));
         break;

      case nir_cf_node_loop:
         emit_loop(ctx, nir_cf_node_as_loop(node));
         break;

      default:
         UNREACHABLE("Unknown control flow");
      }
   }

   return start_block;
}

/* shader-db stuff */

struct bi_stats {
   unsigned nr_clauses, nr_tuples, nr_ins;
   unsigned nr_arith, nr_texture, nr_varying, nr_ldst;
   unsigned nr_fau_uniforms;
   uint64_t reg_mask;
};

static uint64_t
bi_tuple_regs_used(const bi_registers *regs)
{
   uint64_t mask = 0;

   /* note: the stats gathering runs before final packing,
    * so no need to handle the 63-x trick and similar issues
    */
   if (regs->enabled[0]) {
      mask |= BITFIELD64_BIT(regs->slot[0]);
   }
   if (regs->enabled[1]) {
      mask |= BITFIELD64_BIT(regs->slot[1]);
   }
   if (regs->slot23.slot2) {
      mask |= BITFIELD64_BIT(regs->slot[2]);
   }
   if (regs->slot23.slot3) {
      mask |= BITFIELD64_BIT(regs->slot[3]);
   }
   return mask;
}

static void
bi_count_tuple_stats(bi_clause *clause, bi_tuple *tuple, struct bi_stats *stats)
{
   /* check for FAU access */
   if (tuple->fau_idx & 0x80) {
      unsigned ureg = 1 + (tuple->fau_idx & 0x7f);
      stats->nr_fau_uniforms = MAX2(stats->nr_fau_uniforms, 2*ureg);
   }
   stats->reg_mask |= bi_tuple_regs_used(&tuple->regs);

   /* Count instructions */
   stats->nr_ins += (tuple->fma ? 1 : 0) + (tuple->add ? 1 : 0);

   /* Non-message passing tuples are always arithmetic */
   if (tuple->add != clause->message) {
      stats->nr_arith++;
      return;
   }

   /* Message + FMA we'll count as arithmetic _and_ message */
   if (tuple->fma)
      stats->nr_arith++;

   switch (clause->message_type) {
   case BIFROST_MESSAGE_VARYING:
      /* Check components interpolated */
      stats->nr_varying +=
         (clause->message->vecsize + 1) *
         (bi_is_regfmt_16(clause->message->register_format) ? 1 : 2);
      break;

   case BIFROST_MESSAGE_VARTEX:
      /* 2 coordinates, fp32 each */
      stats->nr_varying += (2 * 2);
      FALLTHROUGH;
   case BIFROST_MESSAGE_TEX:
      stats->nr_texture++;
      break;

   case BIFROST_MESSAGE_ATTRIBUTE:
   case BIFROST_MESSAGE_LOAD:
   case BIFROST_MESSAGE_STORE:
   case BIFROST_MESSAGE_ATOMIC:
      stats->nr_ldst++;
      break;

   case BIFROST_MESSAGE_NONE:
   case BIFROST_MESSAGE_BARRIER:
   case BIFROST_MESSAGE_BLEND:
   case BIFROST_MESSAGE_TILE:
   case BIFROST_MESSAGE_Z_STENCIL:
   case BIFROST_MESSAGE_ATEST:
   case BIFROST_MESSAGE_JOB:
   case BIFROST_MESSAGE_64BIT:
      /* Nothing to do */
      break;
   };
}

/*
 * v7 allows preloading LD_VAR or VAR_TEX messages that must complete before the
 * shader completes. These costs are not accounted for in the general cycle
 * counts, so this function calculates the effective cost of these messages, as
 * if they were executed by shader code.
 */
static unsigned
bi_count_preload_cost(bi_context *ctx)
{
   /* Units: 1/16 of a normalized cycle, assuming that we may interpolate
    * 16 fp16 varying components per cycle or fetch two texels per cycle.
    */
   unsigned cost = 0;

   for (unsigned i = 0; i < ARRAY_SIZE(ctx->info.bifrost->messages); ++i) {
      struct bifrost_message_preload msg = ctx->info.bifrost->messages[i];

      if (msg.enabled && msg.texture) {
         /* 2 coordinate, 2 half-words each, plus texture */
         cost += 12;
      } else if (msg.enabled) {
         cost += (msg.num_components * (msg.fp16 ? 1 : 2));
      }
   }

   return cost;
}

static const char *
bi_shader_stage_name(bi_context *ctx)
{
   if (ctx->idvs == BI_IDVS_VARYING)
      return "MESA_SHADER_VARYING";
   else if (ctx->idvs == BI_IDVS_POSITION)
      return "MESA_SHADER_POSITION";
   else if (ctx->inputs->is_blend)
      return "MESA_SHADER_BLEND";
   else
      return mesa_shader_stage_name(ctx->stage);
}

static void
bi_normalize_stats(struct bifrost_stats *stats, const bi_context *ctx)
{
   const struct pan_model *model = ctx->inputs->model;
   if (model) {
      assert(model->rates.fma && model->rates.texel);
      stats->arith /= model->rates.fma;
      stats->t /= model->rates.texel;
   }
   stats->v /= 16.0;
   stats->ldst /= 1.0;
}

static void
bi_gather_stats(bi_context *ctx, unsigned size, struct bifrost_stats *out)
{
   struct bi_stats counts = {0};

   /* Count instructions, clauses, and tuples. Also attempt to construct
    * normalized execution engine cycle counts. The arith (FMA tuples/clock)
    * and texel (texels/clock) issue rates per core come from the model; the
    * varying (16 x 16-bit channels/clock) and load/store (1 message/clock)
    * rates are fixed. These seem to match Arm Mobile Studio's heuristic. The
    * real cycle counts are surely more complicated.
    */

   bi_foreach_block(ctx, block) {
      bi_foreach_clause_in_block(block, clause) {
         counts.nr_clauses++;
         counts.nr_tuples += clause->tuple_count;

         for (unsigned i = 0; i < clause->tuple_count; ++i)
            bi_count_tuple_stats(clause, &clause->tuples[i], &counts);
      }
   }

   /* Thread count and register pressure are traded off only on v7 */
   bool full_threads = (ctx->arch == 7 && ctx->info.work_reg_count <= 32);

   *out = (struct bifrost_stats){
      .instrs = counts.nr_ins,
      .tuples = counts.nr_tuples,
      .clauses = counts.nr_clauses,
      .arith = ((float)counts.nr_arith),
      .t = ((float)counts.nr_texture),
      .v = ((float)counts.nr_varying),
      .ldst = ((float)counts.nr_ldst),
      .code_size = size,
      .preloads = ctx->arch == 7 ? bi_count_preload_cost(ctx) : 0,
      .threads = full_threads ? 2 : 1,
      .loops = ctx->loop_count,
      .spills = ctx->spills,
      .fills = ctx->fills,
      .spill_cost = ctx->spill_cost,
      .registers_used = util_bitcount64(counts.reg_mask),
      .uniforms_used = counts.nr_fau_uniforms,
   };
   bi_normalize_stats(out, ctx);
   out->cycles = MAX2(out->arith, MAX3(out->t, out->v, out->ldst));
}

float
pan_va_compute_alu_bound(uint8_t arch, float fma, float cvt, float sfu)
{
   switch (arch) {
   case 9:
      return MAX3(fma, cvt, sfu);
   case 10:
      /* Each fetch unit has local arithmetic pipelines for FMA and CVT, and a
       * shared 1/4 width SFU.  It can only issue a single instruction at a time.
       */
      return MAX2(fma + cvt + (sfu / 4.0f), sfu);
   case 11:
   case 12: {
      /* Each fetch unit can issue two operations, one to each issue port, per
       * clock.
       * Port 0 can handle any instruction type.
       * Port 1 can handle only FMA instructions.
       */
      fma *= 2.0f;
      float port0_base = cvt + (sfu / 4.0f);
      float port0_fma = MAX2(0.0f, fma - port0_base);
      float port_cost = port0_base + port0_fma;
      return MAX2(port_cost, fma);
   }
   case 13: {
      /* Arithmetic units each fetch unit can issue two operations, one to each
       * issue port, per clock.
       * Port 0 can handle FMA+CVT+SFU instruction types.
       * Port 1 can handle FMA+CVT instruction types.
       */
      fma *= 2.0f;
      cvt *= 2.0f;
      float port0_base = sfu / 4.0f;
      float port0_other = MAX2(0.0f, fma + cvt - port0_base) / 2.0f;
      float port_cost = port0_base + port0_other;
      return MAX2(port_cost, sfu);
   }
   case 14:
   case 15:
      return fma + cvt + sfu;
   default:
      assert(!"Unsupported architecture");
      return fma + cvt + sfu;
   }
}

static void
va_normalize_stats(struct valhall_stats *stats, const bi_context *ctx)
{
   const struct pan_model *model = ctx->inputs->model;
   if (!model || !model->rates.fma || !model->rates.cvt || !model->rates.sfu ||
       !model->rates.varying || !model->rates.texel)
      return;

   assert(model->rates.fma != 0 && model->rates.cvt != 0 &&
          model->rates.sfu != 0 && model->rates.varying != 0 &&
          model->rates.texel != 0);
   stats->fma /= model->rates.fma;
   stats->cvt /= model->rates.cvt;
   stats->sfu /= model->rates.sfu;
   stats->v /= model->rates.varying;
   stats->t /= model->rates.texel;
   stats->ls /= 1.0;
}

static void
va_count_stats(bi_context *ctx, unsigned nr_ins, unsigned size,
               const struct va_stats *counts,
               struct valhall_stats *out)
{
   assert(ctx->arch == ctx->inputs->arch);

   struct valhall_stats stats = {
      .instrs = nr_ins,
      .code_size = size,
      .constant_data_size = ctx->constant_pool_size_B,
      .fma = ((float)counts->fma),
      .cvt = ((float)counts->cvt),
      .sfu = ((float)counts->sfu),
      .v = ((float)counts->v),
      .t = ((float)counts->t),
      .ls = ((float)counts->ls),
      .threads = (ctx->info.work_reg_count <= 32) ? 2 : 1,
      .loops = ctx->loop_count,
      .spills = ctx->spills - ctx->g2_saved_spills,
      .fills = ctx->fills - ctx->g2_saved_fills,
      .spill_cost = ctx->spill_cost - ctx->g2_saved_spill_cost,
      .registers_used = util_bitcount64((uint64_t)counts->reg_mask) +
                         util_bitcount64((uint64_t)(counts->reg_mask >> 64)),
      .uniforms_used = counts->nr_fau_uniforms,
   };

   /* v14 doesn't have rates anymore */
   const bool output_normalized =
      !(ctx->arch >= 14 || !!(bifrost_debug & BIFROST_DBG_STATSABS));

   if (output_normalized)
      va_normalize_stats(&stats, ctx);

   stats.alu = pan_va_compute_alu_bound(ctx->arch, stats.fma, stats.cvt, stats.sfu);
   stats.cycles = MAX4(stats.alu, stats.v, stats.t, stats.ls);

   *out = stats;
}

static unsigned
va_gather_stats_block(bi_block *block, struct va_stats *counts, unsigned arch)
{
   unsigned nr_ins = 0;

   bi_foreach_instr_in_block(block, I) {
      if (I->is_blend_prologue)
         continue;

      nr_ins++;
      va_count_instr_stats(I, counts, arch);
   }
   return nr_ins;
}

/*
 * Gather stats for a minimum length path through the shader.
 */
static unsigned
va_gather_min_path_stats(bi_block *block, struct va_stats *counts, unsigned arch)
{
   struct va_stats min_counts;
   struct va_stats save_counts = *counts;
   unsigned min_ins = 0;
   unsigned nr_ins;

   bi_foreach_successor(block, next) {
      // if following a path leads to a loop, do not do it
      if (bi_block_dominates(next, block)) {
         continue;
      }
      nr_ins = va_gather_min_path_stats(next, counts, arch);
      if (min_ins == 0 || nr_ins < min_ins) {
         min_ins = nr_ins;
         min_counts = *counts;
      }
      *counts = save_counts;
   }
   if (min_ins != 0) {
      *counts = min_counts;
   }
   nr_ins = min_ins + va_gather_stats_block(block, counts, arch);
   return nr_ins;
}

/*
 * Gather stats for a maximum length path through the shader.
 * This is slightly tricky because we do want to count loops,
 * but at most once. If we see we've visited a block already,
 * bail out.
 */
static unsigned
va_gather_max_path_stats(bi_block *block, struct va_stats *counts,
                         BITSET_WORD *visited, unsigned arch)
{
   struct va_stats max_counts;
   struct va_stats save_counts = *counts;
   unsigned max_ins = 0;
   unsigned nr_ins;

   BITSET_SET(visited, block->index);
   bi_foreach_successor(block, next) {
      // if we've already visited this block, skip it
      if (BITSET_TEST(visited, next->index)) {
         continue;
      }
      nr_ins = va_gather_max_path_stats(next, counts, visited, arch);
      if (nr_ins > max_ins) {
         max_ins = nr_ins;
         max_counts = *counts;
      }
      *counts = save_counts;
   }
   if (max_ins != 0) {
      *counts = max_counts;
   }
   nr_ins = max_ins + va_gather_stats_block(block, counts, arch);
   return nr_ins;
}

enum gather_stats_mode {
   GATHER_STATS_FULL = 0,
   GATHER_STATS_MIN,
   GATHER_STATS_MAX
};

static void
va_gather_stats(bi_context *ctx, unsigned size, struct valhall_stats *out,
                enum gather_stats_mode mode)
{
   unsigned nr_ins = 0;
   struct va_stats counts = {0};
   bi_block *first_block = bi_start_block(&ctx->blocks);
   BITSET_WORD *visited;

   /* Count instructions */
   switch (mode) {
   case GATHER_STATS_FULL:
      bi_foreach_instr_global(ctx, I) {
         if (I->is_blend_prologue)
            continue;

         nr_ins++;
         va_count_instr_stats(I, &counts, ctx->arch);
      }
      break;
   case GATHER_STATS_MIN:
      nr_ins = va_gather_min_path_stats(first_block, &counts, ctx->arch);
      break;
   case GATHER_STATS_MAX:
      visited = BITSET_RZALLOC(NULL, ctx->num_blocks);
      nr_ins = va_gather_max_path_stats(first_block, &counts, visited, ctx->arch);
      ralloc_free(visited);
      break;
   }
   /* convert to stats */
   va_count_stats(ctx, nr_ins, size, &counts, out);
}

struct g2_wls_base {
   bi_block *block;
   bi_index addr, x, y;
   uint32_t imm;
   unsigned hits;
};

struct g2_wls_use {
   bi_instr *instr;
   struct g2_wls_base *base;
   bi_index extra;
   uint32_t delta;
};

struct g2_wls_def {
   bi_instr *instr;
   bi_block *block;
};

static bool
g2_wls_scalar(bi_index x)
{
   return bi_is_value_equiv(x, bi_get_index(x.value));
}

static bi_index
g2_wls_strip_imm(struct g2_wls_def *defs, bi_index x, uint32_t *imm)
{
   bi_instr *I = defs[x.value].instr;
   if (I && I->op == BI_OPCODE_IADD_IMM_I32 && !I->saturate &&
       !I->patch_imm_const_offset && g2_wls_scalar(I->src[0])) {
      *imm += I->index;
      return I->src[0];
   }
   return x;
}

static void
g2_reuse_wls_base(bi_context *ctx)
{
   const bi_index wls = bi_fau(BIR_FAU_WLS_PTR, false);
   unsigned count = 0;
   bi_foreach_instr_global(ctx, I) {
      if (I->op == BI_OPCODE_IADD_U32 && bi_is_value_equiv(I->src[0], wls))
         count++;
   }
   const unsigned min_hits = 3;
   if (count <= min_hits)
      return;

   struct g2_wls_def *defs = calloc(ctx->ssa_alloc, sizeof(*defs));
   struct g2_wls_use *uses = calloc(count, sizeof(*uses));
   if (!defs || !uses) {
      free(defs);
      free(uses);
      return;
   }

   bi_calc_dominance(ctx);
   struct g2_wls_base bases[16];
   unsigned nr = 0, num_uses = 0;
   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block(block, I) {
         if (I->nr_dests != 1 || !g2_wls_scalar(I->dest[0]))
            continue;
         if (I->op != BI_OPCODE_IADD_U32 || I->saturate ||
             !bi_is_value_equiv(I->src[0], wls) || !g2_wls_scalar(I->src[1])) {
            defs[I->dest[0].value].instr = I;
            defs[I->dest[0].value].block = block;
            continue;
         }

         struct g2_wls_base cur = {
            .block = block, .addr = I->dest[0], .y = bi_null(),
         };
         cur.x = g2_wls_strip_imm(defs, I->src[1], &cur.imm);
         bi_instr *sum = defs[cur.x.value].instr;
         if (sum && (sum->op == BI_OPCODE_IADD_S32 || sum->op == BI_OPCODE_IADD_U32) &&
             !sum->saturate && g2_wls_scalar(sum->src[0]) && g2_wls_scalar(sum->src[1])) {
            cur.x = g2_wls_strip_imm(defs, sum->src[0], &cur.imm);
            cur.y = g2_wls_strip_imm(defs, sum->src[1], &cur.imm);
         }

         bool reused = false;
         for (unsigned i = 0; i < nr; ++i) {
            struct g2_wls_base *prev = &bases[i];
            if (!bi_block_dominates(prev->block, block))
               continue;

            bi_index other;
            if (bi_is_equiv(prev->x, cur.x))
               other = cur.y;
            else if (bi_is_equiv(prev->x, cur.y))
               other = cur.x;
            else
               continue;

            const uint32_t delta = cur.imm - prev->imm;
            if (bi_is_equiv(prev->y, other) && delta)
               other = bi_null();
            else if (!bi_is_null(prev->y) || bi_is_null(other) || delta)
               continue;

            uses[num_uses++] = (struct g2_wls_use){I, prev, other, delta};
            prev->hits++;
            reused = true;
            break;
         }
         if (!reused && nr < ARRAY_SIZE(bases) &&
             defs[I->src[1].value].block == block &&
             (!bi_is_null(cur.y) || defs[cur.x.value].block == block))
            bases[nr++] = cur;
      }
   }
   free(defs);
   for (unsigned i = 0; i < num_uses; ++i) {
      const struct g2_wls_use *use = &uses[i];
      if (use->base->hits < min_hits)
         continue;
      bi_instr *I = use->instr;
      bi_builder b = bi_init_builder(ctx, bi_before_instr(I));
      if (bi_is_null(use->extra))
         bi_iadd_imm_i32_to(&b, I->dest[0], use->base->addr, use->delta);
      else
         bi_iadd_u32_to(&b, I->dest[0], use->base->addr, use->extra, false);
      bi_remove_instruction(I);
   }
   free(uses);
}

static void
g2_shaddx_uniform_base(bi_context *ctx)
{
   bi_index *bases = calloc(ctx->ssa_alloc, sizeof(*bases));
   if (!bases)
      return;

   bi_foreach_instr_global(ctx, I) {
      if (I->op == BI_OPCODE_COLLECT_I32 && I->nr_srcs == 2 &&
          bi_is_ssa(I->dest[0]) && !I->dest[0].offset) {
         bi_index lo = I->src[0];
         if (lo.type == BI_INDEX_FAU && (lo.value & BIR_FAU_UNIFORM) &&
             !(lo.value & BIR_FAU_IMMEDIATE) &&
             bi_is_value_equiv(lo, bi_fau(lo.value, false)) &&
             bi_is_value_equiv(I->src[1], bi_fau(lo.value, true)))
            bases[I->dest[0].value] = lo;
      } else if ((I->op == BI_OPCODE_SHADDX_S64 || I->op == BI_OPCODE_SHADDX_U64) &&
                 bi_is_ssa(I->src[0]) && bi_is_ssa(I->src[1])) {
         bi_index base = I->src[0];
         if (base.offset || base.abs || base.neg || base.swizzle != BI_SWIZZLE_H01 ||
             bi_is_null(bases[base.value]))
            continue;

         I->src[0] = bases[base.value];
         if (!va_validate_fau(I))
            I->src[0] = base;
      }
   }

   free(bases);
}

/* PAN_G2_ISEL bit 16: ushr and iand are selected one by one (RSHIFT_OR with zero, then
 * LSHIFT_AND by zero), so a bit field extract (x >> n) & m costs two instructions. When the
 * shift has no other use, both become one RSHIFT_AND.i32 (x, m, n) = (x >> n) & m; the mask may
 * be either source of the AND. Logical shifts of 32-bit words only.
 *
 * PAN_G2_ISEL2 bit 5: the second source of AND, OR and XOR can be inverted, so an inot of its own
 * is not needed for x & ~y. */
static void
g2_fuse_rshift_and(bi_context *ctx)
{
   const bool fuse_not = ctx->arch == 15 && (pan_g2_isel2() & 32);
   unsigned *uses = calloc(ctx->ssa_alloc, sizeof(unsigned));
   bi_instr **defs = calloc(ctx->ssa_alloc, sizeof(bi_instr *));

   if (!uses || !defs) {
      free(uses);
      free(defs);
      return;
   }

   bi_foreach_instr_global(ctx, I) {
      bi_foreach_ssa_src(I, s)
         uses[I->src[s].value]++;
      bi_foreach_ssa_dest(I, d)
         defs[I->dest[d].value] = I;
   }

   bi_foreach_instr_global_safe(ctx, I) {
      if (I->op != BI_OPCODE_LSHIFT_AND_I32 &&
          (ctx->arch != 15 || (I->op != BI_OPCODE_LSHIFT_XOR_I32 &&
                              I->op != BI_OPCODE_LSHIFT_OR_I32)))
         continue;
      if (I->not_result || !bi_is_zero(I->src[2]) || I->src[2].neg ||
          I->src[2].abs)
         continue;

      for (unsigned k = 0; fuse_not && k < 2; ++k) {
         bi_index r = I->src[k], other = I->src[1 - k];

         if (!bi_is_ssa(r) || r.offset || r.neg || r.abs || r.swizzle != BI_SWIZZLE_H01 ||
             uses[r.value] != 1 || other.neg || other.abs || other.swizzle != BI_SWIZZLE_H01 ||
             bi_is_zero(other))
            continue;

         bi_instr *N = defs[r.value];
         if (!N || N->op != BI_OPCODE_LSHIFT_OR_I32 || N->not_result || N->nr_dests != 1 ||
             !bi_is_value_equiv(N->dest[0], r) || !bi_is_zero(N->src[0]) || N->src[0].neg ||
             !bi_is_zero(N->src[2]) || !N->src[1].neg || N->src[1].abs ||
             N->src[1].swizzle != BI_SWIZZLE_H01)
            continue;

         I->src[0] = other;
         I->src[1] = N->src[1];
         defs[r.value] = NULL;
         bi_remove_instruction(N);
         break;
      }

      for (unsigned k = 0; k < 2; ++k) {
         bi_index r = I->src[k], m = I->src[1 - k];

         if (!bi_is_ssa(r) || r.offset || r.neg || r.abs || r.swizzle != BI_SWIZZLE_H01 ||
             uses[r.value] != 1 || (m.neg && (k || !fuse_not)) || m.abs ||
             m.swizzle != BI_SWIZZLE_H01)
            continue;

         bi_instr *S = defs[r.value];
         if (!S || (S->op != BI_OPCODE_RSHIFT_OR_I32 &&
                    (ctx->arch != 15 || S->op != BI_OPCODE_LSHIFT_OR_I32)) ||
             S->arithmetic || S->not_result || S->nr_dests != 1 ||
             !bi_is_value_equiv(S->dest[0], r) ||
             !bi_is_zero(S->src[1]) || S->src[1].neg || S->src[1].abs ||
             S->src[0].neg || S->src[0].abs || S->src[0].swizzle != BI_SWIZZLE_H01)
            continue;

         if (S->op == BI_OPCODE_RSHIFT_OR_I32) {
            I->op = I->op == BI_OPCODE_LSHIFT_AND_I32 ? BI_OPCODE_RSHIFT_AND_I32 :
                    I->op == BI_OPCODE_LSHIFT_XOR_I32 ? BI_OPCODE_RSHIFT_XOR_I32 :
                                                       BI_OPCODE_RSHIFT_OR_I32;
            I->arithmetic = false;
         }
         I->src[0] = S->src[0];
         I->src[1] = m;
         I->src[2] = S->src[2];
         defs[r.value] = NULL;
         bi_remove_instruction(S);
         break;
      }
   }

   free(uses);
   free(defs);
}

/* PAN_G2_ISEL bit 15: a copy of one register word to another, or of a constant / uniform word
 * into a register. */
static bool
g2_is_word_copy(const bi_instr *I)
{
   if (I->nr_dests != 1 || I->dest[0].type != BI_INDEX_REGISTER || I->dest[0].offset)
      return false;

   bi_index s = I->src[0];
   if (s.abs || s.neg || s.swizzle != BI_SWIZZLE_H01)
      return false;

   if (I->op == BI_OPCODE_MOV_I32)
      return s.type == BI_INDEX_REGISTER ? !s.offset : s.type == BI_INDEX_FAU;

   return I->op == BI_OPCODE_IADD_IMM_I32 && !I->saturate &&
          (bi_is_equiv(s, bi_zero()) ||
           bi_is_equiv(s, bi_fau(BIR_FAU_IMMEDIATE | 0, false)));
}

/* Value of a register at the end of a run of copies: still the register r (copy == NULL,
 * reg == r), another register's value at the start of the run, or what copy (a constant or
 * uniform copy) writes. */
struct g2_copy_val {
   const bi_instr *copy;
   unsigned reg;
};

static void
g2_apply_copy(struct g2_copy_val *val, const bi_instr *I)
{
   if (I->src[0].type == BI_INDEX_REGISTER)
      val[I->dest[0].value] = val[I->src[0].value];
   else
      val[I->dest[0].value] = (struct g2_copy_val){.copy = I};
}

/* Emit the parallel copy "r = val[r] for every r in need" with single-word moves; a cycle goes
 * through tmp. Returns the number of moves, or ~0 when a cycle needs tmp and there is none.
 * With emit false it only counts. */
static unsigned
g2_emit_parallel_copy(bi_builder *b, const struct g2_copy_val *val, bi_regmask need,
                      int tmp, bool emit)
{
   struct g2_copy_val cur[BI_NUM_REGS];
   memcpy(cur, val, sizeof(cur));
   unsigned moves = 0;

   while (need) {
      /* Registers some pending copy still reads */
      bi_regmask read = 0;
      bi_foreach_reg(r, need) {
         if (!cur[r].copy)
            read |= BI_REG_BIT(cur[r].reg);
      }

      bool progress = false;
      bi_foreach_reg(r, need) {
         if (read & BI_REG_BIT(r))
            continue;

         if (emit) {
            if (cur[r].copy && cur[r].copy->op == BI_OPCODE_IADD_IMM_I32)
               bi_iadd_imm_i32_to(b, bi_register(r), cur[r].copy->src[0],
                                  cur[r].copy->index);
            else if (cur[r].copy)
               bi_mov_i32_to(b, bi_register(r), cur[r].copy->src[0]);
            else
               bi_mov_i32_to(b, bi_register(r), bi_register(cur[r].reg));
         }
         moves++;
         need &= ~BI_REG_BIT(r);
         progress = true;
      }

      if (progress)
         continue;

      /* Only cycles are left: park one register of a cycle in tmp */
      if (tmp < 0)
         return ~0;

      unsigned r = bi_regs_ffs(need) - 1;
      if (emit)
         bi_mov_i32_to(b, bi_register(tmp), bi_register(r));
      moves++;

      bi_foreach_reg(q, need) {
         if (!cur[q].copy && cur[q].reg == r)
            cur[q].reg = tmp;
      }
   }

   return moves;
}

/* PAN_G2_ISEL bit 15. Out of SSA, each phi gets a temporary that every predecessor writes and
 * the joining block copies again into the phi's register; when the temporaries do not land on
 * the final registers both copies stay. The colour of a fragment shader with an if near its end goes
 * through two such joins and the copies into the BLEND registers (another run after ATEST).
 *
 * For a block whose predecessors all come before it and lead only to it: take the copies at
 * its start, together with the later ones that can move up to the start (nothing between
 * reads or writes their destination or writes their source), and the run of copies each
 * predecessor ends with. Replay both runs on the register values; every register still live
 * at the start of the block, without those copies, gets its replayed value with one parallel
 * copy at the end of the predecessor. Done only when no predecessor ends up with more copies
 * than its run plus the block's, one ends up with fewer, and the shader does not end up with
 * more copies in all. Every register the result writes
 * was written by the copies it replaces, including the one a cycle is parked in. */
static void
g2_merge_join_copies(bi_context *ctx)
{
   bi_postra_liveness(ctx);

   bi_foreach_block(ctx, join) {
      if (!bi_num_predecessors(join))
         continue;

      bool ok = true;
      bi_foreach_predecessor(join, pred) {
         if ((*pred)->index >= join->index || (*pred)->successors[1] ||
             (*pred)->successors[0] != join)
            ok = false;

         /* The parallel copy goes in front of the branch, which must not read a register */
         bi_instr *last = list_is_empty(&(*pred)->instructions)
                             ? NULL
                             : list_last_entry(&(*pred)->instructions, bi_instr, link);
         if (last && last->branch_target) {
            bi_foreach_src(last, s) {
               if (last->src[s].type == BI_INDEX_REGISTER)
                  ok = false;
            }
         }
      }
      if (!ok)
         continue;

      /* The block's copies that can move to its start */
      bi_instr *jc[16];
      unsigned njc = 0, scanned = 0;
      bi_regmask skip_read = 0, skip_write = 0;
      bi_regmask written = 0;

      bi_foreach_instr_in_block(join, I) {
         if (I->branch_target || ++scanned > 24 || njc == ARRAY_SIZE(jc))
            break;

         if (g2_is_word_copy(I)) {
            unsigned d = I->dest[0].value;
            bool src_ok = I->src[0].type != BI_INDEX_REGISTER ||
                          !(skip_write & BI_REG_BIT(I->src[0].value));

            if (src_ok && !((skip_read | skip_write) & BI_REG_BIT(d))) {
               jc[njc++] = I;
               written |= BI_REG_BIT(d);
               continue;
            }
         }

         bi_foreach_src(I, s) {
            if (I->src[s].type == BI_INDEX_REGISTER)
               skip_read |= bi_reg_mask(bi_count_read_registers(I, s))
                            << I->src[s].value;
         }
         bi_foreach_dest(I, d) {
            if (I->dest[d].type == BI_INDEX_REGISTER)
               skip_write |= bi_reg_mask(bi_count_write_registers(I, d))
                             << I->dest[d].value;
         }
      }

      if (!njc)
         continue;

      /* Live at the start of the block once its copies are gone */
      bi_regmask live = join->reg_live_out;
      bi_foreach_instr_in_block_rev(join, I) {
         bool moved = false;
         for (unsigned i = 0; i < njc; ++i)
            moved |= (jc[i] == I);
         if (!moved)
            live = bi_postra_liveness_ins(live, I);
      }

      /* Plan every predecessor first; change nothing unless all of them can be done */
      struct {
         struct g2_copy_val val[BI_NUM_REGS];
         bi_regmask need;
         int tmp;
         unsigned run;
      } *plan = calloc(bi_num_predecessors(join), sizeof(*plan));
      unsigned p = 0, old_total = njc, new_total = 0;
      bool better = false;

      bi_foreach_predecessor(join, pred) {
         struct g2_copy_val *val = plan[p].val;
         for (unsigned r = 0; r < BI_NUM_REGS; ++r)
            val[r] = (struct g2_copy_val){.reg = r};

         /* The run of copies the predecessor ends with */
         bi_instr *first = NULL;
         unsigned run = 0;
         bi_foreach_instr_in_block_rev(*pred, I) {
            if (I->branch_target && !first && !run)
               continue;
            if (!g2_is_word_copy(I))
               break;
            first = I;
            run++;
         }

         bi_regmask wr = written;
         if (first) {
            for (bi_instr *I = first; &I->link != &(*pred)->instructions;
                 I = list_entry(I->link.next, bi_instr, link)) {
               if (I->branch_target)
                  break;
               g2_apply_copy(val, I);
               wr |= BI_REG_BIT(I->dest[0].value);
            }
         }
         for (unsigned i = 0; i < njc; ++i)
            g2_apply_copy(val, jc[i]);

         bi_regmask need = 0;
         bi_foreach_reg(r, live) {
            if (val[r].copy || val[r].reg != r)
               need |= BI_REG_BIT(r);
         }

         /* A register to park a cycle in: one the copies already clobber, dead after them
          * and not read by the parallel copy. */
         bi_regmask srcs = 0;
         bi_foreach_reg(r, need) {
            if (!val[r].copy)
               srcs |= BI_REG_BIT(val[r].reg);
         }
         bi_regmask spare = wr & ~live & ~srcs;
         plan[p].tmp = spare ? (int)bi_regs_ffs(spare) - 1 : -1;
         plan[p].need = need;
         plan[p].run = run;

         unsigned moves = g2_emit_parallel_copy(NULL, val, need, plan[p].tmp, false);
         if (moves == ~0u || moves > run + njc)
            ok = false;
         else if (moves < run + njc)
            better = true;
         old_total += run;
         new_total += moves;
         p++;
      }

      /* Nor more copies in all: each predecessor gets its own copy of the block's */
      if (new_total > old_total)
         ok = false;

      if (ok && better) {
         p = 0;
         bi_foreach_predecessor(join, pred) {
            /* Drop the run, then emit the parallel copy in its place */
            unsigned run = plan[p].run;
            bi_foreach_instr_in_block_safe_rev(*pred, I) {
               if (!run)
                  break;
               if (I->branch_target)
                  continue;
               bi_remove_instruction(I);
               run--;
            }

            bi_builder b = bi_init_builder(ctx, bi_after_block_logical(*pred));
            g2_emit_parallel_copy(&b, plan[p].val, plan[p].need, plan[p].tmp, true);
            p++;
         }

         for (unsigned i = 0; i < njc; ++i)
            bi_remove_instruction(jc[i]);

         /* Liveness of the predecessors changed */
         bi_postra_liveness(ctx);
      }

      free(plan);
   }
}

static bool
g2_immutable_move(const bi_instr *I)
{
   if ((I->op != BI_OPCODE_MOV_I32 && I->op != BI_OPCODE_IADD_IMM_I32) ||
       I->dest[0].type != BI_INDEX_REGISTER || I->dest[0].value >= BI_NUM_REGS ||
       I->dest[0].offset || I->dest[0].swizzle != BI_SWIZZLE_H01 ||
       I->src[0].type != BI_INDEX_FAU)
      return false;

   if (I->op == BI_OPCODE_IADD_IMM_I32)
      return !I->patch_imm_const_offset && bi_is_value_equiv(I->src[0], va_zero_lut());

   return (I->src[0].value & (BIR_FAU_UNIFORM | BIR_FAU_IMMEDIATE)) != 0;
}

static bool
g2_same_immutable(const bi_instr *a, const bi_instr *b)
{
   return a && b && a->op == b->op && bi_is_value_equiv(a->src[0], b->src[0]) &&
          (a->op == BI_OPCODE_MOV_I32 || a->index == b->index);
}

static void
g2_reuse_incoming_constants(bi_context *ctx)
{
   const bi_instr *(*out)[BI_NUM_REGS] = calloc(ctx->num_blocks, sizeof(*out));
   if (!out)
      return;

   bi_foreach_block(ctx, block) {
      const bi_instr **known = out[block->index];
      bool first = true;
      bi_foreach_predecessor(block, pred) {
         if ((*pred)->index >= block->index) {
            memset(known, 0, sizeof(*out));
            break;
         }

         const bi_instr **incoming = out[(*pred)->index];
         if (first) {
            memcpy(known, incoming, sizeof(*out));
            first = false;
         } else {
            for (unsigned r = 0; r < BI_NUM_REGS; ++r) {
               if (!g2_same_immutable(known[r], incoming[r]))
                  known[r] = NULL;
            }
         }
      }

      bi_foreach_instr_in_block_safe(block, I) {
         if (g2_immutable_move(I)) {
            unsigned r = I->dest[0].value;
            if (g2_same_immutable(known[r], I))
               bi_remove_instruction(I);
            else
               known[r] = I;
         } else {
            bi_foreach_reg(r, bi_instr_write_mask(I))
               known[r] = NULL;
         }
      }
   }
   free(out);
}

/* PAN_G2_ISEL bit 21: inside a block, a register copy whose destination already holds the
 * source's value is dropped. Texture coordinate vectors that share components (the same z
 * and LOD for several taps) are rebuilt into the same staging registers by RA, and the
 * previous TEX left those components where they are. Equal values are tracked as classes:
 * leader[r] is the register r was copied from (directly or through other copies), reset when
 * either side is written. */
static void
g2_drop_redundant_copies(bi_context *ctx)
{
   uint8_t leader[BI_NUM_REGS];
   const bool constants = pan_g2_isel() & BITFIELD_BIT(23);

   bi_foreach_block(ctx, block) {
      const bi_instr *known[BI_NUM_REGS] = {0};
      for (unsigned r = 0; r < BI_NUM_REGS; ++r)
         leader[r] = r;

      bi_foreach_instr_in_block_safe(block, I) {
         /* A blend shader runs in this register file and clobbers what it likes. */
         if (I->op == BI_OPCODE_BLEND) {
            memset(known, 0, sizeof(known));
            for (unsigned r = 0; r < BI_NUM_REGS; ++r)
               leader[r] = r;
            continue;
         }
         const bool immutable = constants && g2_immutable_move(I);
         if (immutable) {
            const bi_instr *prev = known[I->dest[0].value];
            if (g2_same_immutable(prev, I)) {
               bi_remove_instruction(I);
               continue;
            }
         }
         if (I->op == BI_OPCODE_MOV_I32 && I->nr_dests == 1 &&
             I->dest[0].type == BI_INDEX_REGISTER && I->src[0].type == BI_INDEX_REGISTER &&
             I->dest[0].value < BI_NUM_REGS && I->src[0].value < BI_NUM_REGS &&
             I->src[0].swizzle == BI_SWIZZLE_H01 && !I->src[0].abs && !I->src[0].neg &&
             I->dest[0].swizzle == BI_SWIZZLE_H01 && !I->src[0].offset && !I->dest[0].offset) {
            const unsigned d = I->dest[0].value, sl = leader[I->src[0].value];
            if (leader[d] == sl) {
               bi_remove_instruction(I);
               continue;
            }
            for (unsigned r = 0; r < BI_NUM_REGS; ++r) {
               if (leader[r] == d && r != d)
                  leader[r] = r;
            }
            /* d now holds the source's value; if d was its own leader, sl != d here. */
            leader[d] = sl == d ? d : sl;
            known[d] = known[I->src[0].value];
            continue;
         }

         bi_foreach_dest(I, di) {
            if (I->dest[di].type != BI_INDEX_REGISTER)
               continue;
            const unsigned n = bi_count_write_registers(I, di);
            for (unsigned w = I->dest[di].value; w < MIN2(I->dest[di].value + n, BI_NUM_REGS); ++w) {
               for (unsigned r = 0; r < BI_NUM_REGS; ++r) {
                  if (leader[r] == w && r != w)
                     leader[r] = r;
               }
               leader[w] = w;
               known[w] = immutable ? I : NULL;
            }
         }
      }
   }
}

static const enum bi_opcode g2_tls_loads[] = {
   BI_OPCODE_LOAD_I32, BI_OPCODE_LOAD_I64, BI_OPCODE_LOAD_I96, BI_OPCODE_LOAD_I128,
};

static void
g2_merge_tls(bi_context *ctx)
{
   static const enum bi_opcode stores[] = {
      BI_OPCODE_STORE_I32, BI_OPCODE_STORE_I64, BI_OPCODE_STORE_I96, BI_OPCODE_STORE_I128,
   };

   bi_foreach_block(ctx, block) {
      bi_instr *prev = NULL;
      unsigned count = 0;
      bi_foreach_instr_in_block_safe(block, I) {
         unsigned words = va_direct_tls_words(I);
         if (!words) {
            prev = NULL;
            continue;
         }

         bool load = I->nr_dests != 0;
         bi_index reg = load ? I->dest[0] : I->src[0];
         if (reg.type != BI_INDEX_REGISTER || reg.offset || reg.abs || reg.neg ||
             reg.swizzle != BI_SWIZZLE_H01 || reg.value + words > BI_NUM_REGS) {
            prev = NULL;
            continue;
         }

         if (prev && I->nr_dests == prev->nr_dests &&
             !((load ? prev->dest[0] : prev->src[0]).value & 1) &&
             (I->byte_offset >> 4) == (prev->byte_offset >> 4) &&
             I->byte_offset == prev->byte_offset + (int)count * 4 &&
             reg.value == (load ? prev->dest[0] : prev->src[0]).value + count) {
            count += words;
            assert(count <= 4);
            prev->op = (load ? g2_tls_loads : stores)[count - 1];
            bi_remove_instruction(I);
         } else {
            prev = I;
            count = words;
         }
      }
   }
}

static void
g2_merge_fill_run(bi_block *block, bi_instr *tail, bi_regmask busy, unsigned limit)
{
   bi_instr *fill[4], *use[4];
   unsigned count = 0, reg = 0, base = 0;
   bi_instr *alu = tail;
   while (count < ARRAY_SIZE(fill) && alu->link.prev != &block->instructions) {
      bi_instr *load = bi_prev_op(alu);
      if (load->op != BI_OPCODE_LOAD_I32 || va_direct_tls_words(load) != 1 ||
          load->dest[0].type != BI_INDEX_REGISTER ||
          !bi_is_value_equiv(load->dest[0], bi_register(load->dest[0].value)))
         break;

      if (!count)
         reg = load->dest[0].value;
      if (load->dest[0].value != reg || reg >= limit ||
          (count && load->byte_offset + 4 != fill[count - 1]->byte_offset) ||
          (load->byte_offset & 15) + (count + 1) * 4 > 16)
         break;

      const struct va_opcode_info *op = &valhall_opcodes[alu->op];
      if (op->unit > VA_UNIT_SFU || !op->has_dest || op->nr_staging_dests ||
          op->nr_staging_srcs || op->nr_srcs != alu->nr_srcs ||
          bi_get_opcode_props(alu)->message || bi_side_effects(alu) || bi_is_branch(alu) ||
          alu->nr_dests != 1 || alu->dest[0].type != BI_INDEX_REGISTER ||
          bi_count_write_registers(alu, 0) != 1 || alu->op == BI_OPCODE_MMUL_F32 ||
          alu->op == BI_OPCODE_MMUL_V2F16 || alu->op == BI_OPCODE_MMUL_V4S8 ||
          alu->op == BI_OPCODE_MMUL_V4U8)
         break;

      bi_regmask read = bi_instr_read_mask(alu, false);
      if (!(read & BI_REG_BIT(reg)))
         break;
      bi_foreach_src(alu, s) {
         if (alu->src[s].type == BI_INDEX_REGISTER &&
             (alu->src[s].offset || bi_count_read_registers(alu, s) != 1 ||
              va_src_info(alu->op, s).size == VA_SIZE_64))
            return;
      }
      busy |= bi_instr_write_mask(alu) | (read & ~BI_REG_BIT(reg));
      if (busy & BI_REG_BIT(reg))
         break;

      if (count) {
         bi_regmask available = bi_reg_mask(limit) & ~busy;
         bi_regmask starts = available & BI_REGS_EVEN;
         for (unsigned i = 1; i <= count; i++)
            starts &= available >> i;
         if (!starts)
            break;
         base = (starts & BI_REG_BIT(reg)) ? reg : bi_regs_ffs(starts) - 1;
      }

      fill[count] = load;
      use[count++] = alu;
      if (load->link.prev == &block->instructions)
         break;
      alu = bi_prev_op(load);
   }

   if (count < 2)
      return;
   fill[count - 1]->op = g2_tls_loads[count - 1];
   fill[count - 1]->dest[0].value = base;
   for (unsigned i = 0; i < count; i++) {
      bi_foreach_src(use[i], s) {
         bi_index *src = &use[i]->src[s];
         if (src->type == BI_INDEX_REGISTER && src->value == reg)
            src->value = base + count - 1 - i;
      }
      if (i != count - 1)
         bi_remove_instruction(fill[i]);
   }
}

static void
g2_merge_interleaved_fills(bi_context *ctx)
{
   bi_regmask partial = 0;
   bi_foreach_instr_global(ctx, I) {
      bi_foreach_dest(I, d) {
         if (I->dest[d].type == BI_INDEX_REGISTER && I->dest[d].swizzle != BI_SWIZZLE_H01)
            partial |= bi_instr_write_mask(I);
      }
   }

   bi_postra_liveness(ctx);
   bi_foreach_block(ctx, block) {
      bi_regmask live = block->reg_live_out;
      bi_foreach_instr_in_block_rev(block, I) {
         if (I->link.prev != &block->instructions && bi_prev_op(I)->op == BI_OPCODE_LOAD_I32)
            g2_merge_fill_run(block, I, live | partial, ctx->info.work_reg_count);
         live = bi_postra_liveness_ins(live, I);
      }
   }
}

static void
g2_compact_spill_slots(bi_context *ctx)
{
   uint64_t used = 0, fixed = 0;
   uint8_t remap[64];

   bi_foreach_instr_global(ctx, I) {
      unsigned words = va_direct_tls_words(I);
      if (!words)
         continue;
      unsigned slot = I->byte_offset / 4;
      if (slot + words > ARRAY_SIZE(remap))
         return;
      uint64_t mask = BITFIELD64_MASK(words) << slot;
      used |= mask;
      if (words > 1)
         fixed |= mask;
   }

   uint64_t packed = fixed;
   u_foreach_bit64(slot, used & ~fixed) {
      unsigned dst = ffsll(~packed) - 1;
      remap[slot] = dst;
      packed |= BITFIELD64_BIT(dst);
   }

   unsigned size = ALIGN_POT(util_last_bit64(packed) * 4, 16);
   if (size >= ctx->info.tls_size)
      return;

   bi_foreach_instr_global(ctx, I) {
      if (va_direct_tls_words(I) != 1)
         continue;
      unsigned slot = I->byte_offset / 4;
      if (!(fixed & BITFIELD64_BIT(slot)))
         I->byte_offset = remap[slot] * 4;
   }
   ctx->info.tls_size = size;
}

static void
g2_coalesce_word_copies(bi_context *ctx)
{
   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block_safe(block, mov) {
         if (mov->op != BI_OPCODE_MOV_I32 || !g2_is_word_copy(mov) ||
             mov->src[0].type != BI_INDEX_REGISTER ||
             mov->dest[0].swizzle != BI_SWIZZLE_H01)
            continue;

         const bi_regmask src = BI_REG_BIT(mov->src[0].value);
         const bi_regmask dst = BI_REG_BIT(mov->dest[0].value);
         unsigned distance = 0;
         bool killed = false;
         bi_foreach_instr_in_block_from(block, I, bi_next_op(mov)) {
            if (++distance > 32 || bi_is_branch(I) || (bi_instr_read_mask(I, false) & src))
               break;
            if (!(bi_instr_write_mask(I) & src))
               continue;
            killed = I->nr_dests == 1 && I->dest[0].type == BI_INDEX_REGISTER &&
                     I->dest[0].swizzle == BI_SWIZZLE_H01 && !I->dest[0].offset &&
                     bi_count_write_registers(I, 0) == 1;
            break;
         }
         if (!killed)
            continue;

         distance = 0;
         bi_foreach_instr_in_block_from_rev(block, I, bi_prev_op(mov)) {
            if (++distance > 32 || bi_is_branch(I))
               break;

            bi_regmask read = bi_instr_read_mask(I, false);
            bi_regmask write = bi_instr_write_mask(I);
            if ((read | write) & dst)
               break;
            if (!(write & src)) {
               if (read & src)
                  break;
               continue;
            }

            const struct va_opcode_info *op = &valhall_opcodes[I->op];
            if (op->unit > VA_UNIT_SFU || !op->has_dest || op->nr_staging_dests ||
                op->nr_staging_srcs || bi_get_opcode_props(I)->message || bi_side_effects(I) ||
                I->nr_dests != 1 || I->dest[0].type != BI_INDEX_REGISTER ||
                I->dest[0].swizzle != BI_SWIZZLE_H01 || I->dest[0].offset ||
                bi_count_write_registers(I, 0) != 1 || I->op == BI_OPCODE_MMUL_F32 ||
                I->op == BI_OPCODE_MMUL_V2F16 || I->op == BI_OPCODE_MMUL_V4S8 ||
                I->op == BI_OPCODE_MMUL_V4U8)
               break;

            I->dest[0].value = mov->dest[0].value;
            bi_remove_instruction(mov);
            break;
         }
      }
   }
}

static bool
g2_fold_immediate(struct pan_fau_layout *fau, const bi_instr *mov, bi_instr *use)
{
   const struct va_opcode_info *op = &valhall_opcodes[use->op];
   if (op->unit > VA_UNIT_SFU || !op->has_dest || op->nr_staging_dests ||
       op->nr_staging_srcs || op->nr_srcs != use->nr_srcs ||
       bi_get_opcode_props(use)->message || bi_side_effects(use) || bi_instr_uses_helpers(use) ||
       use->op == BI_OPCODE_MMUL_F32 || use->op == BI_OPCODE_MMUL_V2F16 ||
       use->op == BI_OPCODE_MMUL_V4S8 || use->op == BI_OPCODE_MMUL_V4U8)
      return false;

   unsigned slot = ~0u;
   bi_foreach_src(use, s) {
      const bi_index src = use->src[s];
      if (src.type != BI_INDEX_REGISTER)
         continue;
      if (src.offset || bi_count_read_registers(use, s) != 1 ||
          va_src_info(use->op, s).size == VA_SIZE_64)
         return false;
      if (src.value == mov->dest[0].value) {
         if (slot != ~0u || va_src_info(use->op, s).size != VA_SIZE_32)
            return false;
         slot = s;
      }
   }
   if (slot == ~0u)
      return false;

   /* Only src0 can widen a LUT byte. Swap the AND operands only for a
    * zero shift and an unmodified word, and avoid signed byte extension.
    */
   if (use->op == BI_OPCODE_LSHIFT_AND_I32 && slot == 1 && mov->index < 128 &&
       bi_is_value_equiv(use->src[1], mov->dest[0]) &&
       bi_is_value_equiv(use->src[0], bi_strip_index(use->src[0])) &&
       bi_is_word_equiv(use->src[2], va_zero_lut())) {
      bi_index lut = va_lut_index_8(mov->index);
      if (!bi_is_null(lut)) {
         bi_index x = use->src[0], mask = use->src[1];
         use->src[0] = lut;
         use->src[1] = x;
         if (va_validate_fau(use))
            return true;
         use->src[0] = x;
         use->src[1] = mask;
      }
   }

   /* Do not allocate a word if repairing the FAU conflict would need
    * another register. The existing allocation is already final.
    */
   int found = pan_lookup_pushed_imm(fau, mov->index);
   unsigned word = found < 0 ? fau->count : (unsigned)found;
   if (word >= MIN2(fau->max, 128))
      return false;

   bi_index old = use->src[slot];
   bi_replace_src(use, slot, bi_fau((enum bir_fau)(BIR_FAU_UNIFORM | (word >> 1)), word & 1));
   if (!va_validate_fau(use)) {
      use->src[slot] = old;
      return false;
   }

   if (found < 0)
      pan_fau_emit_const(fau, mov->index);
   return true;
}

static void
g2_fold_fragment_immediates(bi_context *ctx)
{
   bool candidate = false;
   bi_regmask partial = 0;
   bi_foreach_instr_global(ctx, I) {
      candidate |= I->op == BI_OPCODE_IADD_IMM_I32;
      bi_foreach_dest(I, d) {
         if (I->dest[d].type == BI_INDEX_REGISTER && I->dest[d].swizzle != BI_SWIZZLE_H01)
            partial |= bi_instr_write_mask(I);
      }
   }

   if (!candidate)
      return;

   /* Walk backwards. only[r] names the sole consumer before the next
    * definition, or NULL for a live-out value or multiple consumers.
    * Exclude partial writes because liveness is tracked in whole words.
    */
   bi_postra_liveness(ctx);
   bi_foreach_block(ctx, block) {
      bi_instr *only[BI_NUM_REGS] = {0};
      bi_regmask live = block->reg_live_out;
      bi_foreach_instr_in_block_safe_rev(block, I) {
         if (I->op == BI_OPCODE_IADD_IMM_I32 && !I->saturate && g2_immutable_move(I)) {
            unsigned r = I->dest[0].value;
            if (only[r] && !(partial & BI_REG_BIT(r)) &&
                g2_fold_immediate(ctx->info.fau, I, only[r])) {
               ctx->g2_folded_imm = true;
               only[r] = NULL;
               live &= ~BI_REG_BIT(r);
               bi_remove_instruction(I);
               continue;
            }
         }

         if (bi_is_branch(I) || I->op == BI_OPCODE_BLEND)
            memset(only, 0, sizeof(only));
         bi_foreach_dest(I, d) {
            if (I->dest[d].type != BI_INDEX_REGISTER)
               continue;
            bi_regmask written = bi_reg_mask(bi_count_write_registers(I, d)) << I->dest[d].value;
            live &= ~written;
            bi_foreach_reg(r, written)
               only[r] = NULL;
         }
         bi_regmask read = bi_instr_read_mask(I, false);
         bi_foreach_reg(r, read)
            only[r] = (live & BI_REG_BIT(r)) ? NULL : I;
         live |= read;
      }
   }
}

static bool
g2_pair_tex(const bi_instr *I)
{
   return (I->op == BI_OPCODE_TEX_SINGLE || I->op == BI_OPCODE_TEX_FETCH ||
           I->op == BI_OPCODE_TEX_GATHER) &&
          !I->tex_dual_comps && I->nr_dests == 1 && I->dest[0].type == BI_INDEX_REGISTER &&
          valhall_opcodes[I->op].sr_write_count;
}

static bool
g2_reorderable_alu(bi_instr *I, bool post_ra)
{
   const struct va_opcode_info *op = &valhall_opcodes[I->op];
   if (op->unit > VA_UNIT_SFU || !op->has_dest || op->nr_staging_dests ||
       op->nr_staging_srcs || op->nr_srcs != I->nr_srcs || I->nr_dests != 1 ||
       bi_get_opcode_props(I)->message || bi_side_effects(I) || bi_instr_uses_helpers(I) ||
       I->op == BI_OPCODE_MMUL_F32 || I->op == BI_OPCODE_MMUL_V2F16 ||
       I->op == BI_OPCODE_MMUL_V4S8 || I->op == BI_OPCODE_MMUL_V4U8)
      return false;

   if (post_ra) {
      if (I->dest[0].type != BI_INDEX_REGISTER || I->dest[0].swizzle != BI_SWIZZLE_H01)
         return false;
   } else if (!bi_is_ssa(I->dest[0])) {
      return false;
   }

   bi_foreach_src(I, s) {
      bi_index src = I->src[s];
      if (src.type == BI_INDEX_FAU && !(src.value & (BIR_FAU_UNIFORM | BIR_FAU_IMMEDIATE)))
         return false;
      if (src.type == BI_INDEX_REGISTER &&
          (!post_ra || src.offset || bi_count_read_registers(I, s) != 1 ||
           va_src_info(I->op, s).size == VA_SIZE_64))
         return false;
   }
   return true;
}

void
bi_opt_early_discard(bi_context *ctx)
{
   bi_block *entry = bi_entry_block(ctx);
   bi_instr *window[64];
   unsigned n = 0, count = 0;
   bi_foreach_instr_in_block(entry, I) {
      if (++count > ARRAY_SIZE(window))
         return;
      if (I->op != BI_OPCODE_DISCARD_F32) {
         if (I->op == BI_OPCODE_SPLIT_I32 || (!bi_is_branch(I) && g2_reorderable_alu(I, false)))
            window[n++] = I;
         else
            n = 0;
         continue;
      }

      if (n < 8)
         return;

      BITSET_WORD *needed = calloc(BITSET_WORDS(ctx->ssa_alloc), sizeof(BITSET_WORD));
      if (!needed)
         return;

      bi_foreach_ssa_src(I, s)
         BITSET_SET(needed, I->src[s].value);

      /* Keep the predicate and vector splits in place. Sink only independent
       * SSA arithmetic, preserving the order of both groups. */
      while (n) {
         bi_instr *J = window[--n];
         if (J->op == BI_OPCODE_SPLIT_I32 || BITSET_TEST(needed, J->dest[0].value)) {
            bi_foreach_ssa_src(J, s)
               BITSET_SET(needed, J->src[s].value);
         } else {
            bi_remove_instruction(J);
            list_add(&J->link, &I->link);
         }
      }
      free(needed);
      return;
   }
}

bool
bi_opt_reuse_tls_fills(bi_context *ctx)
{
   bool progress = false;
   bi_foreach_block(ctx, block) {
      bi_instr *prev = NULL;
      bi_regmask reads = 0, writes = 0;

      bi_foreach_instr_in_block_safe(block, I) {
         unsigned words = va_direct_tls_words(I);
         if (!words || !I->nr_dests) {
            if (prev && !bi_is_branch(I) && g2_reorderable_alu(I, true)) {
               reads |= bi_instr_read_mask(I, false);
               writes |= bi_instr_write_mask(I);
            } else {
               prev = NULL;
            }
            continue;
         }

         bi_index dest = I->dest[0];
         if (dest.type != BI_INDEX_REGISTER || dest.value + words > BI_NUM_REGS ||
             !bi_is_value_equiv(dest, bi_register(dest.value))) {
            prev = NULL;
            continue;
         }

         if (prev && prev->byte_offset == I->byte_offset &&
             prev->dest[0].value == dest.value) {
            bi_regmask earlier = bi_instr_write_mask(prev);
            bi_regmask later = bi_instr_write_mask(I);
            if (!(writes & (earlier | later)) && !(reads & (later & ~earlier))) {
               if (later & ~earlier)
                  prev->op = I->op;
               bi_remove_instruction(I);
               progress = true;
               continue;
            }
         }

         prev = I;
         reads = writes = 0;
      }
   }
   return progress;
}

static bool
g2_tls_store(const bi_instr *I)
{
   return !I->nr_dests && va_direct_tls_words(I) == 1 && !I->flow &&
          I->src[0].type == BI_INDEX_REGISTER &&
          bi_is_value_equiv(I->src[0], bi_register(I->src[0].value));
}

static bool
g2_tls_store_movable(bi_instr *I)
{
   if (I->flow)
      return false;
   if (g2_reorderable_alu(I, true))
      return true;
   switch (I->op) {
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

static bool
g2_pack_tls_store_run(bi_context *ctx, bi_block *block, bi_instr *tail, bi_regmask live)
{
   bi_instr *stores[4] = {tail};
   unsigned count = 1, chosen = 0, base = 0, distance = 0;
   bi_regmask busy = live;
   if (pan_g2_preload_direct())
      busy |= BI_REG_BIT(1);
   for (bi_instr *I = tail; ; I = bi_prev_op(I)) {
      busy |= bi_instr_read_mask(I, false) | bi_instr_write_mask(I);
      if (I != tail && g2_tls_store(I)) {
         if ((I->byte_offset >> 4) != (tail->byte_offset >> 4) ||
             I->byte_offset != tail->byte_offset - (int)count * 4)
            break;
         stores[count++] = I;
         bi_regmask available = bi_reg_mask(ctx->info.work_reg_count) & ~busy;
         bi_regmask starts = available & BI_REGS_EVEN;
         for (unsigned n = 1; n < count; ++n)
            starts &= available >> n;
         if (starts) {
            chosen = count;
            base = bi_regs_ffs(starts) - 1;
         }
         if (count == ARRAY_SIZE(stores))
            break;
      } else if (I != tail && !g2_tls_store_movable(I)) {
         break;
      }
      if (++distance == 24 || I->link.prev == &block->instructions)
         break;
   }
   if (!chosen)
      return false;
   const int offset = tail->byte_offset - (chosen - 1) * 4;
   for (unsigned n = 0; n < chosen; ++n) {
      bi_instr *I = stores[n];
      bi_builder b = bi_init_builder(ctx, bi_before_instr(I));
      bi_mov_i32_to(&b, bi_register(base + chosen - 1 - n), I->src[0]);
      if (n)
         bi_remove_instruction(I);
   }
   const enum bi_opcode op[] = {BI_OPCODE_STORE_I32, BI_OPCODE_STORE_I64,
                                BI_OPCODE_STORE_I96, BI_OPCODE_STORE_I128};
   tail->op = op[chosen - 1];
   tail->src[0] = bi_register(base);
   tail->byte_offset = offset;
   return true;
}

bool
bi_opt_pack_tls_stores(bi_context *ctx)
{
   bool progress = false;
   bi_postra_liveness(ctx);
   bi_foreach_block(ctx, block) {
      bi_regmask live = block->reg_live_out;
      bi_foreach_instr_in_block_rev(block, I) {
         if (g2_tls_store(I))
            progress |= g2_pack_tls_store_run(ctx, block, I, live);
         live = bi_postra_liveness_ins(live, I);
      }
   }
   return progress;
}

static bool
g2_tls_load(const bi_instr *I)
{
   return I->nr_dests == 1 && va_direct_tls_words(I) == 1 && !I->flow &&
          I->dest[0].type == BI_INDEX_REGISTER &&
          bi_is_value_equiv(I->dest[0], bi_register(I->dest[0].value));
}

static bool
g2_pack_tls_load_run(bi_context *ctx, bi_block *block, bi_instr *tail, bi_regmask live)
{
   bi_instr *loads[4] = {tail};
   unsigned count = 1, chosen = 0, base = 0, distance = 0;
   bi_regmask busy = live;
   for (bi_instr *I = tail; ; I = bi_prev_op(I)) {
      if (bi_is_branch(I) || bi_is_scheduling_barrier(I) || I->flow)
         break;
      busy |= bi_instr_read_mask(I, false) | bi_instr_write_mask(I);
      if (I != tail && g2_tls_load(I)) {
         if ((I->byte_offset >> 4) == (tail->byte_offset >> 4) &&
             I->byte_offset == tail->byte_offset - (int)count * 4) {
            loads[count++] = I;
            bi_regmask available = bi_reg_mask(ctx->info.work_reg_count) & ~busy;
            bi_regmask starts = available & BI_REGS_EVEN;
            for (unsigned n = 1; n < count; ++n)
               starts &= available >> n;
            if (starts) {
               chosen = count;
               base = bi_regs_ffs(starts) - 1;
            }
            if (count == ARRAY_SIZE(loads))
               break;
         }
      } else if (I != tail && !(I->nr_dests && va_direct_tls_words(I)) &&
                 !g2_tls_store_movable(I)) {
         break;
      }
      if (++distance == 24 || I->link.prev == &block->instructions)
         break;
   }
   if (!chosen)
      return false;
   bi_instr *first = loads[chosen - 1];
   bi_builder b = bi_init_builder(ctx, bi_after_instr(first));
   bi_mov_i32_to(&b, first->dest[0], bi_register(base));
   first->op = g2_tls_loads[chosen - 1];
   first->dest[0] = bi_register(base);
   for (unsigned n = 0; n + 1 < chosen; ++n) {
      bi_instr *I = loads[n];
      I->op = BI_OPCODE_MOV_I32;
      bi_drop_srcs(I, 1);
      I->src[0] = bi_register(base + chosen - 1 - n);
   }
   return true;
}

bool
bi_opt_pack_tls_loads(bi_context *ctx)
{
   bool progress = false;
   bi_regmask partial = pan_g2_preload_direct() ? BI_REG_BIT(1) : 0;
   bi_foreach_instr_global(ctx, I) {
      bi_foreach_dest(I, d) {
         if (I->dest[d].type == BI_INDEX_REGISTER && I->dest[d].swizzle != BI_SWIZZLE_H01)
            partial |= bi_instr_write_mask(I);
      }
   }
   bi_postra_liveness(ctx);
   bi_foreach_block(ctx, block) {
      bi_regmask live = block->reg_live_out;
      bi_foreach_instr_in_block_rev(block, I) {
         if (g2_tls_load(I))
            progress |= g2_pack_tls_load_run(ctx, block, I, live | partial);
         live = bi_postra_liveness_ins(live, I);
      }
   }
   return progress;
}

static bool
g2_fetch_xy(bi_instr *I)
{
   if (I->op != BI_OPCODE_TEX_FETCH || !I->g2_linear_fetch || I->sr_count != 2 ||
       I->dimension != BI_DIMENSION_2D || I->array_enable ||
       I->texel_offset || I->wide_indices || I->src[0].type != BI_INDEX_REGISTER ||
       I->dest[0].type != BI_INDEX_REGISTER || I->flow)
      return false;

   bi_foreach_src(I, s) {
      bi_index src = I->src[s];
      if (src.type == BI_INDEX_FAU && !(src.value & (BIR_FAU_UNIFORM | BIR_FAU_IMMEDIATE)))
         return false;
   }

   return true;
}

void
bi_opt_pair_fetches(bi_context *ctx)
{
   bi_foreach_block(ctx, block) {
      bi_instr *first = NULL;
      unsigned gap = 0;
      bi_regmask reads = 0, writes = 0;
      bi_foreach_instr_in_block_safe(block, I) {
         if (!g2_fetch_xy(I)) {
            if (first && gap < 12 && !I->flow && !bi_is_branch(I) &&
                g2_reorderable_alu(I, true)) {
               reads |= bi_instr_read_mask(I, false);
               writes |= bi_instr_write_mask(I);
               gap++;
            } else {
               first = NULL;
            }
            continue;
         }

         /* Issue the second fetch before the first result is consumed.
          * Leave the order of messages intact and check RAW, WAR and WAW
          * against every scalar instruction crossed, including descriptors.
          */
         if (first && gap && bi_is_equiv(first->src[0], I->src[0]) &&
             !(bi_instr_write_mask(first) & bi_instr_read_mask(I, false)) &&
             (bi_instr_write_mask(first) & reads) &&
             !(writes & bi_instr_read_mask(I, false)) &&
             !((reads | writes) & bi_instr_write_mask(I))) {
            bi_remove_instruction(I);
            list_add(&I->link, &first->link);
            first = NULL;
         } else {
            first = I;
            gap = 0;
            reads = writes = 0;
         }
      }
   }
}

static void
g2_overlap_tex(bi_block *block, bi_instr *next, bi_regmask *live, bi_regmask reserved)
{
   bi_instr *defer[16], *first = next;
   unsigned distance = 0;
   do {
      if (first->link.prev == &block->instructions)
         return;
      first = bi_prev_op(first);
      if (g2_pair_tex(first))
         break;
      if (++distance > ARRAY_SIZE(defer) || !g2_reorderable_alu(first, true))
         return;
   } while (true);

   bi_regmask result = bi_instr_write_mask(first);
   bi_regmask remaining = result, reads = 0, writes = 0;
   bi_regmask busy = reserved | *live | result | bi_instr_read_mask(first, false);
   unsigned count = 0;
   for (bi_instr *I = bi_next_op(first);; I = bi_next_op(I)) {
      bi_regmask r = bi_instr_read_mask(I, false), w = bi_instr_write_mask(I);
      busy |= r | w;
      if ((r & (remaining | writes)) || (w & (reads | writes))) {
         if (I == next)
            return;
         defer[count++] = I;
         reads |= r & ~remaining;
         writes |= w;
      }
      remaining &= ~w;
      if (I == next)
         break;
   }

   if (!count || remaining == result || (remaining & (*live | reserved)))
      return;

   bi_regmask starts = ~busy & BI_REGS_EVEN;
   for (unsigned i = 1; i < bi_count_write_registers(first, 0); i++)
      starts &= ~busy >> i;
   if (!starts)
      return;

   const unsigned base = bi_regs_ffs(starts) - 1, old = first->dest[0].value;
   first->dest[0].value = base;
   remaining = result;
   for (bi_instr *I = bi_next_op(first); I != next; I = bi_next_op(I)) {
      bi_foreach_src(I, s) {
         bi_index *src = &I->src[s];
         if (src->type == BI_INDEX_REGISTER && (remaining & BI_REG_BIT(src->value)))
            src->value = base + (src->value - old);
      }
      remaining &= ~bi_instr_write_mask(I);
   }

   while (count) {
      bi_instr *I = defer[--count];
      bi_remove_instruction(I);
      list_add(&I->link, &next->link);
      *live = bi_postra_liveness_ins(*live, I);
   }
}

static void
g2_overlap_textures(bi_context *ctx)
{
   bi_regmask reserved = bi_reg_mask(16) | ~bi_reg_mask(ctx->info.work_reg_count);
   unsigned textures = 0;
   bi_foreach_instr_global(ctx, I) {
      textures += g2_pair_tex(I);
      bi_foreach_dest(I, d) {
         if (I->dest[d].type == BI_INDEX_REGISTER && I->dest[d].swizzle != BI_SWIZZLE_H01)
            reserved |= bi_instr_write_mask(I);
      }
   }
   if (textures < 2)
      return;

   bi_postra_liveness(ctx);
   bi_foreach_block(ctx, block) {
      bi_regmask live = block->reg_live_out;
      bi_foreach_instr_in_block_rev(block, I) {
         if (g2_pair_tex(I))
            g2_overlap_tex(block, I, &live, reserved);
         live = bi_postra_liveness_ins(live, I);
      }
   }
}

static bool
g2_var_tex_match(const bi_instr *load, const bi_instr *tex)
{
   if (load->op != BI_OPCODE_LD_VAR_BUF_IMM_F32 || load->index ||
       load->source_format != BI_SOURCE_FORMAT_F32 ||
       load->register_format != BI_REGISTER_FORMAT_F32 ||
       load->sample != BI_SAMPLE_CENTER || load->update != BI_UPDATE_STORE ||
       load->vecsize != BI_VECSIZE_V2 || tex->op != BI_OPCODE_TEX_SINGLE ||
       tex->dimension != BI_DIMENSION_2D || tex->tex_dual_comps ||
       tex->va_lod_mode != BI_VA_LOD_MODE_COMPUTED_LOD ||
       tex->array_enable || tex->texel_offset || tex->wide_indices || tex->shadow ||
       tex->register_format != BI_REGISTER_FORMAT_F32 || tex->sr_count != 2 ||
       !tex->write_mask || (tex->write_mask & (tex->write_mask + 1)) ||
       tex->nr_srcs != 3 || tex->src[0].type != BI_INDEX_REGISTER ||
       !bi_is_value_equiv(load->dest[0], tex->src[0]))
      return false;

   bi_index handle = tex->src[1];
   return handle.type == BI_INDEX_FAU && !handle.offset &&
          (handle.value & ~31u) == BIR_FAU_UNIFORM &&
          bi_is_equiv(handle, tex->src[2]) && tex->src[2].offset == 1;
}

static void
g2_fuse_var_tex(bi_context *ctx)
{
   bi_regmask partial = 0;
   bool candidate = false;
   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block(block, I) {
         if (I->op == BI_OPCODE_LD_VAR_BUF_IMM_F32 &&
             I->link.next != &block->instructions && g2_var_tex_match(I, bi_next_op(I)))
            candidate = true;
         bi_foreach_dest(I, d) {
            if (I->dest[d].type == BI_INDEX_REGISTER && I->dest[d].swizzle != BI_SWIZZLE_H01)
               partial |= bi_instr_write_mask(I);
         }
      }
   }
   if (!candidate)
      return;

   bi_postra_liveness(ctx);
   bi_foreach_block(ctx, block) {
      bi_regmask live = block->reg_live_out;
      bi_instr *remove = NULL;
      bi_foreach_instr_in_block_safe_rev(block, I) {
         if (I == remove) {
            bi_remove_instruction(I);
            remove = NULL;
            continue;
         }

         if (I->op == BI_OPCODE_TEX_SINGLE && I->link.prev != &block->instructions) {
            bi_instr *load = bi_prev_op(I);
            if (g2_var_tex_match(load, I) &&
                !(bi_instr_write_mask(load) & (partial | (live & ~bi_instr_write_mask(I))))) {
               I->g2_var_tex = true;
               I->sample = load->sample;
               I->update = load->update;
               I->src[0] = bi_null();
               I->sr_count = 0;
               remove = load;
            }
         }
         live = bi_postra_liveness_ins(live, I);
      }
   }
}

static bool
g2_fau_multiplier(const bi_instr *I)
{
   return I->op == BI_OPCODE_FMA_F32 && I->src[0].type == BI_INDEX_REGISTER &&
          I->src[1].type == BI_INDEX_FAU && (I->src[1].value & BIR_FAU_UNIFORM) &&
          !(I->src[1].value & BIR_FAU_IMMEDIATE);
}

static bool
g2_cache_fau_multiplier(bi_context *ctx, bi_block *block, bi_instr *tail, bi_regmask live)
{
   bi_regmask busy = live;
   if (ctx->stage == MESA_SHADER_FRAGMENT && pan_g2_preload_direct())
      busy |= BI_REG_BIT(1);
   bi_instr *first = NULL;
   unsigned count = 0, reg = 0, distance = 0;
   for (bi_instr *I = tail; ; I = bi_prev_op(I)) {
      if (bi_is_branch(I) || bi_is_scheduling_barrier(I) || I->flow)
         break;
      busy |= bi_instr_read_mask(I, false) | bi_instr_write_mask(I);
      const bi_regmask available = bi_reg_mask(ctx->info.work_reg_count) & ~busy;
      if (!available)
         break;
      if (g2_fau_multiplier(I) && bi_is_word_equiv(I->src[1], tail->src[1])) {
         if (++count >= 3) {
            first = I;
            reg = bi_regs_ffs(available) - 1;
         }
      }
      if (++distance == 64 || I->link.prev == &block->instructions)
         break;
   }
   if (!first)
      return false;
   const bi_index fau = tail->src[1];
   bi_builder b = bi_init_builder(ctx, bi_before_instr(first));
   bi_mov_i32_to(&b, bi_register(reg), bi_strip_index(fau));
   for (bi_instr *I = first; ; I = bi_next_op(I)) {
      if (g2_fau_multiplier(I) && bi_is_word_equiv(I->src[1], fau))
         bi_replace_src(I, 1, bi_register(reg));
      if (I == tail)
         break;
   }
   return true;
}

bool
bi_opt_cache_fau_multipliers(bi_context *ctx)
{
   bool progress = false;
   bi_postra_liveness(ctx);
   bi_foreach_block(ctx, block) {
      bi_regmask live = block->reg_live_out;
      bi_foreach_instr_in_block_rev(block, I) {
         if (g2_fau_multiplier(I))
            progress |= g2_cache_fau_multiplier(ctx, block, I, live);
         live = bi_postra_liveness_ins(live, I);
      }
   }
   return progress;
}

static void
bi_opt_post_ra(bi_context *ctx)
{
   bi_foreach_instr_global_safe(ctx, ins) {
      if (ins->op == BI_OPCODE_MOV_I32 &&
          bi_is_equiv(ins->dest[0], ins->src[0]))
         bi_remove_instruction(ins);
   }

   if (ctx->arch >= 15 && (pan_g2_isel() & 32768))
      g2_merge_join_copies(ctx);

   if (ctx->arch >= 15 && (pan_g2_isel() & BITFIELD_BIT(21)))
      g2_drop_redundant_copies(ctx);

   if (ctx->arch == 15 && ctx->stage == MESA_SHADER_COMPUTE && ctx->num_blocks > 1 &&
       (pan_g2_gcm_vn() & BITFIELD_BIT(3)))
      g2_reuse_incoming_constants(ctx);

   if (ctx->arch >= 15 && ctx->info.tls_size && (pan_g2_isel() & BITFIELD_BIT(24)))
      g2_merge_tls(ctx);

   if (ctx->g2_saved_spills && (pan_g2_spill() & BITFIELD_BIT(5)))
      g2_compact_spill_slots(ctx);

   if (ctx->arch == 15 && ctx->stage == MESA_SHADER_COMPUTE && ctx->info.tls_size &&
       (pan_g2_spill() & BITFIELD_BIT(6)))
      g2_merge_interleaved_fills(ctx);

   if (ctx->arch == 15 && ctx->stage == MESA_SHADER_COMPUTE &&
       (pan_g2_gcm_vn() & BITFIELD_BIT(5)))
      g2_coalesce_word_copies(ctx);

   if (ctx->arch == 15 && ctx->stage == MESA_SHADER_FRAGMENT && !ctx->nir->info.internal &&
       !ctx->inputs->is_blend && ctx->inputs->fau.promote_immediates &&
       (pan_g2_latency() & BITFIELD_BIT(21)))
      g2_fold_fragment_immediates(ctx);

   if (ctx->arch == 15 && !ctx->nir->info.internal && !ctx->inputs->is_blend &&
       (ctx->stage == MESA_SHADER_FRAGMENT || ctx->stage == MESA_SHADER_COMPUTE) &&
       (pan_g2_latency() & BITFIELD_BIT(22)))
      g2_overlap_textures(ctx);

   if (g2_pair_fetch_enabled(ctx))
      bi_opt_pair_fetches(ctx);

   if (ctx->arch == 15 && ctx->stage == MESA_SHADER_FRAGMENT &&
       !ctx->nir->info.internal && !ctx->inputs->is_blend &&
       (pan_g2_latency() & BITFIELD_BIT(23)))
      g2_fuse_var_tex(ctx);

   if (ctx->arch == 15 && !ctx->nir->info.internal && !ctx->inputs->is_blend &&
       (ctx->stage == MESA_SHADER_FRAGMENT || ctx->stage == MESA_SHADER_COMPUTE) &&
       (pan_g2_latency() & BITFIELD_BIT(20)))
      bi_opt_cache_fau_multipliers(ctx);
}

/* Dead code elimination for branches at the end of a block - only one branch
 * per block is legal semantically, but unreachable jumps can be generated.
 * Likewise on Bifrost we can generate jumps to the terminal block which need
 * to be lowered away to a jump to #0x0, which induces successful termination.
 * That trick doesn't work on Valhall, which needs a NOP inserted in the
 * terminal block instead.
 */
static void
bi_lower_branch(bi_context *ctx, bi_block *block)
{
   bool cull_terminal = (ctx->arch <= 8);
   bool branched = false;

   bi_foreach_instr_in_block_safe(block, ins) {
      if (!ins->branch_target)
         continue;

      if (branched) {
         bi_remove_instruction(ins);
         continue;
      }

      branched = true;

      if (!bi_is_terminal_block(ins->branch_target))
         continue;

      if (cull_terminal)
         ins->branch_target = NULL;
      else if (ins->branch_target)
         ins->branch_target->needs_nop = true;
   }
}

static void
bi_pack_clauses(bi_context *ctx, struct util_dynarray *binary, unsigned offset)
{
   unsigned final_clause = bi_pack(ctx, binary);

   /* If we need to wait for ATEST or BLEND in the first clause, pass the
    * corresponding bits through to the renderer state descriptor */
   bi_block *first_block = list_first_entry(&ctx->blocks, bi_block, link);
   bi_clause *first_clause = bi_next_clause(ctx, first_block, NULL);

   unsigned first_deps = first_clause ? first_clause->dependencies : 0;
   ctx->info.bifrost->wait_6 = (first_deps & (1 << 6));
   ctx->info.bifrost->wait_7 = (first_deps & (1 << 7));

   /* Pad the shader with enough zero bytes to trick the prefetcher,
    * unless we're compiling an empty shader (in which case we don't pad
    * so the size remains 0) */
   unsigned prefetch_size = BIFROST_SHADER_PREFETCH - final_clause;

   if (binary->size - offset) {
      memset(util_dynarray_grow(binary, uint8_t, prefetch_size), 0,
             prefetch_size);
   }
}

static int
compare_u32_desc(const void *a, const void *b, void *_)
{
   const uint32_t va = *(const uint32_t *)a, vb = *(const uint32_t *)b;
   return va > vb ? -1 : va < vb;
}

static int
compare_u32(const void* a, const void* b, void* _)
{
   const uint32_t va = (uintptr_t)a;
   const uint32_t vb = (uintptr_t)b;
   return va - vb;
}

/* PAN_G2_BDA_PUSH bit 12 for v15 compute shaders, PAN_G2_ISEL2 bit 1 for the other stages (which
 * without it keep the broken order of compare_u32() above, see PAN_G2_ISEL bit 11). The
 * constants that get a FAU word, exactly as many as there are free words. A constant without one is built with a move once in every block that
 * reads it (bi_opt_cse works within a block), so its price is the number of blocks that read
 * it, each counted eight times for every loop around it. A threshold on the number of uses
 * instead (bit 7) hands the words out in program order among the constants that sit at the
 * threshold: constants used twice at the top of the shader kept those of a loop out. */
#define G2_MAX_LOOP_WEIGHT_DEPTH 4

struct g2_const_rank {
   uint64_t value;
   bool pair;
   uint32_t uses;
   uint64_t price;
};

static int
g2_cmp_const_rank(const void *_a, const void *_b)
{
   const struct g2_const_rank *a = _a, *b = _b;

   if (a->price != b->price)
      return a->price > b->price ? -1 : 1;
   if (a->uses != b->uses)
      return a->uses > b->uses ? -1 : 1;
   if (a->pair != b->pair)
      return a->pair ? 1 : -1;
   return a->value < b->value ? -1 : a->value > b->value;
}

/* PAN_G2_BDA_PUSH bit 15: pairs holds the 64-bit sources made of two constants, the handle of
 * nearly every texture instruction. Without a FAU slot for both words these take two moves, so
 * a slot is worth as much per word as the word of a single constant is. The pairs that are chosen
 * get their slots here. */
static struct hash_table_u64 *
g2_choose_fau_constants(bi_context *ctx, struct hash_table_u64 *all, struct hash_table_u64 *pairs,
                        unsigned count, unsigned max)
{
   struct hash_table_u64 *chosen = _mesa_hash_table_u64_create(ctx);
   struct hash_table_u64 *index = _mesa_hash_table_u64_create(ctx);
   struct hash_table_u64 *pair_index = pairs ? _mesa_hash_table_u64_create(ctx) : NULL;
   struct g2_const_rank *rank = rzalloc_array(ctx, struct g2_const_rank, count);
   uint8_t *depth = rzalloc_array(ctx, uint8_t, ctx->num_blocks);
   unsigned n = 0;

   hash_table_u64_foreach(all, entry) {
      rank[n].value = entry.key;
      _mesa_hash_table_u64_insert(index, entry.key, (void *)(uintptr_t)(n + 1));
      n++;
   }
   if (pairs) {
      hash_table_u64_foreach(pairs, entry) {
         rank[n].value = entry.key;
         rank[n].pair = true;
         _mesa_hash_table_u64_insert(pair_index, entry.key, (void *)(uintptr_t)(n + 1));
         n++;
      }
   }
   assert(n == count);

   /* A loop is every block from its header to the last block that jumps back to it */
   bi_foreach_block(ctx, header) {
      unsigned last = header->index;
      bool loop = false;

      bi_foreach_predecessor(header, pred) {
         if ((*pred)->index >= header->index) {
            last = MAX2(last, (*pred)->index);
            loop = true;
         }
      }

      for (unsigned i = header->index; loop && i <= last; ++i)
         depth[i] = MIN2(depth[i] + 1, G2_MAX_LOOP_WEIGHT_DEPTH);
   }

   bi_foreach_block(ctx, block) {
      struct hash_table_u64 *here = _mesa_hash_table_u64_create(ctx);
      struct hash_table_u64 *pairs_here = pairs ? _mesa_hash_table_u64_create(ctx) : NULL;

      bi_foreach_instr_in_block(block, I) {
         if (I->op != BI_OPCODE_PHI)
            va_count_constants(ctx, I, here, pairs_here);
      }

      hash_table_u64_foreach(here, entry) {
         unsigned i = (uintptr_t)_mesa_hash_table_u64_search(index, entry.key);
         assert(i > 0);
         rank[i - 1].uses += (uintptr_t)entry.data;
         rank[i - 1].price += 1ull << (3 * depth[block->index]);
      }

      if (pairs) {
         hash_table_u64_foreach(pairs_here, entry) {
            unsigned i = (uintptr_t)_mesa_hash_table_u64_search(pair_index, entry.key);
            assert(i > 0);
            rank[i - 1].uses += (uintptr_t)entry.data;
            rank[i - 1].price += 1ull << (3 * depth[block->index]);
         }
         _mesa_hash_table_u64_destroy(pairs_here);
      }

      _mesa_hash_table_u64_destroy(here);
   }

   qsort(rank, count, sizeof(*rank), g2_cmp_const_rank);

   /* A pair starts at an even word: when the next one is odd, the best single constant goes
    * there first. */
   struct pan_fau_layout *fau = ctx->info.fau;
   bool pad = pairs && (fau->count & 1);
   for (unsigned i = 0; i < count && max; ++i) {
      if (!rank[i].pair) {
         _mesa_hash_table_u64_insert(chosen, rank[i].value, (void *)(uintptr_t)1);
         if (pad)
            pan_fau_emit_const(fau, rank[i].value);
         pad = false;
         max--;
      } else if (max >= 2u + pad) {
         rank[i].uses = UINT32_MAX;
         max -= 2;
      }
   }
   for (unsigned i = 0; i < count; ++i) {
      if (rank[i].pair && rank[i].uses == UINT32_MAX)
         pan_fau_emit_const_pair(fau, rank[i].value, rank[i].value >> 32);
   }

   if (pairs)
      _mesa_hash_table_u64_destroy(pair_index);
   _mesa_hash_table_u64_destroy(index);
   ralloc_free(rank);
   ralloc_free(depth);
   return chosen;
}

DEBUG_GET_ONCE_BOOL_OPTION(g2_resched, "PAN_G2_RESCHED", true)

static bool
g2_resched_enabled(void)
{
   return debug_get_option_g2_resched();
}

bool
pan_g2_resched(void)
{
   return g2_resched_enabled();
}

DEBUG_GET_ONCE_NUM_OPTION(g2_ssa_slack, "PAN_G2_SSA_SLACK", 2)

/* PAN_G2_FUSE_CSEL=1 (default 0): fold a single-use compare into the CSEL that tests its
 * result against zero (see va_fuse_cmp_csel). */
DEBUG_GET_ONCE_BOOL_OPTION(g2_fuse_csel, "PAN_G2_FUSE_CSEL", true)

bool
pan_g2_fuse_csel(void)
{
   return debug_get_option_g2_fuse_csel();
}

/* PAN_G2_ISEL (bits 0-7, 15-17 and 19-21, plus 23 outside Android), v15 instruction selection, mostly around tests
 * of uniform flag words, which are common at the end of translated shaders:
 *   bit 0: an if on (x != 0) or (x == 0) branches on x itself, without the compare.
 *   bit 1: a compare read only by selects is folded into each of them (PAN_G2_FUSE_CSEL only
 *          does it for a compare with one use).
 *   bit 2: a uniform word that clashes with another uniform in two or more instructions is
 *          moved to a register once, at the top, instead of a move in front of each of them.
 *   bit 3: PAN_G2_UNIFORM_IF counts each value an if selects as two instructions, so an if
 *          that only picks between four values stays a branch.
 *   bit 4: the constant zero does not count against the 64 bits of uniforms and constants
 *          an instruction may read.
 *   bit 5: the two uniform words of an instruction may come from different 64-bit slots of
 *          one page. Both are what the vendor compiler emits; each saves a move.
 *   bit 6: register allocation puts a value that is only copied into an aligned register
 *          pair (the low word of an address) where the pair can start, saving the copy.
 *   bit 7: a load through a pointer whose low word has a constant added uses the constant
 *          as the load's offset.
 *   bit 8: FMIN(FMAX(x, lo), hi) becomes one FCLAMP.
 *   bit 9: register allocation asks for the final register (the colour of a BLEND, a
 *          staging register) all along the chain of instructions that lead to it.
 *   bit 10: AND with a small constant mask takes the mask as a byte or half of a table
 *           constant in its first source, in place of a MOV of the mask.
 *   bit 11: the constants that get a FAU word are the most used ones. compare_u32() above
 *           compares the addresses of the counts, so the list stays in hash table order
 *           and the threshold is the count of whichever constant sits at that index.
 *   bit 12: a wait that both successors of a conditional branch start with is done once
 *           ahead of the branch, where it rides on the instruction before it. Left at the
 *           start of a block it has nothing to ride on and costs a NOP: with the tests of
 *           a uniform word in a chain of ifs, every arm that touches a texture result
 *           started with one.
 *   bit 13: with bit 12, a successor counts as starting with the wait when the wait is
 *           within its first four instructions (bit 12 alone: its first instruction, or
 *           the block is only a branch).
 *   bit 15: after register allocation, the copies a block starts with (out of SSA: phi
 *           temporary to phi register, and the moves into the BLEND registers that can go
 *           up to the start) merge with the copies each predecessor ends with into one
 *           parallel copy per predecessor (g2_merge_join_copies).
 *   bit 16: (x >> n) & m with a shift used once becomes one RSHIFT_AND.i32
 *           (g2_fuse_rshift_and).
 *   bit 17: FMIN(FMIN(a, b), c) and FMAX(FMAX(a, b), c) become one three-source
 *           instruction of FCLAMP's class (va_fuse_minmax3).
 *   bit 18: with bit 17, the two opcodes are swapped (only to find out which is which).
 *   bit 19: FLOG.f32 / FEXPF.f32 / FSQRT.f32 (bi_emit_alu).
 *   bit 20: two lookups of one fragment shader block with the same coordinates in different
 *           textures become one TEX_DUAL (pan_nir_g2_fuse_tex_dual, bi_emit_tex_valhall).
 *   bit 22: branches do not carry the reconverge flow (va_insert_flow).
 * Bit 14 and bit 20's pass are in bifrost_nir.c. All 32 bits are taken: new ones go into
 * PAN_G2_ISEL2 (pan_compiler.h).
 */
/* Default: bits 0-7, 15-17 and 19-21. */
DEBUG_GET_ONCE_NUM_OPTION(g2_isel, "PAN_G2_ISEL",
                          DETECT_OS_ANDROID ? 3899647 :
                          DETECT_OS_LINUX ? (12288255u | BITFIELD_BIT(31)) : 12288255u)

unsigned
pan_g2_isel(void)
{
   return debug_get_option_g2_isel();
}

/* PAN_G2_LATENCY, v15: fewer memory round trips one after the other. The tiler waits for
 * position shading, and a position shader that sends a load, waits for it, uses it and only
 * then sends the next one takes one round trip per load.
 *   bit 0: loads do not wait for other loads (va_insert_flow), all stages.
 *   bit 1: vertex output stores wait for no memory access and none waits for them.
 *   bit 2: vertex shaders are scheduled for latency before register allocation
 *          (bi_latency_schedule): all the loads that can go out together do.
 *   bit 3: vertex shaders: the ifs texture size queries leave are flattened into selects.
 *   bit 4: vertex shaders: loads are not moved down to their first use, and go up past ifs
 *          and loops to where their address is known (g2_nir_hoist_loads).
 *   bit 5: compute shaders are compiled a second time with bits 0 and 2; kept when that costs no
 *          spill and no higher register step. Bit 6: the same for fragment shaders.
 *   bits 8-15: registers the schedule of bit 2 may fill, 0 for the default of 44. */
DEBUG_GET_ONCE_NUM_OPTION(g2_latency, "PAN_G2_LATENCY", DETECT_OS_ANDROID ? 0 : 101)

unsigned
pan_g2_latency(void)
{
   return debug_get_option_g2_latency();
}

DEBUG_GET_ONCE_BOOL_OPTION(g2_reuse_tex_pair, "PAN_G2_REUSE_TEX_PAIR", false)

bool
pan_g2_reuse_tex_pair(void)
{
   return debug_get_option_g2_reuse_tex_pair();
}

/* PAN_G2_PRELOAD_DIRECT=1 (default 1; 0 restores the copies): v15 fragment shaders read their inputs from r0-r4,
 * where the hardware puts them, instead of copying them to r26-r30 first (two or three
 * moves at the top of every fragment shader). Fragment and blend shaders must agree, so
 * this is one switch for the whole process. See bi_preload_reg. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_preload_direct, "PAN_G2_PRELOAD_DIRECT", true)

bool
pan_g2_preload_direct(void)
{
   return debug_get_option_g2_preload_direct();
}

/* PAN_G2_RA_TIGHT=N (default 0): a fragment shader above 32 registers is also compiled with the
 * other pre-RA schedule, keeping whichever needs fewer registers. Then a shader whose register
 * demand is at most N above
 * 32 or 48 is compiled again capped at that size, spilling the excess, and the capped variant
 * is kept if it has at most 4*N spill and fill instructions. The capped variant spills down to
 * 4 more registers below the cap than usual before LCRA: with the usual slack, LCRA could not
 * colour the rest and spilled again on its own. One register over a step drops a whole occupancy
 * step. */
DEBUG_GET_ONCE_NUM_OPTION(g2_ra_tight, "PAN_G2_RA_TIGHT", 0)

unsigned
pan_g2_ra_tight(void)
{
   return debug_get_option_g2_ra_tight();
}

static unsigned
g2_ssa_slack(void)
{
   return debug_get_option_g2_ssa_slack();
}

unsigned
pan_g2_ssa_slack(void)
{
   return g2_ssa_slack();
}

/* NIR to BIR, and everything that does not depend on how the shader is scheduled and allocated.
 * first: whether another variant follows that is made from the same NIR (IDVS). */
static void
g2_translate(bi_context *ctx, nir_shader *nir, bool first, bool sink_again)
{
   const enum bi_idvs_mode idvs = ctx->idvs;

   unsigned execution_mode = nir->info.float_controls_execution_mode;
   ctx->rtz_fp16 = nir_is_rounding_mode_rtz(execution_mode, 16);
   ctx->rtz_fp32 = nir_is_rounding_mode_rtz(execution_mode, 32);
   ctx->ftz_fp32 = nir_is_denorm_flush_to_zero(execution_mode, 32);

   if (idvs == BI_IDVS_POSITION || idvs == BI_IDVS_VARYING) {
      /* Specializing shaders for IDVS is destructive, so we need to
       * clone. However, the last (second) IDVS shader does not need
       * to be preserved so we can skip cloning that one.
       */
      if (first)
         ctx->nir = nir = nir_shader_clone(ctx, nir);

      uint64_t position = VA_SHADER_OUTPUT_POSITION_BIT |
                          VA_SHADER_OUTPUT_ATTRIB_BIT;

      NIR_PASS(_, nir, nir_inline_sysval, nir_intrinsic_load_shader_output_pan,
               (idvs == BI_IDVS_POSITION) ? position : VA_SHADER_OUTPUT_VARY_BIT);

      /* After specializing, clean up the mess */
      bool progress = true;

      while (progress) {
         progress = false;

         NIR_PASS(progress, nir, nir_opt_constant_folding);
         NIR_PASS(progress, nir, nir_opt_dce);
         NIR_PASS(progress, nir, nir_opt_dead_cf);
         NIR_PASS(progress, nir, nir_opt_cse);
      }
   }

   if ((ctx->g2_latency & BITFIELD_BIT(4)) || sink_again) {
      /* The last IDVS variant and unified shaders are not clones, and the retry without this
       * starts from the same NIR. */
      if (ctx->nir == nir && ralloc_parent(nir) != ctx)
         ctx->nir = nir = nir_shader_clone(ctx, nir);
      if (sink_again) {
         /* As bi_optimize_late_gcm() does without bit 4 */
         NIR_PASS(_, nir, nir_opt_sink, nir_move_all);
         NIR_PASS(_, nir, nir_opt_move, nir_move_all);
      } else {
         NIR_PASS(_, nir, g2_nir_hoist_loads);
      }
   }

   /* If nothing is pushed, all UBOs need to be uploaded */
   ctx->ubo_mask = ~0;

   list_inithead(&ctx->blocks);

   bool skip_internal = nir->info.internal;
   skip_internal &= !(bifrost_debug & BIFROST_DBG_INTERNAL);

   if (bifrost_debug & BIFROST_DBG_SHADERS && !skip_internal) {
      /* Assign lines. Must be done last. */
      if (bifrost_debug & BIFROST_DBG_DEBUGINFO)
         ralloc_free(nir_shader_gather_debug_info(nir, "", 1));

      nir_print_shader(nir, stderr);
   }

   ctx->allocated_vec = _mesa_hash_table_u64_create(ctx);

   nir_foreach_function_impl(impl, nir) {
      if (g2_pair_fetch_enabled(ctx))
         nir_metadata_require(impl, nir_metadata_divergence);

      nir_index_blocks(impl);
      nir_index_ssa_defs(impl);

      ctx->indexed_nir_blocks =
         rzalloc_array(ctx, bi_block *, impl->num_blocks);

      ctx->ssa_alloc += impl->ssa_alloc;

      emit_cf_list(ctx, &impl->body);
      bi_emit_phis_deferred(ctx);
      break; /* TODO: Multi-function shaders */
   }

   /* Index blocks now that we're done emitting */
   bi_foreach_block(ctx, block) {
      block->index = ctx->num_blocks++;
   }

   bi_validate(ctx, "NIR -> BIR");

   bool optimize = !(bifrost_debug & BIFROST_DBG_NOOPT);

   /* Runs before constant folding */
   bi_lower_swizzle(ctx);
   bi_validate(ctx, "Early lowering");

   /* Runs before copy prop */
   if (optimize && ctx->inputs->fau.pushable_ubos) {
      bi_opt_push_ubo(ctx);
   }

   if (likely(optimize)) {
      bi_opt_copy_prop(ctx);

      while (bi_opt_constant_fold(ctx))
         bi_opt_copy_prop(ctx);

      bi_opt_mod_prop_forward(ctx);
      bi_opt_mod_prop_backward(ctx);

      /* Push LD_VAR_IMM/VAR_TEX instructions. Must run after
       * mod_prop_backward to fuse VAR_TEX */
      if (ctx->arch == 7 && ctx->stage == MESA_SHADER_FRAGMENT &&
          !(bifrost_debug & BIFROST_DBG_NOPRELOAD)) {
         bi_opt_dce(ctx, false);
         bi_opt_message_preload(ctx);
         bi_opt_copy_prop(ctx);
      }

      bi_opt_dce(ctx, false);
      bi_opt_cse(ctx);
      bi_opt_dce(ctx, false);
      if (ctx->inputs->fau.pushable_ubos)
         bi_opt_reorder_push(ctx);
      bi_validate(ctx, "Optimization passes");
   }

   bi_lower_opt_instructions(ctx);
   bi_lower_mkvec_swz(ctx);

   if (ctx->arch >= 15 && (pan_g2_isel() & 65536))
      g2_fuse_rshift_and(ctx);

   if (ctx->arch >= 9) {
      va_lower_isel(ctx);
      va_optimize(ctx);
      if (optimize && ctx->arch == 15 && ctx->stage == MESA_SHADER_COMPUTE &&
          (pan_g2_bda_push() & BITFIELD_BIT(5)))
         g2_reuse_wls_base(ctx);

      /* Count how often a specific constant appears. */
      struct hash_table_u64 *const_hist = _mesa_hash_table_u64_create(ctx);
      const bool rank_constants =
         ctx->arch == 15 && (ctx->stage == MESA_SHADER_COMPUTE
                                ? pan_g2_bda_push() & BITFIELD_BIT(12)
                                : pan_g2_isel2() & BITFIELD_BIT(1));
      struct hash_table_u64 *pair_hist =
         rank_constants && ctx->inputs->fau.promote_immediates &&
               (pan_g2_bda_push() & BITFIELD_BIT(15))
            ? _mesa_hash_table_u64_create(ctx)
            : NULL;
      bi_foreach_instr_global_safe(ctx, I) {
         /* Phis become single moves so shouldn't be affected */
         if (I->op == BI_OPCODE_PHI)
            continue;

         va_count_constants(ctx, I, const_hist, pair_hist);
      }

      uint32_t const_amount = _mesa_hash_table_u64_num_entries(const_hist);
      const uint32_t pair_amount = pair_hist ? _mesa_hash_table_u64_num_entries(pair_hist) : 0;
      uint32_t max_amount =
         ctx->inputs->fau.promote_immediates
            ? MIN2(const_amount, pan_fau_available(ctx->info.fau))
            : 0;
      const bool by_frequency =
         ctx->inputs->fau.prefer_frequent_immediates ||
         (ctx->arch >= 15 && (pan_g2_isel() & BITFIELD_BIT(11))) ||
         (ctx->arch == 15 && (ctx->stage == MESA_SHADER_COMPUTE
                                 ? pan_g2_bda_push() & BITFIELD_BIT(7)
                                 : pan_g2_isel2() & BITFIELD_BIT(1)));
      uint32_t min_count_for_fau = UINT32_MAX;
      if (by_frequency && max_amount && max_amount == const_amount) {
         min_count_for_fau = 1;
      } else if (max_amount) {
         uint32_t *sorted = ralloc_array(ctx, uint32_t, const_amount);
         uint32_t idx = 0;
         hash_table_u64_foreach(const_hist, entry)
         {
            sorted[idx++] = (uintptr_t)entry.data;
         }

         util_qsort_r(sorted, const_amount, sizeof(uint32_t),
                      by_frequency ? compare_u32_desc : compare_u32, NULL);
         min_count_for_fau = sorted[max_amount - 1];
         ralloc_free(sorted);
      }

      if (rank_constants && ((max_amount && max_amount < const_amount) || pair_amount)) {
         struct hash_table_u64 *chosen = g2_choose_fau_constants(
            ctx, const_hist, pair_hist, const_amount + pair_amount,
            pair_hist ? pan_fau_available(ctx->info.fau) : max_amount);
         _mesa_hash_table_u64_destroy(const_hist);
         const_hist = chosen;
         min_count_for_fau = 1;
      }
      if (pair_hist)
         _mesa_hash_table_u64_destroy(pair_hist);

      /* FAU words left once every constant counted above has its own word.
       * Pairing constants into shared 64-bit slots may only use these, so it
       * never pushes a frequently used constant out of the FAU. */
      unsigned pair_budget =
         ctx->inputs->fau.promote_immediates &&
               pan_fau_available(ctx->info.fau) > const_amount
            ? pan_fau_available(ctx->info.fau) - const_amount
            : 0;

      /* PAN_G2_ISEL bit 2 needs every instruction lowered before the first repair */
      const bool share_fau = ctx->arch >= 15 && (pan_g2_isel() & 4);

      bi_foreach_instr_global_safe(ctx, I) {
         /* Phis become single moves so shouldn't be affected */
         if (I->op == BI_OPCODE_PHI)
            continue;

         va_lower_constants(ctx, I, const_hist, min_count_for_fau, &pair_budget);

         if (!share_fau) {
            bi_builder b = bi_init_builder(ctx, bi_before_instr(I));
            va_repair_fau(&b, I);
         }
      }

      if (share_fau) {
         va_share_fau(ctx);

         bi_foreach_instr_global_safe(ctx, I) {
            if (I->op == BI_OPCODE_PHI)
               continue;

            bi_builder b = bi_init_builder(ctx, bi_before_instr(I));
            va_repair_fau(&b, I);
         }
      }

      _mesa_hash_table_u64_destroy(const_hist);

      /* We need to clean up after constant lowering */
      if (likely(optimize)) {
         if (ctx->arch == 15 && (pan_g2_bda_push() & BITFIELD_BIT(4)))
            g2_shaddx_uniform_base(ctx);
         bi_opt_cse(ctx);
         bi_opt_dce(ctx, false);
      }

      bi_validate(ctx, "Valhall passes");
   }

   bi_foreach_block(ctx, block) {
      bi_lower_branch(ctx, block);
   }

   if (bifrost_debug & BIFROST_DBG_SHADERS && !skip_internal)
      bi_print_shader(ctx, stderr);

   /* Analyze before register allocation to avoid false dependencies. The
    * skip bit is a function of only the data flow graph and is invariant
    * under valid scheduling. Helpers are only defined for fragment
    * shaders, so this analysis is only required in fragment shaders.
    */
   if (ctx->stage == MESA_SHADER_FRAGMENT) {
      bi_opt_dce(ctx, false);
      bi_analyze_helper_requirements(ctx);
   }

   /* Fuse TEXC after analyzing helper requirements so the analysis
    * doesn't have to know about dual textures */
   if (likely(optimize)) {
      bi_opt_fuse_dual_texture(ctx);
   }

   /* Lower FAU after fusing dual texture, because fusing dual texture
    * creates new immediates that themselves may need lowering.
    */
   if (ctx->arch <= 8) {
      bi_lower_fau(ctx);
   }

   /* Lowering FAU can create redundant moves. Run CSE+DCE to clean up. */
   if (likely(optimize)) {
      bi_opt_cse(ctx);
      bi_opt_dce(ctx, false);
   }

   bi_validate(ctx, "Late lowering");
}

static void
g2_schedule(bi_context *ctx)
{
   bi_iterator_schedule(ctx);

   if (likely(!(bifrost_debug & BIFROST_DBG_NOPSCHED))) {
      bi_pressure_schedule(ctx);
      if (ctx->g2_latency & BITFIELD_BIT(2))
         bi_latency_schedule(ctx);
      if (ctx->arch == 15 && ctx->stage == MESA_SHADER_FRAGMENT &&
          ctx->nir->info.fs.uses_discard && !ctx->nir->info.internal &&
          !ctx->inputs->is_blend && (pan_g2_latency() & BITFIELD_BIT(27)))
         bi_opt_early_discard(ctx);
      bi_validate(ctx, "Pre-RA scheduling");
   }
}

/* Where the variants of a shader part ways. Most of them only differ in the register allocation, or
 * in that and the schedule before it, so each continues on a copy of what it has in common with one
 * before it. */
struct g2_stage {
   const nir_shader *nir;
   bool scheduled;
   unsigned mode; /* scheduled: sched_mode; otherwise what g2_translate() looks at */
   bi_context *ctx;

   /* What the translation writes to the shader info */
   struct pan_fau_layout fau;
   struct bifrost_shader_info bifrost;
};

/* What the variants of a shader share */
struct g2_shared {
   struct util_dynarray stages;
   struct bi_scratch scratch;
};

static bi_context *
g2_stage_resume(struct g2_shared *shared, const nir_shader *nir, bool scheduled,
                unsigned mode, struct pan_shader_info *pinfo)
{
   util_dynarray_foreach(&shared->stages, struct g2_stage, s) {
      if (s->nir == nir && s->scheduled == scheduled && s->mode == mode) {
         pinfo->fau = s->fau;
         pinfo->bifrost = s->bifrost;
         return bi_clone_context(s->ctx);
      }
   }
   return NULL;
}

/* Returns what to go on with instead of `ctx`. That is a copy as well: what is still in use is
 * next to each other in it, without all that the passes so far have left behind. */
static bi_context *
g2_stage_keep(struct g2_shared *shared, const nir_shader *nir, bool scheduled,
              unsigned mode, bi_context *ctx, const struct pan_shader_info *pinfo)
{
   const struct g2_stage s = {nir, scheduled, mode, bi_clone_context(ctx), pinfo->fau,
                              pinfo->bifrost};

   if (ralloc_parent(ctx->nir) == ctx)
      ralloc_steal(s.ctx, ctx->nir);
   ralloc_free(ctx);
   util_dynarray_append(&shared->stages, s);
   return bi_clone_context(s.ctx);
}

/* nir: the shader that goes away, or NULL for all */
static void
g2_stages_drop(struct g2_shared *shared, const nir_shader *nir)
{
   struct g2_stage *kept = util_dynarray_begin(&shared->stages);

   util_dynarray_foreach(&shared->stages, struct g2_stage, s) {
      if (!nir || s->nir == nir)
         ralloc_free(s->ctx);
      else
         *kept++ = *s;
   }
   shared->stages.size = (char *)kept - (char *)shared->stages.data;
}

static bi_context *
bi_compile_variant_nir(struct g2_shared *shared, nir_shader *nir,
                       const struct pan_compile_inputs *inputs,
                       struct util_dynarray *binary, struct pan_shader_info *pinfo,
                       struct pan_stats *stats, enum bi_idvs_mode idvs,
                       unsigned sched_mode, unsigned ssa_slack, unsigned lcra_cap,
                       unsigned reg_cap, unsigned max_spills_fills)
{
   bi_context *ctx = rzalloc(NULL, bi_context);
   ctx->scratch = &shared->scratch;
   bi_pool_init(&ctx->instrs, ctx->scratch);
   ralloc_set_destructor(ctx, bi_context_fini);
   ctx->g2_reg_cap = reg_cap;
   ctx->g2_sched_mode = sched_mode & 1;
   ctx->g2_latency = inputs->arch >= 15 ? pan_g2_latency() : 0;
   if (inputs->arch != 15 || nir->info.stage != MESA_SHADER_VERTEX || nir->info.internal ||
       (ctx->g2_latency & BITFIELD_BIT(2)) || (sched_mode & G2_LAT_NO_SCHED))
      ctx->g2_latency &= ~BITFIELD_BIT(17);
   if (nir->info.stage != MESA_SHADER_VERTEX)
      ctx->g2_latency &= ~(BITFIELD_BIT(2) | BITFIELD_BIT(4));
   if (sched_mode & G2_LAT_SHADER)
      ctx->g2_latency = (ctx->g2_latency & 0xff) | BITFIELD_BIT(0) | BITFIELD_BIT(2) |
                        (sched_mode & 0xff00);
   /* What is left out of PAN_G2_LATENCY after it spilled: first bit 4, then bit 2 as well */
   ctx->g2_lat_off = sched_mode & (G2_LAT_NO_HOIST | G2_LAT_NO_SCHED);
   const bool sink_again = ctx->g2_lat_off && (ctx->g2_latency & BITFIELD_BIT(4));
   if (ctx->g2_lat_off)
      ctx->g2_latency &= ~BITFIELD_BIT(4);
   if (ctx->g2_lat_off & G2_LAT_NO_SCHED)
      ctx->g2_latency &= ~BITFIELD_BIT(2);
   ctx->g2_ssa_slack = ssa_slack;
   ctx->g2_lcra_cap = lcra_cap;
   ctx->g2_max_spills_fills = max_spills_fills;
   struct bi_shader_info info = {
      .fau = &pinfo->fau,
      .bifrost = &pinfo->bifrost,
      .tls_size = pinfo->tls_size,
   };

   /* There may be another program in the dynarray, start at the end */
   unsigned offset = binary->size;

   ctx->inputs = inputs;
   ctx->nir = nir;
   ctx->stage = nir->info.stage;
   ctx->quirks = bifrost_get_quirks(inputs->arch, inputs->model);
   ctx->arch = inputs->arch; // TODO: remove duplication
   ctx->info = info;
   ctx->idvs = idvs;
   ctx->malloc_idvs = (ctx->arch >= 9) && !inputs->no_idvs;

   /* Flags that only matter later are left out */
   const unsigned mode = sched_mode & ~G2_LAT_TRIAL;
   const unsigned translate_mode =
      (ctx->g2_latency & (BITFIELD_BIT(1) | BITFIELD_BIT(4) | BITFIELD_BIT(18))) | sink_again;
   bi_context *same = g2_stage_resume(shared, nir, true, mode, pinfo);
   const bool scheduled = same;

   if (!same)
      same = g2_stage_resume(shared, nir, false, translate_mode, pinfo);
   if (same) {
      same->info = info;
      same->g2_sched_mode = ctx->g2_sched_mode;
      same->g2_lat_off = ctx->g2_lat_off;
      same->g2_reg_cap = reg_cap;
      same->g2_ssa_slack = ssa_slack;
      same->g2_lcra_cap = lcra_cap;
      same->g2_max_spills_fills = max_spills_fills;
      /* The schedule may have added to it */
      if (!scheduled)
         same->g2_latency = ctx->g2_latency;
      ralloc_free(ctx);
      ctx = same;
   } else {
      g2_translate(ctx, nir, offset == 0, sink_again);
      ctx = g2_stage_keep(shared, nir, false, translate_mode, ctx, pinfo);
   }

   if (!scheduled) {
      g2_schedule(ctx);
      if (!(sched_mode & G2_LAT_TRIAL))
         ctx = g2_stage_keep(shared, nir, true, mode, ctx, pinfo);
   }

   const bool optimize = !(bifrost_debug & BIFROST_DBG_NOOPT);
   const bool skip_internal =
      nir->info.internal && !(bifrost_debug & BIFROST_DBG_INTERNAL);

   if ((sched_mode & G2_LAT_TRIAL) && !ctx->g2_lat_used)
      return ctx;

   bi_register_allocate(ctx);
   if (ctx->g2_lcra_gave_up)
      return ctx;

   if (likely(optimize))
      bi_opt_post_ra(ctx);

   if (bifrost_debug & BIFROST_DBG_SHADERS && !skip_internal)
      bi_print_shader(ctx, stderr);

   bi_opt_control_flow(ctx);

   if (ctx->arch >= 9) {
      va_assign_slots(ctx);
      va_insert_flow_control_nops(ctx);
      va_merge_flow(ctx);

      if (ctx->arch >= 15 && debug_get_bool_option("PAN_G2_FLOW_CHECK", false)) {
         unsigned bad = va_g2_validate_flow(ctx);

         if (bad)
            fprintf(stderr, "FLOW_CHECK_FAIL %u\n", bad);
      }
      va_mark_last(ctx);
   } else {
      bi_schedule(ctx);
      bi_assign_scoreboard(ctx);

      /* Analyze after scheduling since we depend on instruction
       * order. Valhall calls as part of va_insert_flow_control_nops,
       * as the handling for clauses differs from instructions.
       */
      bi_analyze_helper_terminate(ctx);
      bi_mark_clauses_td(ctx);
   }

   if (bifrost_debug & BIFROST_DBG_SHADERS && !skip_internal)
      bi_print_shader(ctx, stderr);

   if (ctx->arch <= 8) {
      bi_pack_clauses(ctx, binary, offset);
   } else {
      bi_pack_valhall(ctx, binary);
   }

   if (bifrost_debug & BIFROST_DBG_SHADERS && !skip_internal) {
#ifdef WITH_PANFROST_DISASSEMBLE
      if (ctx->arch <= 8) {
         disassemble_bifrost(stderr, binary->data + offset,
                             binary->size - offset,
                             bifrost_debug & BIFROST_DBG_VERBOSE);
      } else {
         disassemble_valhall(stderr, binary->data + offset,
                             binary->size - offset,
                             bifrost_debug & BIFROST_DBG_VERBOSE);
      }
#endif

      if (ctx->constant_pool_size_B) {
         fprintf(stderr, "constant pool (%u bytes at offset %u):\n",
                 ctx->constant_pool_size_B, ctx->constant_pool_offset_B);
         u_hexdump_words(stderr,
                         (const uint8_t *)binary->data + offset + ctx->constant_pool_offset_B,
                         ctx->constant_pool_size_B);
      }

      fflush(stderr);
   }

   /* gather instruction statistics */
   if (ctx->arch >= 9) {
      stats->isa = PAN_STAT_VALHALL;
      va_gather_stats(ctx, binary->size - offset, &stats->valhall, GATHER_STATS_FULL);
   } else {
      stats->isa = PAN_STAT_BIFROST;
      bi_gather_stats(ctx, binary->size - offset, &stats->bifrost);
   }

   if (ctx->arch >= 13)
      va_gather_hsr_info(ctx, pinfo);

   /* update info struct */
   pan_shader_update_info(pinfo, ctx->nir, ctx->arch);

   if ((bifrost_debug & (BIFROST_DBG_SHADERDB|BIFROST_DBG_STATSFULL))
       && !skip_internal) {
      const char *prefix = bi_shader_stage_name(ctx);
      if (bifrost_debug & BIFROST_DBG_STATSFULL) {
         pan_stats_verbose(stderr, prefix, ctx, stats, pinfo);
      } else {
         pan_stats_fprintf(stderr, prefix, stats);
      }
   }

   return ctx;
}

/* Compile once more with another SSA spill slack and at most `cap` allocation rounds, and keep
 * whichever of the two has fewer spill and fill instructions. */
static bi_context *
g2_try_slack(struct g2_shared *shared, bi_context *ctx, nir_shader *nir,
             const struct pan_compile_inputs *inputs, struct util_dynarray *binary,
             struct pan_shader_info *info, struct pan_stats *stats, enum bi_idvs_mode idvs,
             unsigned offset, const struct pan_shader_info *info_before, unsigned slack,
             unsigned cap, bool reduce)
{
   const size_t size = ctx->g2_lcra_gave_up ? 0 : binary->size - offset;
   void *first = size ? malloc(size) : NULL;
   const unsigned mem = ctx->spills + ctx->fills;
   const unsigned max_mem = ctx->g2_lcra_gave_up ? UINT_MAX : mem - MIN2(mem, 1);

   if (size && !first)
      return ctx;

   if (size)
      memcpy(first, (const uint8_t *)binary->data + offset, size);
   struct pan_shader_info info_first = *info;

   *info = *info_before;
   binary->size = offset;
   unsigned mode = ctx->g2_lat_off;
   if (reduce) {
      mode |= ctx->g2_sched_mode;
      if (ctx->g2_lat_used)
         mode |= G2_LAT_SHADER | (ctx->g2_latency & 0xff00);
   }
   bi_context *other =
      bi_compile_variant_nir(shared, nir, inputs, binary, info, stats, idvs, mode, slack, cap,
                             ctx->g2_reg_cap, max_mem);

   bool keep = ctx->g2_lcra_gave_up ||
               (!other->g2_lcra_gave_up &&
                other->spills + other->fills < ctx->spills + ctx->fills);
   if (reduce) {
      assert(!ctx->g2_lcra_gave_up && idvs != BI_IDVS_VARYING);
      keep = keep && other->spill_cost < ctx->spill_cost &&
             other->spills <= ctx->spills && other->fills <= ctx->fills &&
             other->info.work_reg_count <= ctx->info.work_reg_count &&
             other->info.tls_size <= ctx->info.tls_size &&
             stats->valhall.instrs <= info_first.stats.valhall.instrs &&
             binary->size - offset <= size;
      if (getenv("PAN_G2_RA_STATS"))
         fprintf(stderr, "RA_RETRY keep=%u gave_up=%u spills=%u:%u cost=%" PRIu64
                         " step=%u tls=%u\n", keep, other->g2_lcra_gave_up,
                 ctx->spills, ctx->fills, (uint64_t)ctx->spill_cost,
                 ctx->info.work_reg_count, ctx->info.tls_size);
   }

   if (keep) {
      ralloc_free(ctx);
      ctx = other;
   } else {
      /* stats points into info */
      ralloc_free(other);
      *info = info_first;
      binary->size = offset;
      memcpy(util_dynarray_grow_bytes(binary, 1, size), first, size);
   }

   free(first);
   return ctx;
}

static bool
g2_compute_gcm_better(const struct valhall_stats *orig, const struct valhall_stats *alt)
{
   return alt->instrs < orig->instrs && alt->code_size <= orig->code_size &&
          alt->cycles <= orig->cycles && alt->ls <= orig->ls && alt->t <= orig->t &&
          (alt->ls < orig->ls || alt->t < orig->t);
}

/* Instructions an invocation executes on average, or the words it loads from and stores to the
 * stack, when every branch goes either way equally often and a loop runs ten times. */
static double
g2_path_sum(bi_context *ctx, bool tls)
{
   /* How often each of a block's two edges is taken, how often the block runs, and one more than
    * the last block of the loop it is the header of */
   struct {
      double edge[2], freq;
      unsigned end;
   } *b = calloc(ctx->num_blocks, sizeof(*b));
   bi_block **blocks = calloc(ctx->num_blocks, sizeof(*blocks));
   double cost = 0;

   if (!b || !blocks)
      goto out;

   bi_foreach_block(ctx, block) {
      blocks[block->index] = block;
      bi_foreach_successor(block, succ) {
         if (succ->index <= block->index)
            b[succ->index].end = MAX2(b[succ->index].end, block->index + 1);
      }
   }

   for (unsigned i = 0; i < ctx->num_blocks; ++i) {
      bi_block *block = blocks[i];

      /* Removed blocks leave gaps */
      if (!block)
         continue;

      double f = block == bi_start_block(&ctx->blocks) ? 1 : 0;

      bi_foreach_predecessor(block, pred) {
         for (unsigned k = 0; k < 2 && (*pred)->index < i; ++k) {
            if ((*pred)->successors[k] == block)
               f += b[(*pred)->index].edge[k];
         }
      }

      if (b[i].end)
         f *= 10;
      b[i].freq = f;

      bi_foreach_instr_in_block(block, I)
         cost += tls ? f * va_direct_tls_words(I) : I->op != BI_OPCODE_NOP ? f : 0;

      const unsigned nr_succ = !!block->successors[0] + !!block->successors[1];
      for (unsigned k = 0; k < 2; ++k)
         b[i].edge[k] = block->successors[k] ? f / nr_succ : 0;

      /* A loop is left as often as it is entered. Inner loops come first. */
      for (unsigned h = i + 1; h-- > 0;) {
         double left = 0;

         if (b[h].end != i + 1)
            continue;

         for (unsigned pass = 0; pass < 2 && (!pass || left > 0); ++pass) {
            for (unsigned e = 2 * h; e < 2 * (i + 1); ++e) {
               const bi_block *succ = blocks[e / 2] ? blocks[e / 2]->successors[e % 2] : NULL;
               double *edge = &b[e / 2].edge[e % 2];

               if (!succ || (succ->index >= h && succ->index <= i))
                  continue;
               if (pass)
                  *edge *= b[h].freq / 10 / left;
               else
                  left += *edge;
            }
         }
      }
   }

out:
   free(b);
   free(blocks);
   return cost;
}

static double
g2_path_cost(bi_context *ctx)
{
   return g2_path_sum(ctx, false);
}

/* 0 for a shader that does not spill */
static double
g2_tls_words(bi_context *ctx)
{
   return ctx->spills || ctx->fills ? g2_path_sum(ctx, true) : 0;
}

/* Whether to keep the variant that computes loop invariant values in front of the loop. What
 * counts is how much runs, so a few more instructions in total are fine. */
static bool
g2_loop_hoist_better(bi_context *orig_ctx, bi_context *alt_ctx,
                     const struct valhall_stats *orig, const struct valhall_stats *alt)
{
   const unsigned slack = MAX2(8, orig->instrs * 3 / 100);

   return alt->instrs <= orig->instrs + slack && alt->ls <= orig->ls && alt->t <= orig->t &&
          g2_path_cost(alt_ctx) < g2_path_cost(orig_ctx);
}

/* Several times the longest shader of the games so far; the ones that come from a mesh shader
 * are. */
static bool
g2_very_long(bi_context *ctx)
{
   unsigned count = 0;

   bi_foreach_instr_global(ctx, I)
      ++count;

   return count > 20000;
}

/* gcm_nir: the same shader with value numbering turned on in global code
 * motion, or NULL. Merging equal values from sibling blocks makes them live across more of the
 * shader, which on some shaders costs a register step or new spills. reg_cap: 0, or the most
 * registers the shader may have. Returns g2_tls_words(). wide: NULL, or where to put the
 * register demand of a shader that is sure to be better off with more registers; then nothing
 * is kept and the return value is minus what the first variant moves, or -1. */
static double
g2_compile_variant(struct g2_shared *shared, nir_shader *nir, nir_shader *gcm_nir,
                   bool loop_hoist, const struct pan_compile_inputs *inputs,
                   struct util_dynarray *binary, struct pan_shader_info *info,
                   enum bi_idvs_mode idvs, unsigned reg_cap, unsigned *wide)
{
   unsigned offset = binary->size;

   /* If there is no position shader (gl_Position is not written), then
    * there is no need to build a varying shader either. This case is hit
    * for transform feedback only vertex shaders which only make sense with
    * rasterizer discard.
    */
   if ((offset == 0) && (idvs == BI_IDVS_VARYING))
      return 0;

   /* Software invariant: Only a secondary shader can appear at a nonzero
    * offset, to keep the ABI simple. */
   assert((offset == 0) ^ (idvs == BI_IDVS_VARYING));

   struct pan_stats *stats =
      idvs == BI_IDVS_VARYING ? &info->stats_idvs_varying : &info->stats;

   struct pan_shader_info info_before = *info;
   const unsigned slack = g2_ssa_slack();
   bi_context *ctx =
      bi_compile_variant_nir(shared, nir, inputs, binary, info, stats, idvs, 0, slack,
                             slack ? 4 : 0, reg_cap, UINT_MAX);

   /* Loads sent together need their registers together. A spill costs the round trips the
    * schedule saves, so then compile without it. */
   while ((ctx->g2_latency & (BITFIELD_BIT(2) | BITFIELD_BIT(4))) &&
          (ctx->g2_lcra_gave_up || ctx->spills || ctx->fills)) {
      const unsigned lat_off = (ctx->g2_latency & BITFIELD_BIT(4)) &&
                                     (ctx->g2_latency & BITFIELD_BIT(2))
                                  ? G2_LAT_NO_HOIST
                                  : G2_LAT_NO_HOIST | G2_LAT_NO_SCHED;

      ralloc_free(ctx);
      *info = info_before;
      binary->size = offset;
      ctx = bi_compile_variant_nir(shared, nir, inputs, binary, info, stats, idvs, lat_off,
                                   slack, slack ? 4 : 0, reg_cap, UINT_MAX);
   }

   /* What the variants below find for 64 registers would be thrown away. Beyond the upper bound
    * even 96 may not save a quarter of the spills, and that needs the numbers of both. */
   if (wide && (ctx->spills || ctx->fills || ctx->g2_lcra_gave_up) &&
       ctx->g2_demand > BI_MAX_REGS + 8 && ctx->g2_demand <= 160) {
      const double words = ctx->g2_lcra_gave_up ? 0 : g2_tls_words(ctx);

      *wide = ctx->g2_demand;
      ralloc_free(ctx);
      *info = info_before;
      binary->size = offset;
      return -MAX2(words, 1);
   }

   /* One pass over a shader this long takes seconds, and whatever it draws is missing until it
    * is compiled: take the first variant that fits, the others are a few percent better. */
   const bool retry = ctx->arch < 15 || !g2_very_long(ctx);

   /* A few registers more for the allocator to lose to fragmentation are usually much
    * cheaper than letting it spill: what it spills is filled before every use, and each
    * round rebuilds the interference graph. Step up until it (almost) fits at once. Where
    * it only had to spill a little more than the cap allows, the plain way can still be the
    * better one, so that is a candidate too. */
   if (ctx->g2_lcra_gave_up && ctx->arch >= 15 && pan_g2_spill()) {
      /* The slack only does something where the shader spills in SSA form */
      const bool slack_matters =
         ctx->g2_demand > (reg_cap ? reg_cap : BI_MAX_REGS) || (bifrost_debug & BIFROST_DBG_SPILL);

      for (unsigned more = 4; more <= 28 && slack_matters; more += 4) {
         ctx = g2_try_slack(shared, ctx, nir, inputs, binary, info, stats, idvs, offset,
                            &info_before, slack + more, 4, false);
         if (!ctx->g2_lcra_gave_up && (ctx->g2_lcra_iters <= 1 || !retry))
            break;
      }
      if (retry || ctx->g2_lcra_gave_up)
         ctx = g2_try_slack(shared, ctx, nir, inputs, binary, info, stats, idvs, offset,
                            &info_before, 0, 24, false);
   }
   if (ctx->g2_lcra_gave_up) {
      const unsigned lat_off = ctx->g2_lat_off;

      ralloc_free(ctx);
      *info = info_before;
      binary->size = offset;
      ctx = bi_compile_variant_nir(shared, nir, inputs, binary, info, stats, idvs, lat_off, 0, 0,
                                   reg_cap, UINT_MAX);
   }

   /* No higher register step, no more spill and fill instructions, no more TLS. */
   if (retry && gcm_nir && ctx->stage == MESA_SHADER_FRAGMENT && !ctx->g2_lcra_gave_up) {
      const size_t end = binary->size;
      void *first = malloc(end - offset);
      bool keep = false;

      if (first) {
         memcpy(first, (const uint8_t *)binary->data + offset, end - offset);
         struct pan_shader_info info_first = *info;
         struct pan_stats stats_first = *stats;
         *info = info_before;
         binary->size = offset;
         bi_context *other =
            bi_compile_variant_nir(shared, gcm_nir, inputs, binary, info, stats, idvs,
                                   ctx->g2_sched_mode, ctx->g2_ssa_slack,
                                   ctx->g2_ssa_slack ? 4 : 0, reg_cap,
                                   ctx->spills + ctx->fills);
         keep = !other->g2_lcra_gave_up &&
                other->spills + other->fills <= ctx->spills + ctx->fills &&
                other->info.work_reg_count <= ctx->info.work_reg_count &&
                other->info.tls_size <= ctx->info.tls_size &&
                /* A value two arms of a switch need is computed for the other arms too */
                (!(pan_g2_isel2() & BITFIELD_BIT(2)) ||
                 g2_path_cost(other) <= g2_path_cost(ctx)) &&
                /* Folding can shrink both variants into the same padded size.
                 * Only use static instruction counts as a tie-breaker for
                 * loop-free programs: GCM can increase work per iteration.
                 */
                ((binary->size - offset) * 20 <= (end - offset) * 19 ||
                 ((ctx->g2_folded_imm || other->g2_folded_imm) &&
                  !ctx->loop_count && !other->loop_count &&
                  stats->valhall.instrs < stats_first.valhall.instrs &&
                  stats->valhall.cycles <= stats_first.valhall.cycles &&
                  stats->valhall.ls <= stats_first.valhall.ls &&
                  stats->valhall.t <= stats_first.valhall.t &&
                  binary->size <= end));
         if (keep) {
            ralloc_free(ctx);
            ctx = other;
            nir = gcm_nir;
         } else {
            ralloc_free(other);
            *info = info_first;
            *stats = stats_first;
            binary->size = offset;
            memcpy(util_dynarray_grow_bytes(binary, 1, end - offset), first, end - offset);
         }
         free(first);
      }
   }

   /* PAN_G2_ISEL2 bits 11 and 12: with what one side of a branch needs computed there. The
    * sources then live longer, so only when it costs no register step and no spill. */
   nir_shader *sunk = NULL;
   if (retry && ctx->arch == 15 && !inputs->is_blend && !nir->info.internal &&
       !ctx->g2_lcra_gave_up && ctx->num_blocks > 1 &&
       (pan_g2_isel2() & BITFIELD_BIT(mesa_shader_stage_is_compute(ctx->stage) ? 12 : 11))) {
      bool moved = false;

      sunk = nir_shader_clone(NULL, nir);
      NIR_PASS(moved, sunk, g2_sink_conditional);

      const size_t end = binary->size;
      void *first = moved ? malloc(end - offset) : NULL;
      bool keep = false;

      if (first) {
         memcpy(first, (const uint8_t *)binary->data + offset, end - offset);
         struct pan_shader_info info_first = *info;
         struct pan_stats stats_first = *stats;
         *info = info_before;
         binary->size = offset;
         bi_context *other =
            bi_compile_variant_nir(shared, sunk, inputs, binary, info, stats, idvs,
                                   ctx->g2_sched_mode | ctx->g2_lat_off, ctx->g2_ssa_slack,
                                   ctx->g2_ssa_slack ? 4 : 0, reg_cap,
                                   ctx->spills + ctx->fills);
         keep = !other->g2_lcra_gave_up &&
                other->spills + other->fills <= ctx->spills + ctx->fills &&
                other->spill_cost <= ctx->spill_cost &&
                other->info.work_reg_count <= ctx->info.work_reg_count &&
                other->info.tls_size <= ctx->info.tls_size &&
                g2_path_cost(other) < g2_path_cost(ctx);
         if (keep) {
            ralloc_free(ctx);
            ctx = other;
            nir = sunk;
         } else {
            ralloc_free(other);
            *info = info_first;
            *stats = stats_first;
            binary->size = offset;
            memcpy(util_dynarray_grow_bytes(binary, 1, end - offset), first, end - offset);
         }
         free(first);
      }
      if (!keep) {
         g2_stages_drop(shared, sunk);
         ralloc_free(sunk);
         sunk = NULL;
      }
   }

   /* A shader that spills is compiled a second time with the other pre-RA schedules as
    * candidates, and the one with fewer spill and fill instructions is kept. Which schedule
    * wins is decided block by block on an estimate, and a lower estimate does not always give
    * fewer spills, so both are compiled rather than trusting the estimate. */
   /* Each register allocation round rebuilds the interference graph, so a shader that
    * needed many spill rounds takes seconds to compile, and the game skips its draws
    * meanwhile. Only retry the ones that were quick. */
   if (retry && ctx->arch >= 9 && (ctx->spills || ctx->fills) && ctx->g2_lcra_iters <= 64 &&
       g2_resched_enabled()) {
      const size_t end = binary->size;
      void *first = malloc(end - offset);
      if (first) {
         memcpy(first, (const uint8_t *)binary->data + offset, end - offset);
         struct pan_shader_info info_first = *info;
         *info = info_before;
         binary->size = offset;
         bi_context *other =
            bi_compile_variant_nir(shared, nir, inputs, binary, info, stats, idvs,
                                   1 | ctx->g2_lat_off,
                                   ctx->g2_ssa_slack, ctx->g2_ssa_slack ? 4 : 0, reg_cap,
                                   ctx->spills + ctx->fills);
         /* stats points into info */
         const struct valhall_stats *was =
            idvs == BI_IDVS_VARYING ? &info_first.stats_idvs_varying.valhall
                                    : &info_first.stats.valhall;
         const unsigned mem = ctx->spills + ctx->fills;
         const unsigned other_mem = other->spills + other->fills;
         /* PAN_G2_BDA_PUSH bit 14: with as many of them, the shorter program */
         const bool shorter =
            ctx->arch == 15 && (pan_g2_bda_push() & BITFIELD_BIT(14)) && other_mem == mem &&
            other->spill_cost <= ctx->spill_cost &&
            other->info.work_reg_count <= ctx->info.work_reg_count &&
            other->info.tls_size <= ctx->info.tls_size &&
            stats->valhall.instrs < was->instrs && stats->valhall.cycles <= was->cycles &&
            stats->valhall.ls <= was->ls && stats->valhall.t <= was->t && binary->size <= end;
         if (!other->g2_lcra_gave_up && (other_mem < mem || shorter)) {
            ralloc_free(ctx);
            ctx = other;
         } else {
            ralloc_free(other);
            *info = info_first;
            binary->size = offset;
            memcpy(util_dynarray_grow_bytes(binary, 1, end - offset), first, end - offset);
         }
         free(first);
      }
   }

   const unsigned tight = retry && !reg_cap ? pan_g2_ra_tight() : 0;
   /* The other pre-RA schedule sometimes needs one register step less (and sometimes one
    * more): compile both and keep the one with fewer registers. */
   if (tight && ctx->arch >= 15 && ctx->stage == MESA_SHADER_FRAGMENT &&
       !inputs->is_blend && ctx->info.work_reg_count > 32 && !ctx->g2_sched_mode &&
       !ctx->g2_lcra_gave_up) {
      const size_t end = binary->size;
      void *first = malloc(end - offset);
      if (first) {
         memcpy(first, (const uint8_t *)binary->data + offset, end - offset);
         struct pan_shader_info info_first = *info;
         *info = info_before;
         binary->size = offset;
         bi_context *other =
            bi_compile_variant_nir(shared, nir, inputs, binary, info, stats, idvs,
                                   1 | ctx->g2_lat_off,
                                   ctx->g2_ssa_slack, ctx->g2_ssa_slack ? 4 : 0, reg_cap,
                                   ctx->spills + ctx->fills);
         if (!other->g2_lcra_gave_up &&
             other->info.work_reg_count < ctx->info.work_reg_count &&
             other->spills + other->fills <= ctx->spills + ctx->fills) {
            ralloc_free(ctx);
            ctx = other;
         } else {
            ralloc_free(other);
            *info = info_first;
            binary->size = offset;
            memcpy(util_dynarray_grow_bytes(binary, 1, end - offset), first, end - offset);
         }
         free(first);
      }
   }

   if (tight && ctx->arch >= 15 && ctx->stage == MESA_SHADER_FRAGMENT &&
       !inputs->is_blend && ctx->info.work_reg_count > 32) {
      const unsigned cap = ctx->info.work_reg_count > 48 ? 48 : 32;
      if (ctx->g2_demand > cap && ctx->g2_demand <= cap + tight) {
         const size_t end = binary->size;
         void *first = malloc(end - offset);
         if (first) {
            memcpy(first, (const uint8_t *)binary->data + offset, end - offset);
            struct pan_shader_info info_first = *info;
            *info = info_before;
            binary->size = offset;
            bi_context *capped =
               bi_compile_variant_nir(shared, nir, inputs, binary, info, stats, idvs,
                                      ctx->g2_sched_mode, ctx->g2_ssa_slack + 4, 4, cap,
                                      4 * tight);
            if (!capped->g2_lcra_gave_up && capped->info.work_reg_count <= cap &&
                capped->spills + capped->fills <= 4 * tight) {
               ralloc_free(ctx);
               ctx = capped;
            } else {
               ralloc_free(capped);
               *info = info_first;
               binary->size = offset;
               memcpy(util_dynarray_grow_bytes(binary, 1, end - offset), first, end - offset);
            }
            free(first);
         }
      }
   }

   /* PAN_G2_LATENCY bits 5 and 6: texture and memory reads that do not depend on each other go
    * out together. Kept when it costs no spill and no higher register step. */
   if (retry && ctx->arch >= 15 && !inputs->is_blend && !ctx->g2_lcra_gave_up &&
       ctx->g2_lat_candidate &&
       ((mesa_shader_stage_is_compute(ctx->stage) && (pan_g2_latency() & BITFIELD_BIT(5))) ||
        (ctx->stage == MESA_SHADER_FRAGMENT && (pan_g2_latency() & BITFIELD_BIT(6))))) {
      const unsigned regs = ctx->info.work_reg_count;
      const unsigned step = regs <= 32 ? 32 : regs <= 48 ? 48 : MAX2(regs, BI_MAX_REGS);
      const size_t end = binary->size;
      void *first = malloc(end - offset);

      if (first) {
         memcpy(first, (const uint8_t *)binary->data + offset, end - offset);
         struct pan_shader_info info_first = *info;
         struct pan_stats stats_first = *stats;
         bool keep = false;

         /* What the allocator loses to fragmentation can take the second try */
         for (unsigned spare = 4; spare <= 10 && !keep; spare += 6) {
            *info = info_before;
            binary->size = offset;
            bi_context *other =
               bi_compile_variant_nir(shared, nir, inputs, binary, info, stats, idvs,
                                      ctx->g2_sched_mode | G2_LAT_SHADER | G2_LAT_TRIAL |
                                         ((step - spare) << 8),
                                      ctx->g2_ssa_slack, ctx->g2_ssa_slack ? 4 : 0,
                                      ctx->g2_reg_cap, ctx->spills + ctx->fills);
            keep = other->g2_lat_used && !other->g2_lcra_gave_up && other->info.work_reg_count <= step &&
                   other->spills + other->fills <= ctx->spills + ctx->fills &&
                   /* PAN_G2_LATENCY bit 29: not when it only fits with most of its vectors moved
                    * into place one register at a time */
                   (!(pan_g2_latency() & BITFIELD_BIT(29)) || !other->g2_ra_plain ||
                    ctx->g2_ra_plain);
            if (keep) {
               ralloc_free(ctx);
               ctx = other;
            } else {
               const bool retry = other->g2_lat_used && other->g2_lat_limit_matters;
               ralloc_free(other);
               if (!retry)
                  break;
            }
         }
         if (!keep) {
            *info = info_first;
            *stats = stats_first;
            binary->size = offset;
            memcpy(util_dynarray_grow_bytes(binary, 1, end - offset), first, end - offset);
         }
         free(first);
      }
   }

   if (retry && ctx->arch == 15 && ctx->stage == MESA_SHADER_COMPUTE &&
       ctx->g2_ssa_slack && ctx->g2_demand > (reg_cap ? reg_cap : BI_MAX_REGS) &&
       ctx->g2_lcra_iters <= 1 && ctx->spills && ctx->fills &&
       (pan_g2_spill() & 2))
      ctx = g2_try_slack(shared, ctx, nir, inputs, binary, info, stats, idvs, offset,
                         &info_before, 0, 1, true);

   if (retry && gcm_nir && ctx->stage == MESA_SHADER_COMPUTE && !ctx->g2_lcra_gave_up &&
       !ctx->spills && !ctx->fills) {
      assert(offset == 0 && idvs == BI_IDVS_NONE);
      struct pan_shader_info orig = *info;
      struct util_dynarray alt;
      util_dynarray_init(&alt, NULL);
      *info = info_before;
      unsigned mode = ctx->g2_sched_mode | ctx->g2_lat_off;
      if (ctx->g2_lat_used)
         mode |= G2_LAT_SHADER | (ctx->g2_latency & 0xff00);

      bi_context *other =
         bi_compile_variant_nir(shared, gcm_nir, inputs, &alt, info, stats, idvs, mode,
                                ctx->g2_ssa_slack, 1, 0, 0);
      if (!other->g2_lcra_gave_up && !other->spills && !other->fills &&
          other->info.work_reg_count <= ctx->info.work_reg_count &&
          other->info.tls_size <= ctx->info.tls_size &&
          (loop_hoist ? g2_loop_hoist_better(ctx, other, &orig.stats.valhall, &stats->valhall)
                      : alt.size <= binary->size &&
                           g2_compute_gcm_better(&orig.stats.valhall, &stats->valhall))) {
         ralloc_free(ctx);
         ctx = other;
         nir = gcm_nir;
         binary->size = 0;
         memcpy(util_dynarray_grow_bytes(binary, 1, alt.size), alt.data, alt.size);
      } else {
         ralloc_free(other);
         *info = orig;
      }
      util_dynarray_fini(&alt);
   }

   /* A register is preloaded <==> it is live before the first block */
   bi_block *first_block = list_first_entry(&ctx->blocks, bi_block, link);
   uint64_t preload = (uint64_t)first_block->reg_live_in;

   /* If multisampling is used with a blend shader, the blend shader needs
    * to access the sample coverage mask in r60 and the sample ID in r61.
    * Blend shaders run in the same context as fragment shaders, so if a
    * blend shader could run, we need to preload these registers
    * conservatively. There is believed to be little cost to doing so, so
    * do so always to avoid variants of the preload descriptor.
    *
    * We only do this on Valhall, as Bifrost has to update the RSD for
    * multisampling w/ blend shader anyway, so this is handled in the
    * driver. We could unify the paths if the cost is acceptable.
    */
   if (nir->info.stage == MESA_SHADER_FRAGMENT && ctx->arch >= 9)
      preload |= BITFIELD64_BIT(bi_preload_reg(BI_PRELOAD_CUMULATIVE_COVERAGE, ctx->arch)) |
                 BITFIELD64_BIT(bi_preload_reg(BI_PRELOAD_RASTERIZER_COVERAGE, ctx->arch));

   if (ctx->arch == 15) {
      if (ctx->inputs->is_blend)
         preload = 0;
      preload = va_v15_preload_mask(ctx->stage, preload);
   }

   info->ubo_mask |= ctx->ubo_mask;
   info->tls_size = MAX2(info->tls_size, ctx->info.tls_size);
   info->has_shader_clk_instr = ctx->info.has_ld_gclk_instr;

   if (idvs == BI_IDVS_VARYING) {
      info->vs.secondary_enable = (binary->size > offset);
      info->vs.secondary_offset = offset;
      info->vs.secondary_preload = preload;
      info->vs.secondary_work_reg_count = ctx->info.work_reg_count;
   } else {
      info->preload = preload;
      info->work_reg_count = ctx->info.work_reg_count;

      if (idvs == BI_IDVS_ALL) {
         /* Varying shader is only enabled if we can have any kind of varying
          * written (that mean not position, or an extended FIFO attribute) */
         info->vs.secondary_enable =
            (nir->info.outputs_written &
             ~(VARYING_BIT_POS | VALHAL_EX_FIFO_VARYING_BITS)) != 0;
      }
   }

   if ((idvs == BI_IDVS_POSITION || idvs == BI_IDVS_ALL) &&
       !nir->info.internal &&
       nir->info.outputs_written & VARYING_BIT_PSIZ) {
      /* Find the psiz write */
      bi_instr *write = NULL;

      bi_foreach_instr_global(ctx, I) {
         if (I->is_psiz_write) {
            write = I;
            break;
         }
      }

      assert(write != NULL);

      /* NOP it out, preserving its flow control. TODO: maybe DCE */
      if (write->flow) {
         bi_builder b = bi_init_builder(ctx, bi_before_instr(write));
         bi_instr *nop = bi_nop(&b);
         nop->flow = write->flow;
      }

      bi_remove_instruction(write);

      info->vs.no_psiz_offset = binary->size;
      bi_pack_valhall(ctx, binary);
   }

   const double words = g2_tls_words(ctx);

   if (words && getenv("PAN_G2_RA_STATS"))
      fprintf(stderr, "TLS_PATH stage=%u regs=%u words=%.1f of %.1f instrs\n", nir->info.stage,
              ctx->info.work_reg_count, words, g2_path_cost(ctx));
   ralloc_free(ctx);
   if (sunk)
      g2_stages_drop(shared, sunk);
   ralloc_free(sunk);
   return words;
}

/* Fragment shaders, and with PAN_G2_SPILL bit 17 compute shaders whose workgroups leave room for
 * others on a core with 96 registers per thread */
static bool
g2_may_have_wide_regs(const nir_shader *nir)
{
   const uint16_t *size = nir->info.workgroup_size;

   return nir->info.stage == MESA_SHADER_FRAGMENT ||
          (nir->info.stage == MESA_SHADER_COMPUTE && (pan_g2_spill() & BITFIELD_BIT(17)) &&
           !nir->info.workgroup_size_variable && size[0] * size[1] * size[2] <= 256);
}

/* PAN_G2_MAX_REGS: a shader that spills is compiled again with 80 and 96 registers.
 * With more of them fewer threads fit in a core, so each step up has to be worth it. */
static void
g2_compile_steps(struct g2_shared *shared, nir_shader *nir, nir_shader *gcm_nir,
                 bool loop_hoist, const struct pan_compile_inputs *inputs,
                 struct util_dynarray *binary, struct pan_shader_info *info,
                 enum bi_idvs_mode idvs)
{
   const unsigned offset = binary->size;
   const struct pan_shader_info info_before = *info;
   const bool steps = inputs->arch == 15 && g2_may_have_wide_regs(nir) &&
                      !nir->info.internal && !inputs->is_blend && pan_g2_max_regs() > BI_MAX_REGS;
   unsigned demand = 0, regs = 80;
   double words = g2_compile_variant(shared, nir, gcm_nir, loop_hoist, inputs, binary, info, idvs,
                                     0, steps && !pan_g2_high_regs_first() ? &demand : NULL);
   double all = fabs(words);

   if (words < 0) {
      /* A demand well beyond 80 never fitted in 80 */
      if (demand > 88 && pan_g2_max_regs() >= 96)
         regs = 96;
      words = g2_compile_variant(shared, nir, gcm_nir, loop_hoist, inputs, binary, info, idvs, regs,
                                 NULL);
      all = MAX2(all, words);
      if (getenv("PAN_G2_RA_STATS"))
         fprintf(stderr, "REGS_STEP demand=%u first=%u declared=%u words=%.1f of %.1f\n", demand,
                 regs, info->work_reg_count, words, all);
      regs += 16;
   }

   if (!steps || !words)
      return;

   const double least = all * pan_g2_regs_gain() / 100;

   for (; regs <= pan_g2_max_regs() && words && words >= least; regs += 16) {
      const size_t size = binary->size - offset;
      void *first = malloc(size);
      if (!first)
         return;

      memcpy(first, (const uint8_t *)binary->data + offset, size);
      const struct pan_shader_info info_first = *info;

      *info = info_before;
      binary->size = offset;
      const double left =
         g2_compile_variant(shared, nir, gcm_nir, loop_hoist, inputs, binary, info, idvs, regs,
                            NULL);
      const bool keep = pan_g2_high_regs_first() || (left < words && words - left >= least);

      if (getenv("PAN_G2_RA_STATS"))
         fprintf(stderr, "REGS_STEP regs=%u declared=%u words=%.1f:%.1f of %.1f keep=%u\n", regs,
                 info->work_reg_count, words, left, all, keep);

      if (keep) {
         words = left;
      } else {
         *info = info_first;
         binary->size = offset;
         memcpy(util_dynarray_grow_bytes(binary, 1, size), first, size);
      }
      free(first);
   }
}

void
bi_compile_variant_gcm(nir_shader *nir, nir_shader *gcm_nir, bool loop_hoist,
                       const struct pan_compile_inputs *inputs,
                       struct util_dynarray *binary, struct pan_shader_info *info,
                       enum bi_idvs_mode idvs)
{
   struct g2_shared shared = {.stages = UTIL_DYNARRAY_INIT};

   g2_compile_steps(&shared, nir, gcm_nir, loop_hoist, inputs, binary, info, idvs);
   g2_stages_drop(&shared, NULL);
   util_dynarray_fini(&shared.stages);
   bi_scratch_fini(&shared.scratch);
}

void
bi_compile_variant(nir_shader *nir,
                   const struct pan_compile_inputs *inputs,
                   struct util_dynarray *binary, struct pan_shader_info *info,
                   enum bi_idvs_mode idvs)
{
   bi_compile_variant_gcm(nir, NULL, false, inputs, binary, info, idvs);
}

/* Find all predecessors of b that are dominated by b. */
static void
find_all_dominated_predecessors(const bi_context *ctx, bi_block *b,
                                BITSET_WORD *out, BITSET_WORD *dominators)
{
   assert(out);
   assert(b);
   assert(dominators);

   BITSET_CLEAR_COUNT(out, 0, ctx->num_blocks);

   /* Walk the predecessor edges backwards from b, only through blocks b
    * dominates. This is the fixed point of "a dominated block with a successor
    * that is b or already in the set", which used to be found by sweeping all
    * blocks |blocks|-1 times: O(|blocks|^2) per loop header, seconds for a
    * spilling shader with a few hundred blocks. Each block enters the stack at
    * most once after b, so |blocks|+1 entries are enough.
    */
   bi_block **stack = malloc((ctx->num_blocks + 1) * sizeof(*stack));
   if (!stack)
      return;
   unsigned n = 0;
   stack[n++] = b;
   while (n) {
      bi_block *s = stack[--n];
      bi_foreach_predecessor(s, p) {
         bi_block *pred = *p;
         if (BITSET_TEST(dominators, pred->index) &&
             !BITSET_TEST(out, pred->index)) {
            BITSET_SET(out, pred->index);
            stack[n++] = pred;
         }
      }
   }
   free(stack);
}

void
bi_find_loop_blocks(const bi_context *ctx, bi_block *header, BITSET_WORD *out)
{
   BITSET_WORD *dominators = BITSET_RZALLOC(NULL, ctx->num_blocks);
   bi_foreach_block(ctx, b) {
      if (bi_block_dominates(header, b)) {
         BITSET_SET(dominators, b->index);
      }
   }

   find_all_dominated_predecessors(ctx, header, out, dominators);

   /* The header is not a predecessor of itself, so add it separately. */
   BITSET_SET(out, header->index);

   ralloc_free(dominators);
}

static void
pan_stats_verbose(FILE *f, const char *prefix, bi_context *ctx, const struct pan_stats *stats,
                  const struct pan_shader_info *info)
{
   pan_stats_verbose_prologue(f, prefix, ctx->inputs->arch,
                              ctx->inputs->model);

   switch (stats->isa) {
   case PAN_STAT_VALHALL: {
      unsigned code_size = stats->valhall.code_size;
      struct valhall_stats min_stats = { 0 };
      struct valhall_stats max_stats = { 0 };
      va_gather_stats(ctx, code_size, &min_stats, GATHER_STATS_MIN);
      va_gather_stats(ctx, code_size, &max_stats, GATHER_STATS_MAX);

      pan_valhall_stats_verbose(f, &stats->valhall, &min_stats, &max_stats,
                                ctx->info.tls_size);
      break;
   }
   case PAN_STAT_BIFROST:
      pan_bifrost_stats_verbose(f, &stats->bifrost, ctx->info.tls_size);
      break;
   default:
      pan_stats_fprintf(f, prefix, stats);
      break;
   }

   pan_stats_verbose_epilogue(f, info);
}
