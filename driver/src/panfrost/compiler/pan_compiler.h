/*
 * Copyright (C) 2025 Collabora, Ltd.
 * SPDX-License-Identifier: MIT
 */

#ifndef __PAN_COMPILER_H__
#define __PAN_COMPILER_H__

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

#include "compiler/nir/nir_defines.h"
#include "compiler/shader_enums.h"
#include "util/bitset.h"
#include "util/u_dynarray.h"
#include "util/format/u_formats.h"
#include "util/shader_stats.h"

struct pan_shader_info;
struct pan_model;

uint32_t pan_get_compiler_flags(unsigned arch);

/* Values of this fork's compiler options (PAN_G2_*) that change the generated
 * code, for the shader cache keys. */
uint32_t pan_g2_compiler_key(void);

/* PAN_G2_BDA_PUSH: panvk promotes constant-offset loads through 64-bit push
 * constant pointers into FAU words that the command stream fills before the
 * draw. Bit 0 fragment, bit 1 vertex, bit 2 also loads under control flow. */
unsigned pan_g2_bda_push(void);

/* PAN_G2_BDA_PUSH bit 9: constant offsets of workgroup memory accesses go into the message. Offsets
 * are below this value, and panvk keeps the low word of every workgroup memory pointer at or above
 * it, so taking an offset out of a sum never moves the address below a 4 GiB boundary. */
#define PAN_G2_WLS_MIN_LO 0x8000u

/* PAN_G2_UBO_PUSH (default 23, 0 turns it off): panvk does the same for 32-bit loads at constant
 * offsets from uniform buffers bound through a constant descriptor. Bit 0 fragment, bit 1
 * vertex, bit 2 also shaders that write memory (TOTK fs 522a3d75: 16:37 spills:fills -> 0:0,
 * GPU_ACTIVE about -3%, L2 snoop / clean-unique near the vendor driver; LOR unchanged). Bit 1
 * (vertex): TOTK COMPUTE_ACTIVE -7%, tiler -4%; GPU_ACTIVE unchanged within noise in TOTK and LOR. Bit 3: when the words do not fit the
 * FAU budget, keep the most used ones instead of the lowest addresses. Bit 4 (16): compute
 * shaders too. Bit 5 (32): the buffer sizes the software bounds checks of storage buffer
 * writes read from the descriptor become FAU words the CPU fills (no command stream copy).
 * Bits 6 and 7: indexed vec4 vertex and vec3 fragment loads, respectively. */
unsigned pan_g2_ubo_push(void);
/* PANVK_G2_PROMO_IMM (default 8): 64-bit FAU slots panvk's promotions leave to the
 * compiler's promoted immediates. In here so that it enters the cache key. */
unsigned pan_g2_promo_imm(void);
unsigned pan_g2_fau_slots(void);

/* PAN_G2_NO_ATEST (debug.mesa.pan.g2.no.atest): bit 0 = on v15 a
 * fragment shader that cannot change its coverage (no discard, no depth / stencil / sample
 * mask output), has no side effects and reads no attachment is built without ATEST, as the
 * vendor compiler does and as blit shaders already are; bit 1 = shaders with discard too
 * (the vendor's code for those has none either). ATEST is still needed for
 * alpha-to-coverage: bit 2 = only when the pipeline state the shader is compiled for says
 * alpha-to-coverage is off and not dynamic (a2c_off; panvk hashes it into the shader key
 * when the bit is set). Without bit 2 the switch does not look at it: measurement only. */
unsigned pan_g2_no_atest(void);

/* PAN_G2_FOLD_FRAG_W (debug.mesa.pan.g2.fold.frag.w, default 1; 0 turns it off): on v15 a fragment shader's
 * (x * gl_FragCoord.w) * (1.0 / gl_FragCoord.w) becomes x (pan_nir_g2_fold_frag_w). */
unsigned pan_g2_fold_frag_w(void);

/* PAN_G2_LUT3 (debug.mesa.pan.g2.lut3, default 1; 0 turns it off): on v15 bitwise expressions of up to three
 * values are rebuilt from their truth table (pan_nir_g2_lut3). */
unsigned pan_g2_lut3(void);
/* PAN_G2_KBITS (default 0): integer values whose bits are all known at compile time, from
 * shifts, masks and added constants, become constants (pan_nir_g2_kbits). Bit 1 also aligns
 * the constant of (y + C) >> c to the known low bits of y, so the accesses to one uniform vec4
 * row share the row computation (TOTK fs c4c0d3cf 1994 -> 1764 instructions, bit 0 alone 1868). */
unsigned pan_g2_kbits(void);
/* PAN_G2_UNROLL (debug.mesa.pan.g2.unroll, default 0): on v15 fragment shaders, loops that sample
 * a texture are kept as loops instead of unrolled. Bit 0: loops whose trip count is not exact
 * (an early-exit break, e.g. the SMAA edge searches); bit 1: every loop that samples. Loops NIR
 * must unroll to keep indirect array access out of scratch are left alone. The vendor driver
 * keeps such loops (TOTK SMAA weights: 308 words against our 805 instructions). */
unsigned pan_g2_unroll(void);
/* PAN_G2_MEDIUMP (debug.mesa.pan.g2.mediump, default 1): on v15, SPIR-V ALU results decorated
 * RelaxedPrecision are computed in 16 bits (spirv_to_nir's mediump_16bit_alu). Bit 0: fragment
 * shaders; bit 1: the other stages. The vendor driver builds such shaders with v2f16
 * instructions (TOTK fs module 35e1a81a, 548 RelaxedPrecision decorations, spills 3:5 at 61
 * registers with us). chain247 (TOTK, 238.74 MHz): EXEC_INSTR_NARROW 0.17 -> 2.8M per frame
 * (vendor 2.4M), fragment iterator -1%, image unchanged. 0 turns it off. */
unsigned pan_g2_mediump(void);

/* PAN_G2_UBO_SPEC (debug.mesa.pan.g2.ubo.spec, default 0): on v15 a load_ubo whose buffer
 * handle and offset are both constants is marked speculatable, so nir_opt_peephole_select
 * may flatten `if (c) x = ubo.f; else x = k;` into a select. Games compiled from console
 * shaders guard single uniform reads with per-fragment conditions, one branch per read, and
 * the same word is read again in every such branch; once flattened the reads merge. The load
 * goes through the buffer descriptor (LD_PKA) and the descriptor's size is enforced: a read
 * past it returns without a fault on this GPU, with ours and with the vendor's code
 * (tools/fixtures/fsrun_uboob.frag with FSRUN_UBO_RANGE), so reading a word the shader would
 * not have read cannot fault. Bit 0 fragment shaders, bit 1 the other stages, bit 2 only words
 * read in more than one place. Part of the compiler cache key. */
unsigned pan_g2_ubo_spec(void);
struct nir_shader;
bool pan_g2_fs_skip_atest(const struct nir_shader *nir, unsigned arch, bool a2c_off);
/* Bit 3: a shader with discard that keeps its ATEST has it right after the last discard,
 * with a constant alpha, as the vendor compiler places it (the depth / stencil update and
 * the HSR prepass then do not wait for the rest of the shader). */
bool pan_g2_fs_early_atest(const struct nir_shader *nir, unsigned arch, bool a2c_off);

/* PAN_G2_PILOT (experiment, default 0): panvk moves integer expressions that only depend on
 * FAU words and constants (flag tests such as ((flags >> k) & 3) == 2) out of the shader. The
 * command stream evaluates them once per draw and stores the results in further FAU words,
 * the way the vendor driver's pilot shaders do. Bit 0 fragment shaders. */
unsigned pan_g2_pilot(void);

/* PAN_G2_PILOT: a straight-line program over command stream scratch registers. The leaves
 * are FAU words (known when the draw is recorded, or read through the same pointers as
 * the promoted runs), every root is stored to its own FAU word. Registers are assigned
 * when the shader is compiled. */
#define PAN_G2_PILOT_MAX_LEAVES 16
#define PAN_G2_PILOT_MAX_OPS    256
#define PAN_G2_PILOT_REGS       44
enum pan_g2_pilot_opcode {
   PAN_G2_PILOT_MOVI,   /* dst = imm */
   PAN_G2_PILOT_AND,    /* dst = a & b */
   PAN_G2_PILOT_OR,
   PAN_G2_PILOT_XOR,
   PAN_G2_PILOT_ADD,
   PAN_G2_PILOT_SUB,
   PAN_G2_PILOT_UMIN,
   PAN_G2_PILOT_NOT,    /* dst = ~a */
   PAN_G2_PILOT_SHL,    /* dst = a << imm */
   PAN_G2_PILOT_SHR,    /* dst = a >> imm, unsigned */
   PAN_G2_PILOT_STORE,  /* FAU word imm = a */
   PAN_G2_PILOT_FLUSH,  /* wait for the stores before their registers are reused */
};

struct pan_g2_pilot_op {
   uint8_t op, dst, a, b;
   uint32_t imm;
};

struct pan_g2_pilot {
   uint16_t op_count;
   uint8_t leaf_count;    /* leaf i lives in scratch register i */
   uint8_t root_count;
   uint8_t leaf_word[PAN_G2_PILOT_MAX_LEAVES]; /* 32-bit FAU word */
   struct pan_g2_pilot_op ops[PAN_G2_PILOT_MAX_OPS];
};

struct nir_shader;

/* Hoists what fits into max_words FAU words starting at 32-bit word base_word and
 * rewrites the shader to read them. Returns the number of words used (0: nothing changed,
 * *out is empty). stats: nodes, candidates, roots, self-check vectors run, candidate
 * conditions, conditions kept, candidates worth a word, shader instructions removed. */
unsigned pan_nir_g2_pilot(struct nir_shader *nir, unsigned base_word, unsigned max_words,
                          struct pan_g2_pilot *out, unsigned stats[8]);

/* PAN_G2_TEX_SIZE_FAU (experiment, default 0): the size of a texture whose descriptor the
 * shader reads at a constant table and offset (textureSize() at LOD 0 of a fixed binding and
 * element, as pan_nir_load_va_tex_size() lowers it) is filled into FAU words by the driver when
 * the draw is recorded, instead of the shader reading the descriptor and converting the
 * 16-bit fields (LD_PKA, U16_TO_U32, IADD, U32_TO_F32 for every thread). Bit 0 the size and
 * its float conversion; bit 1 also the size times a constant and the reciprocal of either
 * (texel size = 1 / textureSize()), which the vendor driver also precomputes. */
unsigned pan_g2_tex_size_fau(void);

#define PAN_G2_TEXSZ_MAX 16
enum pan_g2_texsz_kind {
   PAN_G2_TEXSZ_U32, /* n = null ? 0 : field + 1 */
   PAN_G2_TEXSZ_F32, /* (float)n * scale */
   PAN_G2_TEXSZ_RCP, /* 1 / ((float)n * scale) */
};

struct pan_g2_texsz_word {
   uint8_t word;     /* 32-bit FAU word */
   uint8_t table;    /* resource table of the descriptor (set + 1) */
   uint8_t field;    /* 16-bit field of the descriptor: 2 = width - 1, 3 = height - 1 */
   uint8_t kind;     /* enum pan_g2_texsz_kind */
   uint32_t offset;  /* bytes from the start of the table */
   float scale;      /* F32 / RCP: a constant the shader multiplied the size by */
};

struct pan_g2_texsz {
   uint8_t count;
   struct pan_g2_texsz_word w[PAN_G2_TEXSZ_MAX];
};

/* accept(data, table, offset): whether the driver can read that descriptor when the draw is
 * recorded (NULL: always). mode is the PAN_G2_TEX_SIZE_FAU value. Returns the words used. */
unsigned pan_nir_g2_tex_size(struct nir_shader *nir, unsigned mode, unsigned base_word,
                             unsigned max_words,
                             bool (*accept)(void *data, unsigned table, unsigned offset),
                             void *data, struct pan_g2_texsz *out);

/* PANVK_G2_ZS_GUARD: no discard can execute when (FAU word & mask) == 0. */
struct pan_g2_discard_guard {
   bool valid;
   uint8_t word;      /* 32-bit FAU word */
   uint16_t discards; /* discard instructions seen (also when not valid) */
   uint32_t mask;
};

/* Finds the guard of a fragment shader whose FAU layout is final. Conservative: false when a
 * discard is not under a flag test of one common word, or the shader writes the sample
 * mask. */
bool pan_nir_g2_discard_guard(struct nir_shader *nir, struct pan_g2_discard_guard *g);

bool pan_will_dump_shaders(unsigned arch);
bool pan_want_debug_info(unsigned arch);
bool pan_use_kraid(unsigned arch, mesa_shader_stage stage, bool internal);

const nir_shader_compiler_options *
pan_get_nir_shader_compiler_options(unsigned arch,
                                    mesa_shader_stage stage,
                                    bool merge_wg);

/* Inputs to the backend compiler */
struct pan_compile_inputs {
   unsigned arch;
   const struct pan_model *model;
   bool is_blend, is_blit;
   bool no_idvs;
   /* A vertex shader feeding an emulated geometry stage: leave gl_Position in clip space. The
    * viewport transform belongs to the stage that feeds the tiler, and applying it here as well
    * loses the position whenever a scale is 0 (rasterizer discard, a flat depth range). */
   bool vs_keep_clip_space;
   uint32_t view_mask;

   /* Number of colour buffers gl_FragColor broadcasts to.  Only useful for
    * OpenGL shaders, leave at 0 otherwise.
    */
   uint8_t fragcolor_nr_cbufs;

   nir_variable_mode robust_modes;
   /* Whether or not descriptor accesses should add additional robustness
    * checks. */
   bool robust_descriptors;

   /* Varying layout in memory, if known */
   const struct pan_varying_layout *varying_layout;

   /* Settings to move constants into the FAU. */
   struct {
      /* Driver-reserved range at the start of the FAU */
      uint32_t reserved;
      /* Mask of UBOs that may be moved to push constants */
      uint32_t pushable_ubos;
      /* Whether the backend may promote immediates into the FAU */
      bool promote_immediates;
      /* Rank immediate candidates by use count after reserving FAU slots. */
      bool prefer_frequent_immediates;
   } fau;
};

/* Every panfrost compilation pipeline should adhere to:
 * 1. Driver-specific early lowering
 * 2. pan_preprocess_nir()
 * 3. Descriptor lowering
 * 4. pan_postprocess_nir()
 * 5. Inline sysvals
 * 6. pan_shader_compile()
 * ONLY SYSVAL LOWERING is allowed between postprocess and shader_compile.
 * Driver-specific lowerings should be either BEFORE preprocess or BETWEEN
 * preprocess and postprocess.  Any code except sysval inlining put after
 * postprocess WILL BE NAKed.
 */
void pan_preprocess_nir(nir_shader *nir, unsigned arch);
void pan_postprocess_nir(nir_shader *nir,
                         const struct pan_compile_inputs *inputs,
                         struct pan_shader_info *info);

void pan_shader_compile(nir_shader *nir, struct pan_compile_inputs *inputs,
                        struct util_dynarray *binary,
                        struct pan_shader_info *info);

#define PAN_PRINTF_BUFFER_SIZE 16384

/* Invocations per compute workgroup every Bifrost and later GPU runs,
 * whatever the register usage.
 */
#define PAN_MAX_HW_WORKGROUP_SIZE 256

/* Any address with the top bit set is treated OOB by the hardware when
 * accessed from a shader and any reads will return zero and writes will be
 * discarded.  Using these is sometimes preferable to control-flow in the
 * shader.
 */
#define PAN_SHADER_OOB_ADDRESS (((uint64_t)1) << 63)

/* Indices for named (non-XFB) varyings that are present. These are packed
 * tightly so they correspond to a bitfield present (P) indexed by (1 <<
 * PAN_VARY_*). This has the nice property that you can lookup the buffer index
 * of a given special field given a shift S by:
 *
 *      idx = popcount(P & ((1 << S) - 1))
 *
 * That is... look at all of the varyings that come earlier and count them, the
 * count is the new index since plus one. Likewise, the total number of special
 * buffers required is simply popcount(P)
 */

enum pan_special_varying {
   PAN_VARY_GENERAL = 0,
   PAN_VARY_POSITION = 1,
   PAN_VARY_PSIZ = 2,
   PAN_VARY_PNTCOORD = 3,
   PAN_VARY_FACE = 4,
   PAN_VARY_FRAGCOORD = 5,

   /* Keep last */
   PAN_VARY_MAX,
};

/* Maximum number of attribute descriptors required for varyings. These include
 * up to MAX_VARYING source level varyings plus a descriptor each non-GENERAL
 * special varying */
#define PAN_MAX_VARYINGS (MAX_VARYING + PAN_VARY_MAX - 1)

/* Special attribute slots for vertex builtins. Sort of arbitrary but let's be
 * consistent with the blob so we can compare traces easier. */

enum { PAN_VERTEX_ID = 16, PAN_INSTANCE_ID = 17, PAN_MAX_ATTRIBUTE };

/* Architecturally, Bifrost/Valhall can address 128 FAU slots of 64-bits each.
 * In practice, the maximum number of FAU slots is limited by implementation.
 * All known Bifrost and Valhall devices limit to 64 FAU slots. Therefore the
 * maximum number of 32-bit words is 128, since there are 2 words per FAU slot.
 *
 * Midgard can push at most 92 words, so this bound suffices. The Midgard
 * compiler pushes less than this, as Midgard uses register-mapped uniforms
 * instead of FAU, preventing large numbers of uniforms to be pushed for
 * nontrivial programs.
 */
#define PAN_MAX_PUSH 256

/* Architectural invariants (Midgard and Bifrost): UBO must be <= 2^16 bytes so
 * an offset to a word must be < 2^16. There are less than 2^8 UBOs */

struct pan_ubo_relocation {
   uint16_t ubo;
   uint16_t offset;
};

union pan_fau_entry {
   struct pan_ubo_relocation relocation;
   uint32_t constant;
};

struct pan_fau_layout {
   union pan_fau_entry words[PAN_MAX_PUSH];
   BITSET_DECLARE(is_const, PAN_MAX_PUSH);

   /* FAU space reserved by the driver, in units of 32-bit words.
    * This always goes at the start of the FAU and its contents are
    * entirely up to the driver.  This range is considered is
    * neither constants nor UBO relocations for the purposes of
    * pan_fau_foreach_*().
    */
   unsigned reserved;

   /* The total number of FAU words used, including the driver
    * reserved range, constants, and UBO relocations.
    */
   unsigned count;

   /* The maximum number of FAU words available.  This is set based
    * on hardware properties.
    */
   unsigned max;
};

static inline unsigned
pan_fau_available(const struct pan_fau_layout *fau)
{
   return fau->max - fau->count;
}

static inline unsigned
pan_fau_emit_const(struct pan_fau_layout *fau, uint32_t imm)
{
   assert(fau->count < fau->max);
   fau->words[fau->count].constant = imm;
   BITSET_SET(fau->is_const, fau->count);

   return fau->count++;
}

/* Push two constants into one aligned 64-bit FAU slot (lo in the even word),
 * reusing an existing slot holding the same pair. Returns the word index of
 * lo, or -1 if the FAU is full. */
static inline int
pan_fau_emit_const_pair(struct pan_fau_layout *fau, uint32_t lo, uint32_t hi)
{
   for (unsigned i = ALIGN_POT(fau->reserved, 2); i + 1 < fau->count; i += 2) {
      if (BITSET_TEST(fau->is_const, i) && BITSET_TEST(fau->is_const, i + 1) &&
          fau->words[i].constant == lo && fau->words[i + 1].constant == hi)
         return i;
   }

   unsigned start = ALIGN_POT(fau->count, 2);
   if (start + 2 > fau->max)
      return -1;

   if (start != fau->count)
      pan_fau_emit_const(fau, 0);

   pan_fau_emit_const(fau, lo);
   pan_fau_emit_const(fau, hi);
   return start;
}

static inline unsigned
pan_fau_emit_reloc(struct pan_fau_layout *fau, struct pan_ubo_relocation reloc)
{
   assert(fau->count < fau->max);
   fau->words[fau->count].relocation = reloc;
   BITSET_CLEAR(fau->is_const, fau->count);

   return fau->count++;
}

#define pan_fau_foreach_reloc(fau, i)                                          \
   for (unsigned i = (fau)->reserved; i < (fau)->count; ++i)                   \
      if (!BITSET_TEST((fau)->is_const, i))

#define pan_fau_foreach_imm(fau, i)                                            \
   for (unsigned i = (fau)->reserved; i < (fau)->count; ++i)                   \
      if (BITSET_TEST((fau)->is_const, i))

/* Helper for searching the above. Note this is O(N) to the number of pushed
 * constants, do not run in the draw call hot path */

unsigned pan_lookup_pushed_ubo(const struct pan_fau_layout *fau,
                               unsigned ubo, unsigned offs);
int pan_lookup_pushed_imm(const struct pan_fau_layout *fau, uint32_t imm);

enum pan_varying_section {
   PAN_VARYING_SECTION_POSITION,
   PAN_VARYING_SECTION_ATTRIBS,
   /* Varyings computed on-the-fly */
   PAN_VARYING_SECTION_SPECIAL,
   PAN_VARYING_SECTION_GENERIC,
};

/* Varyings which go in PAN_VARYING_SECTION_ATTRIBS */
#define PAN_ATTRIB_VARYING_BITS                                   \
   (VARYING_BIT_PSIZ | VARYING_BIT_LAYER | VARYING_BIT_VIEWPORT | \
    VARYING_BIT_PRIMITIVE_ID)

/* Varyings which go in PAN_VARYING_SECTION_SPECIAL (Midgard only) */
#define PAN_SPECIAL_VARYING_BITS                                  \
   (VARYING_BIT_PNTC | VARYING_BIT_POS | VARYING_BIT_FACE)

/* Varyings which DO NOT go in PAN_VARYING_SECTION_GENERIC */
#define PAN_HARDWARE_VARYING_BITS                                  \
   (VARYING_BIT_POS | PAN_ATTRIB_VARYING_BITS | PAN_SPECIAL_VARYING_BITS)

struct pan_varying_slot {
   /* GLSL/SPIR-V location of the varying slot */
   gl_varying_slot location : 7;

   /* Format of the varying slot in memory
    * (really nir_alu_type, but the compiler screams at you if you don't lie) */
   unsigned alu_type : 8;
   unsigned ncomps : 3;

   enum pan_varying_section section : 2;

   /* Offset of the varying slot in the specified section of the varying
    * buffer.  For special VS outputs (see PAN_ATTRIB_VARYING_BITS), this is
    * relative to the start of the position header.  For all other varyings,
    * this is relative to the start of the varying space.  The offset will be
    * -1 if unknown (before the memory layout is built).
    */
   int offset : 12;
};
static_assert(sizeof(struct pan_varying_slot) == 4,
              "This struct has no holes");

static inline bool
pan_varying_slot_is_empty(const struct pan_varying_slot *slot)
{
   return slot->alu_type == nir_type_invalid;
}

enum ENUM_PACKED pan_varying_knowledge {
   PAN_VARYING_FORMAT_KNOWN = BITFIELD_BIT(0),
   PAN_VARYING_LAYOUT_KNOWN = BITFIELD_BIT(1),
};

/* Contains information about varyings, both their format and the physical
 * memory layout.  The format is not necessarily what is actually stored in
 * memory, but what format is in the register before the store_output, or what
 * the shader expects after a load_input.  The layout is optional and specifies
 * the exact offset in memory of each varying, its section and the size of the
 * generic buffer.  The layout is only built for the Vertex Shader and passed
 * on to the Fragment Shader if they are linked together, since the struct is
 * valid even without format or layout information, the "known" field tracks
 * what information the structure has, before accessing any format information
 * you should check with `pan_varying_layout_require_format` that it is built
 * and before accessing any layout information you should check with
 * pan_varying_layout_require_layout if it is present.
 *
 * The format and layout are not split into two different structures to avoid
 * duplicating indexing information.
 *
 * The slots are valid only up to `count`, but can also contain holes if they
 * have been dead-code-eliminated after `nir_assign_io_var_locations`.  Please
 * use `pan_varying_slot_is_empty` to check if slots are empty.  Empty slots are
 * ignored by finding functions.
 */
PRAGMA_DIAGNOSTIC_PUSH
PRAGMA_DIAGNOSTIC_ERROR(-Wpadded)
struct pan_varying_layout {
   uint8_t count;
   enum pan_varying_knowledge known;
   /* Size of the generic section, in bytes */
   uint16_t generic_size_B;

   struct pan_varying_slot slots[PAN_MAX_VARYINGS];
};
PRAGMA_DIAGNOSTIC_POP

static inline const struct pan_varying_slot *
pan_varying_layout_find_slot(const struct pan_varying_layout *layout,
                             gl_varying_slot location)
{
   for (unsigned i = 0; i < layout->count; i++) {
      if (layout->slots[i].location != location)
         continue;
      const struct pan_varying_slot *slot = &layout->slots[i];
      if (pan_varying_slot_is_empty(slot))
         break;
      return slot;
   }

   return NULL;
}

static inline const struct pan_varying_slot *
pan_varying_layout_slot_at(const struct pan_varying_layout *layout,
                           unsigned index)
{
   if (index >= layout->count)
      return NULL;

   const struct pan_varying_slot *slot = &layout->slots[index];
   if (pan_varying_slot_is_empty(slot))
      return NULL;

   return slot;
}

static inline void
pan_varying_layout_require_format(const struct pan_varying_layout *layout)
{
   assert(layout);
   if (!(layout->known & PAN_VARYING_FORMAT_KNOWN))
      assert(!"Format is required");
}

static inline void
pan_varying_layout_require_layout(const struct pan_varying_layout *layout)
{
   assert(layout);
   if (!(layout->known & PAN_VARYING_LAYOUT_KNOWN))
      assert(!"Layout is required");
}

enum pipe_format
pan_varying_format(nir_alu_type type, unsigned ncomps);

void pan_build_varying_layout_compact(struct pan_varying_layout *layout,
                                      nir_shader *nir, unsigned arch);

void pan_varying_collect_formats(struct pan_varying_layout *registry,
                                 nir_shader *nir, unsigned arch);

struct pan_shader_varying {
   gl_varying_slot location;
   enum pipe_format format;
};

struct bifrost_shader_blend_info {
   nir_alu_type type;
   uint32_t return_offset;
};

/*
 * Unpacked form of a v7 message preload descriptor, produced by the compiler's
 * message preload optimization. By splitting out this struct, the compiler does
 * not need to know about data structure packing, avoiding a dependency on
 * GenXML.
 */
struct bifrost_message_preload {
   /* Whether to preload this message */
   bool enabled;

   /* Varying to load from */
   unsigned varying_index;

   /* Register type, FP32 otherwise */
   bool fp16;

   /* Number of components, ignored if texturing */
   unsigned num_components;

   /* If texture is set, performs a texture instruction according to
    * texture_index, skip, and zero_lod. If texture is unset, only the
    * varying load is performed.
    */
   bool texture, skip, zero_lod;
   unsigned texture_index;
};

struct bifrost_shader_info {
   struct bifrost_shader_blend_info blend[8];
   nir_alu_type blend_src1_type;
   bool wait_6, wait_7;
   uint8_t g2_alpha_one;
   struct bifrost_message_preload messages[2];

   /* Whether any flat varyings are loaded. This may disable optimizations
    * that change the provoking vertex, since that would load incorrect
    * values for flat varyings.
    */
   bool uses_flat_shading;

   /* Whether there are any LD_VAR[_IMM] instructions that require varying
    * descriptors.  LD_VAR_BUF[_IMM] do not count as they only need buffer
    * descriptors to work correctly. For more details check out
    * docs/drivers/panfrost/varyings.rst
    */
   bool uses_ld_var;
};

struct midgard_shader_info {
   unsigned first_tag;
   union {
      struct {
         bool reads_raw_vertex_id;
      } vs;
   };
};

struct pan_shader_info {
   mesa_shader_stage stage;
   unsigned work_reg_count;
   unsigned tls_size;
   unsigned wls_size;

   struct pan_stats stats, stats_idvs_varying;

   /* Bit mask of preloaded registers */
   uint64_t preload;

   union {
      struct {
         bool reads_frag_coord;
         bool reads_point_coord;
         bool reads_primitive_id;
         bool reads_face;
         bool can_discard;
         bool writes_depth;
         bool writes_stencil;
         bool writes_coverage;
         bool sidefx;
         bool sample_shading;
         bool early_fragment_tests;
         /* enum gl_frag_depth_layout of the depth output */
         uint8_t depth_layout;
         bool can_early_z, can_fpk;
         bool untyped_color_outputs;
         struct {
            bool ld_tile;
            bool wait_or_tile_access_before_atest_zsemit;
            bool rasterizer_coverage_read;
            bool centroid_interpolation;
            bool varying_before_atest_zsemit;
         } hsr;
         uint32_t outputs_read;
         /* The shader has no ATEST (PAN_G2_NO_ATEST, blit shaders) */
         bool g2_no_atest;
      } fs;

      struct {
         bool writes_point_size;

         /* True if this shader needs the extended FIFO format for
          * more than just point size.
          */
         bool needs_extended_fifo;

         /* If the primary shader writes point size, the Valhall
          * driver may need a variant that does not write point
          * size. Offset to such a shader in the program binary.
          *
          * Zero if no such variant is required.
          *
          * Only used with IDVS on Valhall.
          */
         unsigned no_psiz_offset;

         /* Set if Index-Driven Vertex Shading is in use */
         bool idvs;

         /* If IDVS is used, whether a varying shader is used */
         bool secondary_enable;

         /* If a varying shader is used, the varying shader's
          * offset in the program binary
          */
         unsigned secondary_offset;

         /* If IDVS is in use, number of work registers used by
          * the varying shader
          */
         unsigned secondary_work_reg_count;

         /* If IDVS is in use, bit mask of preloaded registers
          * used by the varying shader
          */
         uint64_t secondary_preload;
      } vs;

      struct {
         /* Is it legal to merge workgroups? This is true if the
          * shader uses neither barriers nor shared memory. This
          * requires caution: if the API allows specifying shared
          * memory at launch time (instead of compile time), that
          * memory will not be accounted for by the compiler.
          *
          * Used by the Valhall hardware.
          */
         bool allow_merging_workgroups;

         /* Mask of num_workgroups components a precompiled kernel
          * reads, so dynamic dispatches know which FAU slots to patch.
          * Stays zero for shaders that are not built by panfrost_compile.
          */
         uint8_t precomp_num_workgroups_mask;

         /* Nonzero when the workgroup was larger than the hardware runs and
          * the shader was lowered to a 1D workgroup of this many invocations,
          * each doing the work of several (nir_lower_workgroup_size). It has
          * to be dispatched at this size, not the API's.
          */
         uint16_t real_workgroup_size;
         bool g2_horizontal_filter;
      } cs;
   };

   /* Does the shader contains a barrier? or (for fragment shaders) does it
    * require helper invocations, which demand the same ordering guarantees
    * of the hardware? These notions are unified in the hardware, so we
    * unify them here as well.
    */
   bool contains_barrier;
   bool separable;
   bool writes_global;
   /* panvk v15: the shader samples or loads from textures or images */
   bool reads_images;
   uint64_t outputs_written;

   /* Floating point controls that the driver should try to honour */
   bool ftz_fp16, ftz_fp32;

   /* True if the shader contains a shader_clock instruction. */
   bool has_shader_clk_instr;
   /* panvk v15, diagnostics only: the shader loads, stores or atomically
    * updates global memory (storage buffers, device addresses) */
   bool uses_global;
   /* panvk v15, diagnostics only: the shader stores to or atomically updates storage
    * buffers or device addresses (image stores are not counted) */
   bool writes_buffers;

   unsigned sampler_count;
   unsigned texture_count;
   unsigned ubo_count;
   unsigned attributes_read_count;
   unsigned attribute_count;
   uint64_t attributes_read;
   uint64_t images_used;

   struct {
      /* Bitfield of noperspective varyings, starting at VARYING_SLOT_VAR0 */
      uint32_t noperspective;

      struct pan_varying_layout formats;
   } varyings;

   /* Entries in either Fast Access Uniforms (FAU, Bifrost) or Register Mapped
    * Uniforms (for Midgard).  The driver can promote values here for faster
    * access, those can be either immediates that are not in the small_const
    * tables, or UBOs that have been promoted (or push constants, but those are
    * not written by the backend)
    */
   struct pan_fau_layout fau;

   uint32_t ubo_mask;

   union {
      struct bifrost_shader_info bifrost;
      struct midgard_shader_info midgard;
   };
};

void pan_shader_update_info(struct pan_shader_info *info, nir_shader *s,
                            unsigned arch);

uint16_t pan_to_bytemask(unsigned bytes, unsigned mask);

/* NIR passes to do some backend-specific lowering */

/*
 * Helper returning the subgroup size. Generally, this is equal to the number of
 * threads in a warp. For Midgard (including warping models), this returns 1, as
 * subgroups are not supported.
 */
static inline unsigned
pan_subgroup_size(unsigned arch)
{
   if (arch >= 9)
      return 16;
   else if (arch >= 7)
      return 8;
   else if (arch >= 6)
      return 4;
   else
      return 1;
}

/*
 * Helper returning the maximum offset in bytes (exclusive) that a LD_VAR_BUF*
 * instruction can use.
 */
static inline unsigned
pan_ld_var_buf_off_size(unsigned arch)
{
   if (arch >= 11)
      return 2048;
   else if (arch >= 9)
      return 256;
   else
      return 0;
}

/*
 * Helper extracting the table from a given handle of Valhall descriptor model.
 */
static inline unsigned
pan_res_handle_get_table(unsigned handle)
{
   unsigned table = handle >> 24;

   assert(table < 64);
   return table;
}

/*
 * Helper returning the index from a given handle of Valhall descriptor model.
 */
static inline unsigned
pan_res_handle_get_index(unsigned handle)
{
   return handle & BITFIELD_MASK(24);
}

/*
 * Helper creating an handle for Valhall descriptor model.
 */
static inline unsigned
pan_res_handle(unsigned table, unsigned index)
{
   assert(table < 64);
   assert(index < (1u << 24));

   return (table << 24) | index;
}

void pan_disassemble(FILE *fp, const void *code, size_t size, uint64_t gpu_id,
                     bool verbose);

void pan_stats_verbose_prologue(FILE *f, const char *prefix, unsigned arch,
                                const struct pan_model *model);

void pan_valhall_stats_verbose(FILE *f, const struct valhall_stats *stats,
                               const struct valhall_stats *min_stats,
                               const struct valhall_stats *max_stats,
                               unsigned tls_size);

void pan_bifrost_stats_verbose(FILE *f, const struct bifrost_stats *stats,
                               unsigned tls_size);

void pan_stats_verbose_epilogue(FILE *f, const struct pan_shader_info *info);

float pan_va_compute_alu_bound(uint8_t arch, float fma, float cvt, float sfu);

static inline unsigned
pan_max_multiview_view_count(unsigned arch)
{
   return arch >= 14 ? 16 : 8;
}

#endif /* __PAN_COMPILER_H__ */
