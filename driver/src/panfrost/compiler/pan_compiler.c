/*
 * Copyright (C) 2025 Collabora, Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "pan_compiler.h"
#include "util/u_debug.h"
#include "util/hash_table.h"
#include "nir_xfb_info.h"
#include "pan_nir.h"

#include "bifrost/bi_debug.h"
#include "bifrost/bifrost_compile.h"
#include "bifrost/bifrost/disassemble.h"
#include "bifrost/valhall/disassemble.h"
#include "midgard/disassemble.h"
#include "midgard/midgard_compile.h"
#include "midgard/midgard_quirks.h"
#include "kraid/kraid.h"

#include "panfrost/model/pan_model.h"

bool
pan_will_dump_shaders(unsigned arch)
{
   if (arch >= 6)
      return bifrost_will_dump_shaders();
   else
      return midgard_will_dump_shaders();
}

bool
pan_want_debug_info(unsigned arch)
{
   if (arch >= 6)
      return bifrost_want_debug_info();
   else
      return false;
}

#ifdef WITH_PANFROST_RUST
#define USE_KRAID_CS (1ull << 0)
#define USE_KRAID_FS (1ull << 1)
#define USE_KRAID_VS (1ull << 2)
#define USE_KRAID_INTERNAL (1ull << 3)
#define USE_KRAID_ALL 0xf

static const struct debug_named_value pan_use_kraid_flags[] = {
   { "cs", USE_KRAID_CS, "Use Kraid for compute shaders" },
   { "fs", USE_KRAID_FS, "Use Kraid for fragment shaders" },
   { "vs", USE_KRAID_VS, "Use Kraid for vertex shaders" },
   { "internal", USE_KRAID_INTERNAL, "Use Kraid for internal shaders" },
   { "all", USE_KRAID_ALL, "Use Kraid for all shader stages" },
   DEBUG_NAMED_VALUE_END,
};

DEBUG_GET_ONCE_FLAGS_OPTION(use_kraid, "PAN_USE_KRAID",
                            pan_use_kraid_flags, 0)
#endif

bool
pan_use_kraid(unsigned arch, mesa_shader_stage stage, bool internal)
{
#ifdef WITH_PANFROST_RUST
   if (arch < 9)
      return false;

   uint64_t use_kraid = debug_get_option_use_kraid();
   if (internal && !(use_kraid & USE_KRAID_INTERNAL))
      return false;

   switch (stage) {
   case MESA_SHADER_VERTEX:
      return use_kraid & USE_KRAID_VS;
   case MESA_SHADER_FRAGMENT:
      return use_kraid & USE_KRAID_FS;
   case MESA_SHADER_COMPUTE:
   case MESA_SHADER_KERNEL:
      return use_kraid & USE_KRAID_CS;
   default:
      return false;
   }
#else
   return false;
#endif
}

/**
 * Returns a set of flags which may affect the output of the compiler, used
 * to invalidate caches.  This should be passed into disk_cache_create()
 * and may also be used with Vulkan pipeline caches or other shader caches
 * to ensure environment variables are taken into account, even when shaders
 * are pulled from the cache.
 */
uint32_t
pan_get_compiler_flags(unsigned arch)
{
   if (arch >= 6) {
#ifdef WITH_PANFROST_RUST
      const uint32_t use_kraid = debug_get_option_use_kraid();
      const uint32_t kraid_flags = kraid_get_compiler_flags();
#else
      const uint32_t use_kraid = 0, kraid_flags = 0;
#endif
      const uint32_t bi_flags = bifrost_get_compiler_flags();

      assert(bi_flags <= (1ull << 18));
      assert(use_kraid <= (1ull << 4));
      assert(kraid_flags <= (1ull << 10));

      return bi_flags | (use_kraid << 18) | (kraid_flags << 22);
   } else {
      return midgard_get_compiler_flags();
   }
}

DEBUG_GET_ONCE_NUM_OPTION(g2_bda_push, "PAN_G2_BDA_PUSH",
                          DETECT_OS_ANDROID ? 5 : (DETECT_OS_LINUX ? 32453 : 133))

unsigned
pan_g2_bda_push(void)
{
   return debug_get_option_g2_bda_push();
}

/* PAN_G2_UBO_PUSH (default 23 since chain283, 7 since 2.69, was 1): see pan_compiler.h. */
DEBUG_GET_ONCE_NUM_OPTION(g2_ubo_push, "PAN_G2_UBO_PUSH", 23)

unsigned
pan_g2_ubo_push(void)
{
   return debug_get_option_g2_ubo_push();
}

DEBUG_GET_ONCE_NUM_OPTION(g2_promo_imm, "PANVK_G2_PROMO_IMM", 8)

unsigned
pan_g2_promo_imm(void)
{
   return MIN2(debug_get_option_g2_promo_imm(), pan_g2_fau_slots());
}

/* PAN_G2_FAU_SLOTS (default 64): 64-bit FAU slots a shader may use, 64 to 128. The v15
 * instruction encoding addresses 128 uniform slots (2-bit page + 5-bit index) and the FAU
 * pointer count field is 8 bits; we used to stop at 64. The vendor driver's TOTK captures show
 * counts of 65, 128 and 192. */
DEBUG_GET_ONCE_NUM_OPTION(g2_fau_slots, "PAN_G2_FAU_SLOTS", 64)

unsigned
pan_g2_fau_slots(void)
{
   return CLAMP(debug_get_option_g2_fau_slots(), 64, PAN_MAX_PUSH / 2);
}

DEBUG_GET_ONCE_NUM_OPTION(g2_early_zs, "PANVK_G2_EARLY_ZS", 1)
DEBUG_GET_ONCE_NUM_OPTION(g2_no_atest, "PAN_G2_NO_ATEST",
                          debug_get_option_g2_early_zs() ? 16 : 0)

unsigned
pan_g2_no_atest(void)
{
   return debug_get_option_g2_no_atest();
}

/* PAN_G2_FOLD_FRAG_W (default 1): see pan_compiler.h. */
DEBUG_GET_ONCE_NUM_OPTION(g2_fold_frag_w, "PAN_G2_FOLD_FRAG_W", 1)

unsigned
pan_g2_fold_frag_w(void)
{
   return debug_get_option_g2_fold_frag_w();
}

/* PAN_G2_UNROLL (default 0): see pan_compiler.h. */
DEBUG_GET_ONCE_NUM_OPTION(g2_unroll, "PAN_G2_UNROLL", 0)

unsigned
pan_g2_unroll(void)
{
   return debug_get_option_g2_unroll();
}

/* PAN_G2_MEDIUMP: see pan_compiler.h. */
DEBUG_GET_ONCE_NUM_OPTION(g2_mediump, "PAN_G2_MEDIUMP", 1)

unsigned
pan_g2_mediump(void)
{
   return debug_get_option_g2_mediump();
}

/* PAN_G2_LUT3 (default 1): see pan_compiler.h. */
DEBUG_GET_ONCE_NUM_OPTION(g2_lut3, "PAN_G2_LUT3", 1)

unsigned
pan_g2_lut3(void)
{
   return debug_get_option_g2_lut3();
}

/* PAN_G2_KBITS (default 0): see pan_compiler.h. */
DEBUG_GET_ONCE_NUM_OPTION(g2_kbits, "PAN_G2_KBITS", 0)

unsigned
pan_g2_kbits(void)
{
   return debug_get_option_g2_kbits();
}

/* PAN_G2_UBO_SPEC (default 0): see pan_compiler.h. */
DEBUG_GET_ONCE_NUM_OPTION(g2_ubo_spec, "PAN_G2_UBO_SPEC", 0)

unsigned
pan_g2_ubo_spec(void)
{
   return debug_get_option_g2_ubo_spec();
}

bool
pan_g2_fs_skip_atest(const nir_shader *nir, unsigned arch, bool a2c_off)
{
   if (arch < 15 || !(pan_g2_no_atest() & 3) || nir->info.stage != MESA_SHADER_FRAGMENT)
      return false;
   if ((pan_g2_no_atest() & 4) && !a2c_off)
      return false;
   if (!nir->info.fs.uses_discard && !(pan_g2_no_atest() & 1))
      return false;

   if (nir->info.fs.uses_discard && !(pan_g2_no_atest() & 2))
      return false;

   return !nir->info.writes_memory &&
          !nir->info.outputs_read && !nir->info.fs.uses_fbfetch_output &&
          !(nir->info.outputs_written & (BITFIELD64_BIT(FRAG_RESULT_DEPTH) |
                                         BITFIELD64_BIT(FRAG_RESULT_STENCIL) |
                                         BITFIELD64_BIT(FRAG_RESULT_SAMPLE_MASK)));
}

bool
pan_g2_fs_early_atest(const nir_shader *nir, unsigned arch, bool a2c_off)
{
   if (arch < 15 || !(pan_g2_no_atest() & 8) || nir->info.stage != MESA_SHADER_FRAGMENT)
      return false;
   if ((pan_g2_no_atest() & 4) && !a2c_off)
      return false;

   return nir->info.fs.uses_discard;
}

static bool
g2_nir_has_atest(nir_shader *s)
{
   nir_foreach_function_impl(impl, s) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_intrinsic &&
                nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_atest_pan)
               return true;
         }
      }
   }
   return false;
}

DEBUG_GET_ONCE_NUM_OPTION(g2_pilot, "PAN_G2_PILOT", 0)

unsigned
pan_g2_pilot(void)
{
   return debug_get_option_g2_pilot();
}

/* PAN_G2_TEX_SIZE_FAU (default 3): see pan_nir_g2_tex_size(). Bit 0 = the size and its float
 * conversion come from FAU words; bit 1 = also scaled sizes and reciprocals. Default since
 * chain238 (TOTK with the GPU at 238.74 MHz, with EMPTY_IF, ISEL bit 17, PRELOAD_DIRECT). */
DEBUG_GET_ONCE_NUM_OPTION(g2_tex_size_fau, "PAN_G2_TEX_SIZE_FAU", 3)

unsigned
pan_g2_tex_size_fau(void)
{
   return debug_get_option_g2_tex_size_fau();
}

DEBUG_GET_ONCE_NUM_OPTION(g2_link_vary, "PAN_G2_LINK_VARY", 2)

/* Bit 0: remove vertex outputs the linked fragment shader does not read (panvk). Bit 1 (v15): run the
 * full varying linker instead, which also packs them by component (g2_pack_varyings). Default 2,
 * together with PANVK_G2_EARLY_VS=8192: TOTK GPU cycles per triangle -2.0%. */
unsigned
pan_g2_link_vary(void)
{
   return debug_get_option_g2_link_vary();
}

/* PAN_G2_GCM_VN (debug.mesa.pan.g2.gcm.vn), experiment, default 0: turn on value numbering in
 * the global code motion that bi_optimize_late runs on v15. Bit 0 fragment shaders, bit 1
 * other stages, always. Bit 2 (without bit 0): fragment shaders are compiled both ways and the
 * value-numbered one is kept only when it is smaller and needs no more registers or spills
 * (bi_compile_variant). Copies of the same value in sibling blocks are merged at
 * the nearest block that dominates all of them, so invocations that leave before that block do
 * not pay for it. */
DEBUG_GET_ONCE_NUM_OPTION(g2_gcm_vn, "PAN_G2_GCM_VN",
                          DETECT_OS_ANDROID ? 24580 : DETECT_OS_LINUX ? 62340 : 132)

unsigned
pan_g2_gcm_vn(void)
{
   return debug_get_option_g2_gcm_vn();
}

/* PAN_G2_SPILL (debug.mesa.pan.g2.spill): on v15, a spilled phi has the same stack slot as the
 * sources it does not interfere with, and webs that are never live together share memory
 * (g2_assign_tls_locations()). 0: one slot per spilled value. */
DEBUG_GET_ONCE_NUM_OPTION(g2_spill, "PAN_G2_SPILL",
                          DETECT_OS_ANDROID ? 785 : DETECT_OS_LINUX ? 787 : 771)

unsigned
pan_g2_spill(void)
{
   return debug_get_option_g2_spill();
}

/* PAN_G2_QUAD_CLPER (debug.mesa.pan.g2.quad.clper): on v15, bit 0: quad swaps, quad broadcasts and
 * shuffle_xor by 1 to 3 are one CLPER each (g2_lower_quad_ops()). Bit 1: other shuffles, reductions
 * and scans use CLPER without loops (g2_lower_shuffle(), g2_lower_scan()). Without the bits each
 * shuffle is a loop over the active lanes, a reduction four to eight of them. Bit 2 (with bit 1):
 * atomics every thread does at the same address are done once per warp. Default 7, 1 on
 * Android. */
DEBUG_GET_ONCE_NUM_OPTION(g2_quad_clper, "PAN_G2_QUAD_CLPER", DETECT_OS_ANDROID ? 1 : 7)

unsigned
pan_g2_quad_clper(void)
{
   return debug_get_option_g2_quad_clper();
}

/* PAN_G2_SELECT_LIMIT=N (debug.mesa.pan.g2.select.limit), experiment, default 0: on v15, an if
 * in a fragment shader is flattened into selects only when its branches hold at most N
 * instructions, instead of 64. Flattening makes every invocation run both sides. 64 comes from
 * Bifrost, where a branch ends a clause; a Valhall branch is one instruction. Bits 0-7 are the
 * limit of fragment shaders, bits 8-15 that of the other stages (2048 = 8 there, 64 here). */
DEBUG_GET_ONCE_NUM_OPTION(g2_select_limit, "PAN_G2_SELECT_LIMIT", 0)

unsigned
pan_g2_select_limit(void)
{
   return debug_get_option_g2_select_limit();
}

/* The limit nir_opt_peephole_select gets for this shader. */
unsigned
pan_nir_select_limit(const nir_shader *nir, unsigned arch)
{
   const unsigned limit =
      (pan_g2_select_limit() >> (nir->info.stage == MESA_SHADER_FRAGMENT ? 0 : 8)) & 0xff;

   return (limit && arch >= 15) ? limit : 64;
}

uint32_t
pan_g2_compiler_key(void)
{
   /* The original CSEL boolean occupies bit 0. Keeping the array length and
    * other bits unchanged preserves cache keys when pair reuse is off. */
   /* PAN_G2_ISEL bits 14 and up go above the IDVS_SPEC bit, so keys with only bits 0-13
    * set are unchanged. */
   const uint32_t flags = pan_g2_fuse_csel() | (pan_g2_reuse_tex_pair() << 1) |
                          ((pan_g2_isel() & 0x3fff) << 2) | (pan_g2_idvs_spec() << 16) |
                          ((pan_g2_isel() >> 14) << 17);

   /* Every switch that changes generated code goes in here unclamped: the key feeds
    * pipelineCacheUUID and the disk cache, and a switch missing from it makes an A/B run
    * silently reuse binaries built with the other setting. */
   const uint32_t gcm_hi = pan_g2_gcm_vn() >> 8;
   const uint32_t vals[] = {
      pan_g2_uniform_if_min() | (pan_g2_empty_if() << 16) | (pan_g2_cbuf_addr() << 24),
      pan_g2_bda_push(),       pan_g2_hoist(),
      pan_g2_ra_tight(),       pan_g2_resched() | ((pan_g2_isel() >> 29) << 1) |
                                 (pan_g2_latency() & (BITFIELD_RANGE(16, 4) | BITFIELD_RANGE(21, 7))),
      pan_g2_ssa_slack(),
      flags,                   pan_g2_preload_direct(), pan_g2_link_vary(),
      (pan_g2_gcm_vn() & 0xff) | ((pan_g2_spill() & 15) << 8) | (pan_g2_quad_clper() << 12) |
         ((pan_g2_spill() >> 4) << 16),
      pan_g2_select_limit(),   pan_g2_pilot() | (pan_g2_tex_size_fau() << 8),
      pan_g2_ubo_push(),       pan_g2_no_atest(),
      pan_g2_fold_frag_w() | (pan_g2_lut3() << 8) | (pan_g2_ubo_spec() << 16),
      pan_g2_kbits() | (pan_g2_mediump() << 16), pan_g2_unroll() | (pan_g2_idvs_store_pos() << 24),
      pan_g2_promo_imm() | ((pan_g2_fau_slots() - 64) << 16), (pan_g2_latency() & 0xffff) | (pan_g2_uniform_select() << 16),
      gcm_hi,
   };
   const size_t key_size = sizeof(vals) - (gcm_hi ? 0 : sizeof(gcm_hi));
   return _mesa_hash_data(vals, key_size) | 1;
}

const nir_shader_compiler_options *
pan_get_nir_shader_compiler_options(unsigned arch,
                                    mesa_shader_stage stage,
                                    bool merge_wg)
{
#ifdef WITH_PANFROST_RUST
   /* Only return the Kraid options if we're also using it for internal
    * shaders.  We have no internal/external flag here so we have to assume
    * the worst case.  Kraid can generally handle Bifrost NIR but Bifrost
    * can't handle Kraid NIR.
    */
   if (pan_use_kraid(arch, stage, false) && pan_use_kraid(arch, stage, true))
      return kraid_get_nir_shader_compiler_options(arch, merge_wg);
#endif

   switch (arch) {
   case 4:
   case 5:
      assert(!merge_wg);
      return &midgard_nir_options;
   case 6:
   case 7:
      assert(!merge_wg);
      return &bifrost_nir_options_v6;
   case 9:
   case 10:
      return merge_wg ? &bifrost_nir_options_v9_merge_wg :
                        &bifrost_nir_options_v9;
   case 11:
   case 12:
   case 13:
   case 14:
   case 15:
      return merge_wg ? &bifrost_nir_options_v11_merge_wg :
                        &bifrost_nir_options_v11;
   default:
      assert(!"Unsupported arch");
      return NULL;
   }
}

void
pan_preprocess_nir(nir_shader *nir, unsigned arch)
{
   if (arch >= 6)
      bifrost_preprocess_nir(nir, arch);
   else
      midgard_preprocess_nir(nir);

   bool is_kraid = pan_use_kraid(arch, nir->info.stage,
                                 nir->info.internal);
   /* Lower textures early */
   nir_lower_tex_options lower_tex_options = {
      .lower_txs_lod = true,
      .lower_txp = (is_kraid && arch >= 11) ? 0 : ~0,
      .lower_tg4_offsets = true,
      .lower_tg4_broadcom_swizzle = true,
      .lower_txd = arch < 6,
      .lower_txd_cube_map = true,
      .lower_invalid_implicit_lod = true,
   };

   NIR_PASS(_, nir, nir_lower_tex, &lower_tex_options);
}

void
pan_postprocess_nir(nir_shader *nir, const struct pan_compile_inputs *inputs,
                    struct pan_shader_info *info)
{
   memset(info, 0, sizeof(*info));

   unsigned arch = inputs->arch;
   if (arch >= 6)
      bifrost_postprocess_nir(nir, inputs, info);
   else
      midgard_postprocess_nir(nir, arch);
}

/** Converts a per-component mask to a byte mask */
uint16_t
pan_to_bytemask(unsigned bytes, unsigned mask)
{
   switch (bytes) {
   case 0:
      assert(mask == 0);
      return 0;

   case 8:
      return mask;

   case 16: {
      unsigned space =
         (mask & 0x1) | ((mask & 0x2) << (2 - 1)) | ((mask & 0x4) << (4 - 2)) |
         ((mask & 0x8) << (6 - 3)) | ((mask & 0x10) << (8 - 4)) |
         ((mask & 0x20) << (10 - 5)) | ((mask & 0x40) << (12 - 6)) |
         ((mask & 0x80) << (14 - 7));

      return space | (space << 1);
   }

   case 32: {
      unsigned space = (mask & 0x1) | ((mask & 0x2) << (4 - 1)) |
                       ((mask & 0x4) << (8 - 2)) | ((mask & 0x8) << (12 - 3));

      return space | (space << 1) | (space << 2) | (space << 3);
   }

   case 64: {
      unsigned A = (mask & 0x1) ? 0xFF : 0x00;
      unsigned B = (mask & 0x2) ? 0xFF : 0x00;
      return A | (B << 8);
   }

   default:
      UNREACHABLE("Invalid register mode");
   }
}

/* Could optimize with a better data structure if anyone cares, TODO: profile */
unsigned
pan_lookup_pushed_ubo(const struct pan_fau_layout *fau,
                      unsigned ubo, unsigned offs)
{
   struct pan_ubo_relocation word = {.ubo = ubo, .offset = offs};

   pan_fau_foreach_reloc(fau, i) {
      if (memcmp(fau->words + i, &word, sizeof(word)) == 0)
         return i;
   }

   UNREACHABLE("UBO not pushed");
}

int
pan_lookup_pushed_imm(const struct pan_fau_layout *fau, uint32_t imm)
{
   pan_fau_foreach_imm(fau, i) {
      if (fau->words[i].constant == imm)
         return i;
   }

   return -1;
}

void
pan_shader_update_info(struct pan_shader_info *info, nir_shader *s,
                       unsigned arch)
{
   info->stage = s->info.stage;
   info->contains_barrier = s->info.uses_control_barrier;
   info->separable = s->info.separate_shader;

   switch (info->stage) {
   case MESA_SHADER_VERTEX:
      info->attributes_read = s->info.inputs_read;
      info->attributes_read_count = util_bitcount64(info->attributes_read);
      info->attribute_count = info->attributes_read_count;

      if (arch <= 5) {
         if (info->midgard.vs.reads_raw_vertex_id)
            info->attribute_count =
               MAX2(info->attribute_count, PAN_VERTEX_ID + 1);

         bool instance_id =
            BITSET_TEST(s->info.system_values_read, SYSTEM_VALUE_INSTANCE_ID);
         if (instance_id)
            info->attribute_count =
               MAX2(info->attribute_count, PAN_INSTANCE_ID + 1);
      }

      info->vs.writes_point_size =
         s->info.outputs_written & VARYING_BIT_PSIZ;
      break;
   case MESA_SHADER_FRAGMENT:
      if (s->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DEPTH))
         info->fs.writes_depth = true;
      if (s->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_STENCIL))
         info->fs.writes_stencil = true;
      if (s->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_SAMPLE_MASK))
         info->fs.writes_coverage = true;

      info->fs.outputs_read = s->info.outputs_read;
      info->fs.g2_no_atest = !g2_nir_has_atest(s);

      info->fs.sample_shading = s->info.fs.uses_sample_shading;
      info->fs.untyped_color_outputs = s->info.fs.untyped_color_outputs;

      info->fs.can_discard = s->info.fs.uses_discard;
      info->fs.early_fragment_tests = s->info.fs.early_fragment_tests;
      info->fs.depth_layout = s->info.fs.depth_layout;

      /* List of reasons we need to execute frag shaders when things
       * are masked off */

      info->fs.sidefx = s->info.writes_memory || s->info.fs.uses_discard;

      /* With suitable ZSA/blend, is early-z possible? */
      info->fs.can_early_z = !info->fs.sidefx && !info->fs.writes_depth &&
                             !info->fs.writes_stencil &&
                             !info->fs.writes_coverage;

      /* Similiarly with suitable state, is FPK possible? */
      info->fs.can_fpk = !info->fs.writes_depth && !info->fs.writes_stencil &&
                         !info->fs.writes_coverage && !info->fs.can_discard &&
                         !info->fs.outputs_read;

      /* Requires the same hardware guarantees, so grouped as one bit
       * in the hardware.
       */
      info->contains_barrier |= s->info.fs.needs_coarse_quad_helper_invocations;

      info->fs.reads_frag_coord =
         (s->info.inputs_read & VARYING_BIT_POS) ||
         BITSET_TEST(s->info.system_values_read, SYSTEM_VALUE_FRAG_COORD);
      info->fs.reads_primitive_id =
         (s->info.inputs_read & VARYING_BIT_PRIMITIVE_ID) ||
         BITSET_TEST(s->info.system_values_read, SYSTEM_VALUE_PRIMITIVE_ID);
      info->fs.reads_point_coord =
         s->info.inputs_read & VARYING_BIT_PNTC;
      info->fs.reads_face =
         (s->info.inputs_read & VARYING_BIT_FACE) ||
         BITSET_TEST(s->info.system_values_read, SYSTEM_VALUE_FRONT_FACE);
      break;
   default:
      /* Everything else treated as compute */
      info->wls_size = s->info.shared_size;
      break;
   }

   info->outputs_written = s->info.outputs_written;
   info->images_used =
      s->info.images_used[0] | ((uint64_t)s->info.images_used[1]) << 32;
   info->attribute_count += BITSET_LAST_BIT(s->info.images_used);
   if (arch >= 6 && arch < 9)
      info->attribute_count += BITSET_LAST_BIT(s->info.texture_buffers);
   info->writes_global = s->info.writes_memory;
   info->ubo_count = s->info.num_ubos;

   info->sampler_count = info->texture_count =
      BITSET_LAST_BIT(s->info.textures_used);

   unsigned execution_mode = s->info.float_controls_execution_mode;
   info->ftz_fp16 = nir_is_denorm_flush_to_zero(execution_mode, 16);
   info->ftz_fp32 = nir_is_denorm_flush_to_zero(execution_mode, 32);

   if (arch >= 9) {
      /* Valhall hardware doesn't have a "flush FP16, preserve FP32" mode, and
       * we don't advertise independent FP16/FP32 denorm modes in panvk, but
       * it's still possible to have shaders that don't specify any denorm mode
       * for FP32. In that case, default to flush FP32. */
      if (info->ftz_fp16 && !info->ftz_fp32) {
         assert(!nir_is_denorm_preserve(execution_mode, 32));
         info->ftz_fp32 = true;
      }
   }
}

void
pan_shader_compile(nir_shader *s, struct pan_compile_inputs *inputs,
                   struct util_dynarray *binary, struct pan_shader_info *info)
{
   unsigned arch = inputs->arch;

   NIR_PASS(_, s, nir_inline_sysval, nir_intrinsic_load_printf_buffer_size,
            PAN_PRINTF_BUFFER_SIZE - 8);

   /* Also done in bifrost_postprocess_nir(), before the texture lowering can use it; here
    * for NIR that was lowered without it (a replayed dump). */
   if (arch >= 15 && pan_g2_fold_frag_w() && s->info.stage == MESA_SHADER_FRAGMENT) {
      bool folded = false;
      NIR_PASS(folded, s, pan_nir_g2_fold_frag_w);
      if (folded) {
         NIR_PASS(_, s, nir_opt_copy_prop);
         NIR_PASS(_, s, nir_opt_dce);
      }
   }

   if (arch >= 15 && pan_g2_lut3()) {
      bool rebuilt = false;
      NIR_PASS(rebuilt, s, pan_nir_g2_lut3);
      if (rebuilt) {
         NIR_PASS(_, s, nir_opt_copy_prop);
         NIR_PASS(_, s, nir_opt_dce);
         NIR_PASS(_, s, nir_opt_cse);
      }
   }

   if (arch >= 15 && pan_g2_kbits()) {
      bool folded = false;
      NIR_PASS(folded, s, pan_nir_g2_kbits);
      if (folded) {
         NIR_PASS(_, s, nir_opt_copy_prop);
         NIR_PASS(_, s, nir_opt_dce);
         NIR_PASS(_, s, nir_opt_cse);
      }
   }

   if (arch >= 6) {
      bifrost_compile_shader_nir(s, inputs, binary, info);
      /* pan_shader_update_info done in the compile */
   } else {
      midgard_compile_shader_nir(s, inputs, binary, info);
      pan_shader_update_info(info, s, arch);
   }
}

static uint64_t
pan_fixed_varying_mask(nir_shader *nir)
{
   uint64_t mask = 0;

   assert(nir->info.stage == MESA_SHADER_FRAGMENT ||
          nir->info.stage == MESA_SHADER_VERTEX);

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   assert(impl);

   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         nir_variable_mode modes = nir_var_shader_in | nir_var_shader_out;
         nir_variable_mode mode;
         nir_intrinsic_instr *intr = nir_get_io_intrinsic(instr, modes, &mode);
         if (!intr)
            continue;

         bool is_varying = !(nir->info.stage == MESA_SHADER_VERTEX &&
                             mode == nir_var_shader_in) &&
                           !(nir->info.stage == MESA_SHADER_FRAGMENT &&
                             mode == nir_var_shader_out);

         nir_io_semantics sem = nir_intrinsic_io_semantics(intr);

         if (!is_varying || sem.location < VARYING_SLOT_VAR0)
            continue;

         nir_alu_type type = nir_intrinsic_has_src_type(intr) ?
            nir_intrinsic_src_type(intr) : nir_intrinsic_dest_type(intr);
         bool is_float = nir_alu_type_get_base_type(type) == nir_type_float;

         /* Only lower mediump floats, they must agree on ALL load/stores */
         if (!(sem.medium_precision && is_float)) {
            mask |= BITFIELD64_RANGE(sem.location, sem.num_slots);
         }
      }
   }

   return mask;
}

static bool
clear_flat_mediump_io_flag(struct nir_builder *b, nir_intrinsic_instr *intr,
                           void *data)
{
   /* The mediump flag must be preserved for XFB, we can remove it for all other
    * flat IO.  It is still useful for interpolated input because of
    * pan_nir_fuse_io_16.
    */
   bool is_flat = intr->intrinsic == nir_intrinsic_load_input ||
                  (intr->intrinsic == nir_intrinsic_store_output &&
                   b->shader->info.stage == MESA_SHADER_VERTEX);

   if (nir_intrinsic_has_io_semantics(intr) &&
       !nir_instr_xfb_write_mask(intr) && is_flat) {
      nir_io_semantics sem = nir_intrinsic_io_semantics(intr);

      if (sem.medium_precision) {
         sem.medium_precision = 0;
         nir_intrinsic_set_io_semantics(intr, sem);
         return true;
      }
   }
   return false;
}

static bool
is_mediump_varying_instr(const nir_intrinsic_instr *intr, const void *data)
{
   if (!nir_intrinsic_has_io_semantics(intr))
      return false;

   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   uint64_t loc_mask = *(uint64_t *)data;

   if (sem.location < VARYING_SLOT_VAR0 || sem.location > VARYING_SLOT_VAR31)
      return false;

   return loc_mask & BITFIELD64_RANGE(sem.location, sem.num_slots);
}

/* Lower VS/FS varyings early for linked shader, this permits us to do crazy
 * compactions in nir_opt_varyings (and might save us from lots of bugs).
 * Used by lower_mediump_io
 */
void
pan_nir_lower_mediump_io(nir_shader *nir)
{
   /* I don't want to get headaches, XFB gets slowed down */
   if (nir->info.prev_stage_has_xfb ||
       nir->info.has_transform_feedback_varyings)
      return;

   nir_variable_mode modes = 0;

   switch (nir->info.stage) {
   case MESA_SHADER_VERTEX:
      modes = nir_var_shader_out;
      break;
   case MESA_SHADER_FRAGMENT:
      modes = nir_var_shader_in;
      break;
   default:
      assert(!"Unsupported shader");
      return;
   }

   uint64_t lower_mask = ~pan_fixed_varying_mask(nir);

   /* nir_opt_varyings can see thorugh vecs but not through f2f16 of vecs, i.e.
    * it can see a vec2(x, 1.0) but not through f2f16(vec2(x, 1.0)), if we
    * scalarize it will only see f2f16(x) and f2f16(1.0).  nir_opt_varyings will
    * scalarize IO internally anyways.
    */
   NIR_PASS(_, nir, nir_lower_io_to_scalar, modes, is_mediump_varying_instr,
            &lower_mask);

   NIR_PASS(_, nir, nir_lower_mediump_io, modes, lower_mask, false);

   NIR_PASS(_, nir, nir_opt_cse);
   NIR_PASS(_, nir, nir_opt_constant_folding);

   /* By shrinking vectors we help nir_opt_varyings DCE unused FS loads even
    * in the VS, it also helps collect a smaller varying layout in the future
    */
   NIR_PASS(_, nir, nir_opt_shrink_vectors, false);

   NIR_PASS(_, nir, nir_shader_intrinsics_pass,
            clear_flat_mediump_io_flag, nir_metadata_all, NULL);
}

void
pan_disassemble(FILE *fp, const void *code, size_t size, uint64_t gpu_id,
                bool verbose)
{
#ifdef WITH_PANFROST_DISASSEMBLE
   if (pan_arch(gpu_id) >= 9) {
#ifdef WITH_PANFROST_RUST
      kraid_disassemble(fp, code, size, verbose, pan_arch(gpu_id));
#else
      disassemble_valhall(fp, (const uint64_t *)code, size, verbose);
#endif
   }
   else if (pan_arch(gpu_id) >= 6)
      disassemble_bifrost(fp, code, size, verbose);
   else {
      unsigned quirks = midgard_get_quirks(pan_prod_id(gpu_id));
      disassemble_midgard(fp, code, size, quirks, verbose);
   }
#else
   fprintf(fp, "Disassembler disabled, enable it with "
               "-Dpanfrost-disassemble=true\n");
#endif
}

/*
 * verbose stat printing
 * enable with BIFROST_MESA_DEBUG=statsfull
 */
static unsigned
percent_used(unsigned cur, unsigned max)
{
   return (unsigned)(0.5 + 100 * cur / (double)max);
}

static void
report_regs(FILE *f, unsigned registers_used, unsigned uniforms_used)
{
   fprintf(f, "Work registers:    %u ", registers_used);
   if (registers_used <= 32) {
      fprintf(f, "(%u%% used at 100%% occupancy)\n",
              percent_used(registers_used, 32));
   } else {
      fprintf(f, "(%u%% used at 50%% occupancy)\n",
              percent_used(registers_used, 64));
   }
   fprintf(f, "Uniform registers: %u (%u%% used)\n",
           uniforms_used,
           percent_used(uniforms_used, 128));
}

/*
 * This function prints the pipe statistics in statval[], with `prefix` as
 * a leading message (e.g. prefix can indicate total stats, max path, etc.).
 * As a special case, if prefix is empty, only the column headings are
 * printed.
 */
static void
do_report_pipes(FILE *f, const char *prefix, unsigned n, const char *statname[], float statval[])
{
   unsigned limit_idx = 0;
   float limit_val = statval[0];

   fprintf(f, "%-25s", prefix);
   if (*prefix == 0) {
      /* just print column headings, no stats */
      for (unsigned i = 0; i < n; i++) {
         fprintf(f, " %6s", statname[i]);
      }
      fprintf(f, " %6s\n", "Bound");
      return;
   }
   for (unsigned i = 0; i < n; i++) {
      fprintf(f, " %6.3f", statval[i]);
      if (statval[i] > limit_val) {
         limit_idx = i;
         limit_val = statval[i];
      }
   }
   /* print the first thing that matches the bound */
   char bound_str[256];
   unsigned max_str = sizeof(bound_str) - 1; /* leave room for trailing 0 */
   strncpy(bound_str, statname[limit_idx], max_str);
   /* now print any others that match */
   for (unsigned i = limit_idx + 1; i < n; i++) {
      if (statval[i] == limit_val) {
         strncat(bound_str, ", ", max_str);
         strncat(bound_str, statname[i], max_str);
      }
   }
   fprintf(f, " %6s\n", bound_str);
}

static void
valhall_report_pipes(FILE *f, const char *prefix, const struct valhall_stats *stats)
{
   static const char *statname[] = {
      "A", "FMA", "CVT", "SFU", "LS", "V", "T"
   };
   float statval[] = {
      stats->alu, stats->fma, stats->cvt, stats->sfu, stats->ls, stats->v,
      stats->t,
   };

   unsigned n = ARRAY_SIZE(statval);
   assert(n == ARRAY_SIZE(statname));
   do_report_pipes(f, prefix, n, statname, statval);
}

static const char *bool_str(bool x) {
   return x ? "true" : "false";
}

void
pan_stats_verbose_prologue(FILE *f, const char* prefix, unsigned arch,
                           const struct pan_model *model)
{
   const char *archname[] = {
      "Unknown",              /* 0 must always be "Unknown" */
      "Unknown", "Unknown", "Unknown", /* 1-3 */
      "Midgard", "Midgard", "Bifrost", "Bifrost", /* 4-7 */
      "Valhall", "Valhall", "Valhall", "Valhall", /* 8-11 */
      "Arm 5th Gen", "Arm 5th Gen", "Arm 5th Gen" /* 12-14 */
   };

   fprintf(f, "\n");
   fprintf(f, "Arch: %u\n", arch);
   fprintf(f, "Model: %s\n", model ? model->name : "Unknown");
   fprintf(f, "Shader type: %s\n", prefix);
   fprintf(f, "Architecture: %s\n", archname[arch < ARRAY_SIZE(archname) ? arch : 0]);
}

void
pan_stats_verbose_epilogue(FILE *f, const struct pan_shader_info *info)
{
   fprintf(f, "\n");
   fprintf(f, "Shader properties\n");
   fprintf(f, "=================\n");
   fprintf(f, "Contains barrier: %s\n", bool_str(info->contains_barrier));
   switch (info->stage) {
   case MESA_SHADER_FRAGMENT:
      fprintf(f, "Has side-effects: %s\n", bool_str(info->fs.sidefx));
      fprintf(f, "Modifies coverage: %s\n", bool_str(info->fs.writes_coverage));
      fprintf(f, "Reads color buffer: %s\n", bool_str(info->fs.outputs_read != 0));
      break;
   default:
      break;
   }
   fprintf(f, "\n");
}

void
pan_bifrost_stats_verbose(FILE *f, const struct bifrost_stats *stats,
                          unsigned tls_size)
{
   report_regs(f, stats->registers_used, stats->uniforms_used);
   fprintf(f, "Code size:         %u bytes\n", stats->code_size);
   fprintf(f, "Loops:             %u\n", stats->loops);
   fprintf(f, "Spills/fills:      %u/%u\n", stats->spills, stats->fills);
   fprintf(f, "Stack size:        %u bytes\n", tls_size);

   /* now print instruction statistics */
   static const char *statname[] = {
      "A", "LS", "V", "T"
   };
   float statval[] = {
      stats->arith, stats->ldst, stats->v, stats->t,
   };
   unsigned n = ARRAY_SIZE(statname);
   assert(n == ARRAY_SIZE(statval));

   /* special case, empty prefix prints column headings */
   do_report_pipes(f, "", n, statname, statval);
   do_report_pipes(f, "Total instruction cycles:", n, statname, statval);
   fprintf(f, "\nA = Arithmetic, LS = Load/Store, V = Varying, T = Texture\n");
}

void
pan_valhall_stats_verbose(FILE *f, const struct valhall_stats *stats,
                          const struct valhall_stats *min_stats,
                          const struct valhall_stats *max_stats,
                          unsigned tls_size)
{
   report_regs(f, stats->registers_used, stats->uniforms_used);
   fprintf(f, "Code size:         %u bytes\n", stats->code_size);
   fprintf(f, "Loops:             %u\n", stats->loops);
   fprintf(f, "Spills/fills:      %u/%u\n", stats->spills, stats->fills);
   fprintf(f, "Stack size:        %u bytes\n", tls_size);

   valhall_report_pipes(f, "", stats);
   valhall_report_pipes(f, "Total instruction cycles:", stats);
   if (min_stats)
      valhall_report_pipes(f, "Shortest path cycles:", min_stats);
   if (max_stats)
      valhall_report_pipes(f, "Longest path cycles:", max_stats);
   fprintf(f, "\nA = Arithmetic, FMA = Arith FMA, CVT = Arith CVT, SFU = Arith SFU\n");
   fprintf(f, "LS = Load/Store, V = Varying, T = Texture\n");
}
