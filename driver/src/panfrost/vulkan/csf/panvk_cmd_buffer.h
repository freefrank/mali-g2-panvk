/*
 * Copyright © 2024 Collabora Ltd.
 * Copyright © 2025 Arm Ltd.
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_CMD_BUFFER_H
#define PANVK_CMD_BUFFER_H

#ifndef PAN_ARCH
#error "PAN_ARCH must be defined"
#endif

#include <stdint.h>

#include "genxml/cs_builder.h"

#include "panvk_cmd_desc_state.h"
#include "panvk_cmd_dispatch.h"
#include "panvk_cmd_draw.h"
#include "panvk_cmd_push_constant.h"
#include "panvk_g2_trace.h"
#include "panvk_queue.h"
#include "panvk_device.h"

#include "vk_command_buffer.h"
#include "vk_synchronization.h"

#include "util/list.h"
#include "util/perf/u_trace.h"

struct panvk_sync_scope {
   VkPipelineStageFlags2 stages;
   VkAccessFlags2 access;
};

#define MAX_RTS 8
#if PAN_ARCH >= 14
#define MAX_LAYERS_PER_TILER_DESC 256
#else
#define MAX_LAYERS_PER_TILER_DESC 8
#endif
#if PAN_ARCH == 10
#define PAN_CRC_VALID_OFFSET  0
#endif
#if PAN_ARCH >= 11
#define PAN_CRC_INIT_OFFSET  0
#define PAN_CRC_INIT_MASK    0xffff
#endif

struct panvk_cs_sync32 {
   uint32_t seqno;
   uint32_t error;
};

struct panvk_cs_sync64 {
   uint64_t seqno;
   uint32_t error;
   uint32_t pad;
};

struct panvk_cs_desc_ringbuf {
   uint64_t syncobj;
   uint64_t ptr;
   uint32_t pos;
   uint32_t pad;
};

enum panvk_incremental_rendering_pass {
   PANVK_IR_FIRST_PASS,
   PANVK_IR_MIDDLE_PASS,
   PANVK_IR_LAST_PASS,
   PANVK_IR_PASS_COUNT
};

#if PAN_ARCH >= 14
/* Framebuffer per-layer state. Keep this structure 64-byte aligned, since
 * we want the adjacent ZS_CRC_EXTENSION and RENDER_TARGET descriptors
 * aligned. */
struct panvk_fb_layer_state {
   /** GPU address to the tiler descriptor. */
   uint64_t tiler;

   /** Frame argument. */
   uint64_t frame_argument;

   /** An instance of Fragment Flags 0. */
   struct mali_fragment_flags_0_packed flags0;

   /** An instance of Fragment Flags 2. */
   struct mali_fragment_flags_2_packed flags2;

   /** Z clear value. */
   uint32_t z_clear;

   /** GPU address to the draw call descriptors. It may be 0. */
   uint64_t dcd_pointer;

   /** GPU address to the ZS_CRC_EXTENSION descriptor. It may be 0. */
   uint64_t dbd_pointer;

   /** GPU address to the RENDER_TARGET descriptors. */
   uint64_t rtd_pointer;
} __attribute__((aligned(64)));
#endif /* PAN_ARCH >= 14 */

static inline uint32_t
get_tiler_oom_handler_idx(bool has_zs_ext, uint32_t rt_count)
{
   assert(rt_count >= 1 && rt_count <= MAX_RTS);
   uint32_t idx = has_zs_ext * MAX_RTS + (rt_count - 1);
   assert(idx < 2 * MAX_RTS);
   return idx;
}

static inline uint32_t
get_fbd_size(bool has_zs_ext, uint32_t rt_count)
{
   assert(rt_count >= 1 && rt_count <= MAX_RTS);
#if PAN_ARCH >= 14
   uint32_t fbd_size = ALIGN_POT(sizeof(struct panvk_fb_layer_state), 64);
#else
   uint32_t fbd_size = pan_size(FRAMEBUFFER);
#endif
   if (has_zs_ext)
      fbd_size += pan_size(ZS_CRC_EXTENSION);
   fbd_size += pan_size(RENDER_TARGET) * rt_count;
   return fbd_size;
}

/* 512k of render descriptors that can be used when
 * VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT is set on the command buffer. */
#define RENDER_DESC_RINGBUF_SIZE (512 * 1024)

/* Helper defines to get specific fields in the tiler_oom_ctx. */
#define TILER_OOM_CTX_FIELD_OFFSET(_name)                                      \
   offsetof(struct panvk_cs_subqueue_context, tiler_oom_ctx._name)

struct panvk_cs_timestamp_query {
   struct cs_single_link_list_node node;
   uint64_t reports;
   uint64_t avail;
};

struct panvk_cs_occlusion_query {
   struct cs_single_link_list_node node;
   uint64_t syncobj;
};

struct panvk_cs_subqueue_context {
   uint64_t syncobjs;
#if PAN_ARCH == 10
   /* must follow syncobjs immediately for cs_load_to */
   uint32_t iter_sb;
#else
   uint32_t pad;
#endif
   uint32_t last_error;
   uint64_t reg_dump_addr;
   struct {
      struct panvk_cs_desc_ringbuf desc_ringbuf;
      uint64_t tiler_heap;
      uint64_t geom_buf;
      struct cs_single_link_list oq_chain;
      /* Timestamp queries that need to happen after the current rp. */
      struct cs_single_link_list ts_chain;
      struct cs_single_link_list ts_done_chain;
      /* Fields used to pass layer count information from primary cmdbufs to
       * secondary cmdbufs. */
#if PAN_ARCH >= 14
      uint32_t layer_count;
#else
      uint32_t td_count;
      uint32_t last_td_fullscreen_tiler_flags;
#endif
      /* v15: the scoreboard entry the draws of the render pass use, for what goes to one of its
       * own in between (g2_run_fs_preamble()). */
      uint32_t g2_tiling_sb;
   } render;
   struct {
      uint32_t counter;
      /* Base pointer to regular FBD for layer 0 */
      uint64_t layer_fbd_ptr;
      /* Pointer to scratch FBD used in the event of IR */
      uint64_t ir_scratch_fbd_ptr;
      /* FBD+DBD+RTDs IR descs to be copied to the scratch FBD when
       * IR is triggered.
       */
      uint64_t ir_descs[PANVK_IR_PASS_COUNT];
      uint32_t td_count;
      uint32_t layer_count;

      /* Spill target and final regular target can differ for
       * the same RT index and point to two different images. For CRC tracking,
       * we need to store two CRC header addresses, one for the regular and one
       * for the spill. */
      uint32_t crc_header_addr_count;
      uint64_t crc_header_addrs[PAN_MAX_RTS * 2];
   } tiler_oom_ctx;
   struct {
      struct {
         uint64_t cs;
      } tracebuf;
   } debug;
   /* Non-zero when draws should execute, zero when they should be
    * skipped. Written by the primary before cs_call, read by inherited
    * secondaries at each draw/dispatch.
    */
   uint32_t cond_render_flag;
} __attribute__((aligned(64)));

struct panvk_cache_flush_info {
   enum mali_cs_flush_mode l2;
   enum mali_cs_flush_mode lsc;
   enum mali_cs_other_flush_mode others;
};

/* Execute CRC state updates on a destination subqueue when possible.
 * Fall back to compute when the destination scope maps to no subqueue.
 */
static inline enum panvk_subqueue_id
panvk_crc_exec_subqueue(uint32_t dst_mask)
{
   return dst_mask ? u_bit_scan(&dst_mask) : PANVK_SUBQUEUE_COMPUTE;
}

struct panvk_cs_crc_deps {
   const uint64_t *addrs;
   uint32_t count;
   uint32_t src_subqueue_mask;
   uint32_t dst_subqueue_mask;
};

struct panvk_cs_deps {
   bool needs_fb_barrier;

   struct {
      uint32_t wait_sb_mask;
      struct panvk_cache_flush_info cache_flush;
   } src[PANVK_SUBQUEUE_COUNT];

   struct {
      uint32_t wait_subqueue_mask;
      bool conditional;
      enum mali_cs_condition cond;
      struct cs_index cond_value;
   } dst[PANVK_SUBQUEUE_COUNT];

   /* Scoreboards a subqueue's barrier signal waits on asynchronously
    * (PANVK_G2_IRD bit 4), instead of waiting for them in the command stream
    * first. */
   uint32_t g2_signal_defer_sb[PANVK_SUBQUEUE_COUNT];
   /* PANVK_G2_IRD bit 5: the read-only cache invalidation such a signal still needs, issued
    * on the same scoreboards before it: g2_defer_flush_sb, once it is. The signal then waits for
    * the invalidation instead. */
   enum mali_cs_other_flush_mode g2_defer_others[PANVK_SUBQUEUE_COUNT];
   uint32_t g2_defer_flush_sb[PANVK_SUBQUEUE_COUNT];
   /* The fragment subqueue invalidates the read-only caches once its jobs are done, for vertex or
    * compute work that reads what they wrote, whether or not the access masks ask for it.
    * add_cs_deps() has it in src[].cache_flush as well, g2_frag_others is what that was before. */
   bool g2_frag_inv;
   enum mali_cs_other_flush_mode g2_frag_others;

   struct panvk_cs_crc_deps crc;
};

enum panvk_sb_ids {
   PANVK_SB_LS = 0,
   PANVK_SB_IMM_FLUSH = 0,
   PANVK_SB_DEFERRED_SYNC = 1,
   PANVK_SB_DEFERRED_FLUSH = 2,
   PANVK_SB_ITER_START = 3,
   PANVK_SB_ITER_COUNT = 5,
};

#define SB_IMM_MASK     0
#define SB_MASK(nm)     BITFIELD_BIT(PANVK_SB_##nm)
#define SB_ID(nm)       PANVK_SB_##nm
#define SB_ITER(x)      (PANVK_SB_ITER_START + (x))
#define SB_WAIT_ITER(x) BITFIELD_BIT(PANVK_SB_ITER_START + (x))

/* We use different resource registers for different types of compute shader
 * dispatch, to avoid dirtying all the registers when switching from one to
 * the other */
#define PANVK_COMPUTE_SRT     MALI_COMPUTE_SR_SRT_0
#define PANVK_COMPUTE_FAU     MALI_COMPUTE_SR_FAU_0
#define PANVK_COMPUTE_SPD     MALI_COMPUTE_SR_SPD_0
#define PANVK_COMPUTE_TSD     MALI_COMPUTE_SR_TSD_0
#define PANVK_COMPUTE_RES_SEL cs_shader_res_sel(0, 0, 0, 0)

#define PANVK_PRECOMP_SRT     MALI_COMPUTE_SR_SRT_1
#define PANVK_PRECOMP_FAU     MALI_COMPUTE_SR_FAU_1
#define PANVK_PRECOMP_SPD     MALI_COMPUTE_SR_SPD_1
#define PANVK_PRECOMP_TSD     MALI_COMPUTE_SR_TSD_1
#define PANVK_PRECOMP_RES_SEL cs_shader_res_sel(1, 1, 1, 1)

enum panvk_cs_regs {
   /* RUN_IDVS staging regs. */
   PANVK_CS_REG_RUN_IDVS_SR_START = 0,

#if PAN_ARCH >= 12
   PANVK_CS_REG_RUN_IDVS_SR_END = 65,
#elif PAN_ARCH == 11
   PANVK_CS_REG_RUN_IDVS_SR_END = 63,
#else
   PANVK_CS_REG_RUN_IDVS_SR_END = 60,
#endif

#if PAN_ARCH >= 14
   /* RUN_FRAGMENT2 staging regs.
    * SW ABI:
    * - r58:59 contain the pointer to the first tiler descriptor. This is
    *   needed to gather completed heap chunks after a run_fragment2.
    */
   PANVK_CS_REG_RUN_FRAGMENT_SR_START = 0,
   PANVK_CS_REG_RUN_FRAGMENT_SR_END = 55,
   PANVK_CS_REG_TILER_DESC_PTR = 58,

   /* RUN_FRAGMENT2 RW staging regs. The rest are initialized to zero at
    * command stream initialization, and should never be touched again.
    * FLAGS_3 and the IRD buffer pointers (r5-r27) are set per pass when
    * PANVK_G2_IRD is enabled. */
   PANVK_CS_REG_RUN_FRAGMENT_SR_RANGE_0_START = 5,
   PANVK_CS_REG_RUN_FRAGMENT_SR_RANGE_0_END = 47,
   PANVK_CS_REG_RUN_FRAGMENT_SR_RANGE_1_START = 52,
   PANVK_CS_REG_RUN_FRAGMENT_SR_RANGE_1_END = 52,
   PANVK_CS_REG_RUN_FRAGMENT_SR_RANGE_2_START = 54,
   PANVK_CS_REG_RUN_FRAGMENT_SR_RANGE_2_END = 55,
#else
   /* RUN_FRAGMENT staging regs.
    * SW ABI:
    * - r58:59 contain the pointer to the first tiler descriptor. This is
    *   needed to gather completed heap chunks after a run_fragment.
    */
   PANVK_CS_REG_RUN_FRAGMENT_SR_START = 38,
   PANVK_CS_REG_RUN_FRAGMENT_SR_END = 46,
   PANVK_CS_REG_TILER_DESC_PTR = 58,

   /* RUN_FRAGMENT RW staging regs. The rest are initialized to zero at
    * command stream initialization, and should never be touched again. */
   PANVK_CS_REG_RUN_FRAGMENT_SR_RANGE_0_START = 0,
   PANVK_CS_REG_RUN_FRAGMENT_SR_RANGE_0_END = 43,
#endif

   /* RUN_COMPUTE staging regs. */
   PANVK_CS_REG_RUN_COMPUTE_SR_START = 0,
   PANVK_CS_REG_RUN_COMPUTE_SR_END = 39,

   /* Range of registers that can be used to store temporary data on
    * all queues. Note that some queues have extra space they can use
    * as scratch space.*/
   PANVK_CS_REG_SCRATCH_START = 66,

   /* On v12+, we have 128 registers so that gives us way more space to work with */
#if PAN_ARCH >= 12
   PANVK_CS_REG_SCRATCH_END = 115,

   /* Driver context. */
   PANVK_CS_REG_PROGRESS_SEQNO_START = 116,
   PANVK_CS_REG_PROGRESS_SEQNO_END = 121,
   PANVK_CS_REG_SUBQUEUE_CTX_START = 122,
   PANVK_CS_REG_SUBQUEUE_CTX_END = 123,
#else
   PANVK_CS_REG_SCRATCH_END = 83,

   /* Driver context. */
   PANVK_CS_REG_PROGRESS_SEQNO_START = 84,
   PANVK_CS_REG_PROGRESS_SEQNO_END = 89,
   PANVK_CS_REG_SUBQUEUE_CTX_START = 90,
   PANVK_CS_REG_SUBQUEUE_CTX_END = 91,
#endif
};

#define CS_REG_SCRATCH_COUNT                                                   \
   (PANVK_CS_REG_SCRATCH_END - PANVK_CS_REG_SCRATCH_START + 1)

static inline struct cs_index
cs_scratch_reg_tuple(struct cs_builder *b, unsigned start, unsigned count)
{
   assert(start + count <= CS_REG_SCRATCH_COUNT);
   return cs_reg_tuple(b, PANVK_CS_REG_SCRATCH_START + start, count);
}

static inline struct cs_index
cs_scratch_reg32(struct cs_builder *b, unsigned reg)
{
   return cs_scratch_reg_tuple(b, reg, 1);
}

static inline struct cs_index
cs_scratch_reg64(struct cs_builder *b, unsigned reg)
{
   assert(reg % 2 == 0);
   return cs_scratch_reg_tuple(b, reg, 2);
}

static inline struct cs_index
cs_subqueue_ctx_reg(struct cs_builder *b)
{
   return cs_reg64(b, PANVK_CS_REG_SUBQUEUE_CTX_START);
}

static inline void PRINTFLIKE(2, 3)
   cs_debug_string(struct cs_builder *b, const char *format, ...)
{
   if (PANVK_DEBUG(DUMP) || PANVK_DEBUG(TRACE)) {
      char string_buf[CS_DBG_STR_MAX_LEN];

      va_list ap;
      va_start(ap, format);
      vsnprintf(string_buf, sizeof(string_buf), format, ap);
      va_end(ap);

      cs_dbg_str(b, string_buf);
   }
}

static inline struct cs_index
cs_progress_seqno_reg(struct cs_builder *b, enum panvk_subqueue_id subqueue)
{
   assert(PANVK_CS_REG_PROGRESS_SEQNO_START + (subqueue * 2) <
          PANVK_CS_REG_PROGRESS_SEQNO_END);
   return cs_reg64(b, PANVK_CS_REG_PROGRESS_SEQNO_START + (subqueue * 2));
}

struct panvk_cs_reg_upd_context {
   reg_perm_cb_t reg_perm;
   struct panvk_cs_reg_upd_context *next;
};

struct panvk_cs_state {
   struct cs_builder builder;

   /* Used to debug register writes in invalid contexts. */
   struct {
      struct panvk_cs_reg_upd_context *upd_ctx_stack;
      reg_perm_cb_t base_perm;
   } reg_access;

   /* Sync point relative to the beginning of the command buffer.
    * Needs to be offset with the subqueue sync point. */
   int32_t relative_sync_point;

   struct cs_tracing_ctx tracing;
};

static inline struct panvk_cs_reg_upd_context *
panvk_cs_reg_ctx_push(struct cs_builder *b,
                      struct panvk_cs_reg_upd_context *ctx,
                      reg_perm_cb_t reg_perm)
{
   struct panvk_cs_state *cs_state =
      container_of(b, struct panvk_cs_state, builder);

   ctx->reg_perm = reg_perm;
   ctx->next = cs_state->reg_access.upd_ctx_stack;
   cs_state->reg_access.upd_ctx_stack = ctx;
   return ctx;
}

static inline void
panvk_cs_reg_ctx_pop(struct cs_builder *b, struct panvk_cs_reg_upd_context *ctx)
{
   struct panvk_cs_state *cs_state =
      container_of(b, struct panvk_cs_state, builder);

   assert(cs_state->reg_access.upd_ctx_stack == ctx);

   cs_state->reg_access.upd_ctx_stack = ctx->next;
}

struct panvk_cs_reg_range {
   unsigned start;
   unsigned end;
};

#define PANVK_CS_REG_RANGE(__name)                                             \
   {                                                                           \
      .start = PANVK_CS_REG_##__name##_START,                                  \
      .end = PANVK_CS_REG_##__name##_END,                                      \
   }

#define panvk_cs_reg_blacklist(__name, ...)                                    \
   static inline enum cs_reg_perm panvk_cs_##__name##_reg_perm(                \
      struct cs_builder *b, unsigned reg)                                      \
   {                                                                           \
      const struct panvk_cs_reg_range ranges[] = {                             \
         __VA_ARGS__,                                                          \
      };                                                                       \
                                                                               \
      for (unsigned i = 0; i < ARRAY_SIZE(ranges); i++) {                      \
         if (reg >= ranges[i].start && reg <= ranges[i].end)                   \
            return CS_REG_RD;                                                  \
      }                                                                        \
                                                                               \
      return CS_REG_RW;                                                        \
   }

panvk_cs_reg_blacklist(vt, PANVK_CS_REG_RANGE(RUN_IDVS_SR),
                       PANVK_CS_REG_RANGE(PROGRESS_SEQNO),
                       PANVK_CS_REG_RANGE(SUBQUEUE_CTX));
panvk_cs_reg_blacklist(frag, PANVK_CS_REG_RANGE(RUN_FRAGMENT_SR),
                       PANVK_CS_REG_RANGE(PROGRESS_SEQNO),
                       PANVK_CS_REG_RANGE(SUBQUEUE_CTX));
panvk_cs_reg_blacklist(compute, PANVK_CS_REG_RANGE(RUN_COMPUTE_SR),
                       PANVK_CS_REG_RANGE(PROGRESS_SEQNO),
                       PANVK_CS_REG_RANGE(SUBQUEUE_CTX));

#define panvk_cs_reg_whitelist(__name, ...)                                    \
   static inline enum cs_reg_perm panvk_cs_##__name##_reg_perm(                \
      struct cs_builder *b, unsigned reg)                                      \
   {                                                                           \
      const struct panvk_cs_reg_range ranges[] = {                             \
         __VA_ARGS__,                                                          \
      };                                                                       \
                                                                               \
      for (unsigned i = 0; i < ARRAY_SIZE(ranges); i++) {                      \
         if (reg >= ranges[i].start && reg <= ranges[i].end)                   \
            return CS_REG_RW;                                                  \
      }                                                                        \
                                                                               \
      return CS_REG_RD;                                                        \
   }

#define panvk_cs_reg_upd_ctx(__b, __name)                                      \
   for (struct panvk_cs_reg_upd_context __reg_upd_ctx,                         \
        *reg_upd_ctxp = panvk_cs_reg_ctx_push(__b, &__reg_upd_ctx,             \
                                              panvk_cs_##__name##_reg_perm);   \
        reg_upd_ctxp;                                                          \
        panvk_cs_reg_ctx_pop(__b, &__reg_upd_ctx), reg_upd_ctxp = NULL)

panvk_cs_reg_whitelist(progress_seqno, PANVK_CS_REG_RANGE(PROGRESS_SEQNO));
#define cs_update_progress_seqno(__b) panvk_cs_reg_upd_ctx(__b, progress_seqno)

panvk_cs_reg_whitelist(compute_ctx, PANVK_CS_REG_RANGE(RUN_COMPUTE_SR));
#define cs_update_compute_ctx(__b) panvk_cs_reg_upd_ctx(__b, compute_ctx)

#if PAN_ARCH >= 14
#define PANVK_RUN_FRAG_SR_WHITELIST_RANGES                                     \
   PANVK_CS_REG_RANGE(RUN_FRAGMENT_SR_RANGE_0),                                \
      PANVK_CS_REG_RANGE(RUN_FRAGMENT_SR_RANGE_1),                             \
      PANVK_CS_REG_RANGE(RUN_FRAGMENT_SR_RANGE_2)
#else
#define PANVK_RUN_FRAG_SR_WHITELIST_RANGES                                     \
   PANVK_CS_REG_RANGE(RUN_FRAGMENT_SR_RANGE_0)
#endif

panvk_cs_reg_whitelist(frag_ctx, PANVK_RUN_FRAG_SR_WHITELIST_RANGES);
#define cs_update_frag_ctx(__b) panvk_cs_reg_upd_ctx(__b, frag_ctx)

panvk_cs_reg_whitelist(vt_ctx, PANVK_CS_REG_RANGE(RUN_IDVS_SR));
#define cs_update_vt_ctx(__b) panvk_cs_reg_upd_ctx(__b, vt_ctx)

panvk_cs_reg_whitelist(cmdbuf_regs, {PANVK_CS_REG_RUN_IDVS_SR_START,
                                     PANVK_CS_REG_SCRATCH_END});
#define cs_update_cmdbuf_regs(__b) panvk_cs_reg_upd_ctx(__b, cmdbuf_regs)

struct panvk_tls_state {
   struct pan_ptr desc;
   uint64_t empty_compute_tsd;
   struct pan_tls_info info;
   unsigned max_wg_count;
#if PAN_ARCH == 15
   unsigned patch_count;
   struct mali_local_storage_packed *patch[16];
#endif
};

struct panvk_cond_render_state {
   bool enabled;
   bool inherited;
   uint64_t addr;
   enum mali_cs_condition exec_cond;
};

/* Workgroup local storage blocks handed out to compute dispatches of one
 * command buffer. A block is busy from the dispatch that took it until a
 * barrier waits on every compute iterator scoreboard; after that wait no
 * earlier dispatch can still run, so later dispatches may take the block
 * again. Without this, each dispatch held its own block (27 MiB on XRing O3
 * for 1 MiB per core) until the command buffer was reset. */
#define PANVK_WLS_CACHE_SIZE 32

struct panvk_wls_block {
   uint64_t gpu;
   uint32_t size;
   bool busy;
};

struct panvk_wls_cache {
   struct panvk_wls_block blocks[PANVK_WLS_CACHE_SIZE];
   uint32_t count;
   uint64_t active_bytes;
   /* Device WLS slots (panvk_device::wls) taken since the last barrier that
    * waited on all compute iterators. */
   uint32_t shared_busy;
};

/* PANVK_G2_VT_TRACK, see panvk_g2_track.h. all: every address. */
#define G2_TRACK_RANGES 48
struct g2_ranges {
   bool all;
   /* Whether it overlaps a buffer of panvk_device::g2_bufs[k], as of generation buf_gen[k]. */
   bool buf_hit[2];
   uint32_t buf_gen[2];
   uint32_t count;
   /* Entry the last add from this part of memory landed in; the same buffers come back draw
    * after draw. */
   uint8_t hint[16];
   struct {
      uint64_t lo, hi;
   } r[G2_TRACK_RANGES];
};

/* Per subqueue the vertex/tiler subqueue can depend on: what it wrote (w) and touched at all (a),
 * [0] before the last barrier the vertex/tiler subqueue has to wait at, [1] since. pend: the
 * subqueues such a wait is outstanding for. Index 0, the vertex/tiler subqueue itself, holds the
 * memory of the images render passes write. */
enum g2_early {
   G2_EARLY_BUILDER = 1,   /* recorded outside of render passes */
   G2_EARLY_SIGNAL = 2,    /* another subqueue relies on the waits left pending */
   G2_EARLY_SHADER = 4,    /* a vertex shader that may read anything */
   G2_EARLY_RESUME = 8,
   G2_EARLY_SECONDARY = 16,
};
struct g2_track {
   uint32_t pend;
   /* Where the compute subqueue stood after the last thing recorded on it that said what it
    * writes: elsewhere means something did not. */
   uintptr_t compute_pos;
   /* What is being recorded on the compute subqueue touches nothing a shader can. */
   bool own_compute;
   bool compute_buffers_tracked;
   /* PANVK_G2_VT_ASYNC: a vertex shader may have written memory since the vertex/tiler subqueue
    * last waited for all of its own work. */
   bool vt_wrote;
   /* And: a barrier let that subqueue go on, or earlier command buffers may have. */
   bool vt_open;
   /* What the waits of the compute subqueue stand for beyond the subqueue they are on
    * (g2_track_stand_in()). vt_new: draws were recorded since the last barrier that made it wait
    * for the vertex/tiler subqueue. cf_for_vt: its deferred wait on the fragment subqueue is the
    * only one for some of them. cv_for_frag: the same the other way round. */
   bool vt_new, cf_for_vt, cv_for_frag;
   /* What the compute subqueue did is listed in [0] below by a barrier that made the
    * vertex/tiler subqueue wait for another one: the wait on that stands for it. */
   bool c_through;
   /* Bit 6: the vertex/tiler subqueue leaves the waits still pending at the end of this command
    * buffer to the submission of the next ones, and those for work of earlier command buffers to
    * its own (g2_carry_waits() in panvk_vX_gpu_queue.c). open: the subqueues it has not waited
    * for yet in this command buffer. What it did while one was open decides then: early_all for
    * anything (why, as enum g2_early bits), early_w when a shader wrote memory, early_img for the
    * images vertex shaders read. Buffers it may always have read. */
   bool carry, early_w;
   /* PANVK_G2_SEC_TRACK: a secondary command buffer that goes on with a render pass keeps the
    * lists of this structure like a primary with carry set, starting from nothing. sec_ok, once it
    * has ended: it gave no sync point and waited for none, so what executes it can leave its own
    * waits pending across it (g2_sec_waits()). sec_no_compute: nor did it use the compute
    * subqueue. */
   bool sec, sec_ok, sec_no_compute;
   uint8_t early_all;
   uint32_t open;
   struct g2_ranges early_img;
   /* Bit 10: the buffers those draws read are listed as well (early_r), so only work that wrote
    * them holds the command buffer back. early_r_all: some were not known, or too many draws to
    * list; early_global: a vertex shader read through a device address. */
   bool early_r_all, early_global;
   uint32_t early_r_draws;
   struct g2_ranges early_r;
   struct g2_ranges w[PANVK_SUBQUEUE_COUNT][2], a[PANVK_SUBQUEUE_COUNT][2];
   /* Bit 11: fragment work the compute subqueue has not waited for, what it wrote (cw) and all it
    * touched (ca), render pass attachments included: [0] up to the sync point the deferred wait
    * of the compute subqueue on it stands for, [1] since. cv: what the vertex shaders of draws read
    * that shade their varyings when the fragment subqueue gets to them. */
   struct g2_ranges cw[2], ca[2], cv[2];
   /* Bit 12: ca lists the images fragment shaders sample as well, cp all the vertex/tiler half of
    * those draws reads, images included. ci_unknown: some of the images are not known. */
   struct g2_ranges cp[2];
   bool ci_unknown[2];
   /* PANVK_G2_VT_ASYNC bit 2: what the vertex/tiler half of draws read that the compute subqueue
    * has not waited for, in the same two parts. */
   struct g2_ranges vr[2];
};

/* PANVK_G2_VT_TRACK bit 14: compute work since the compute subqueue last waited for all of its
 * own, what it wrote (w) and all it touched (a), [0] up to the last barrier that asked for that
 * wait, [1] since. global: some of it reads through device addresses. */
struct g2_cc {
   /* The wait is still to come. */
   bool pending;
   /* What is being recorded does not need it. */
   bool pass;
   bool global[2];
   struct g2_ranges w[2], a[2], flushed_stores[2];
};

/* What panvk_device::g2_views last said about the textures of draws, by the address of their
 * surfaces: no lock and no hash table for those that come back draw after draw. Kept when the
 * command buffer is reset, valid as long as gen is the table's. */
struct panvk_g2_view_cache {
   uint32_t gen;
   /* panvk_device::g2_views.memo if this command buffer uses it */
   struct panvk_g2_view_memo *memo;
   struct {
      uint64_t key, lo, hi;
   } e[64];
};

struct panvk_cmd_buffer {
   struct vk_command_buffer vk;
   VkCommandBufferUsageFlags flags;
   struct panvk_pool cs_pool;
   struct panvk_pool desc_pool;
   struct panvk_pool tls_pool;
   /* Block of panvk_device::wls.tls this command buffer was finished with */
   struct panvk_priv_bo *tls_bo;
   struct panvk_wls_cache wls;
   struct list_head push_sets;
   struct panvk_g2_view_cache g2_view_cache;

   struct {
      struct u_trace uts[PANVK_SUBQUEUE_COUNT];
   } utrace;

   struct {
      struct panvk_cmd_graphics_state gfx;
      struct panvk_cmd_compute_state compute;
      struct panvk_push_constant_state push_constants;
      struct panvk_cs_state cs[PANVK_SUBQUEUE_COUNT];
      struct panvk_tls_state tls;
      bool contains_timestamp_queries;
      /* A timestamp was deferred to the end of a render pass (written inside
       * one, covering the fragment subqueue), here or in an executed
       * secondary: only then can render.ts_chain hold nodes. */
      bool deferred_timestamps;
      bool uses_poly_heap;

      /* PANVK_G2_IMPORT_CLEAN: the last ranges cleaned for this command buffer, not cleaned again for its
       * next draws. */
      struct {
         uint64_t addr[4];
         uint64_t size[4];
         uint32_t next;
      } g2_import_cleaned;

      /* Diagnostics: draws and distinct fragment shaders (binary size, work
       * registers) in the current render pass, printed at its end. */
      struct {
         uint32_t draws, nfs;
         uint64_t verts;
         uint32_t fs_bytes[4];
         uint16_t fs_regs[4];
      } g2_passlog;

#if PAN_ARCH == 15
      /* PANVK_G2_EMPTY_CLEAR bit 1: a pass that only cleared a whole swapchain image was not
       * run; the next pass loading the image whole clears it instead, or the clear is
       * issued before anything else can see the image. */
      struct {
         struct panvk_image *img;
         uint32_t level, layer;
         uint32_t color[4];
         bool flushing;
      } g2_pending_clear;
      /* Layouts of the colour attachments of the current pass. */
      VkImageLayout g2_rt_layout[MAX_RTS];
#endif

      /* The last barrier, so a barrier right after it (nothing emitted on any
       * subqueue in between) can skip cache flushes it already did. */
      struct {
         bool valid;
         uintptr_t pos[PANVK_SUBQUEUE_COUNT];
         uint16_t self_wait[PANVK_SUBQUEUE_COUNT];
         struct panvk_cache_flush_info flush[PANVK_SUBQUEUE_COUNT];
      } g2_last_barrier;

      /* PANVK_G2_QUIET_SKIP. Per subqueue: the builder position after the
       * last barrier, if nothing but barrier waits was emitted on it since
       * its last signal (0 otherwise), that signal's sync point, and the
       * scoreboard wait and cache flush that came before it. waited[i][j] is
       * the highest sync point of j that i has waited for. */
      struct {
         uintptr_t pos[PANVK_SUBQUEUE_COUNT];
         int32_t point[PANVK_SUBQUEUE_COUNT];
         uint32_t sb[PANVK_SUBQUEUE_COUNT];
         /* The same with what only the signal waited for. */
         uint32_t signal_sb[PANVK_SUBQUEUE_COUNT];
         struct panvk_cache_flush_info flush[PANVK_SUBQUEUE_COUNT];
         int32_t waited[PANVK_SUBQUEUE_COUNT][PANVK_SUBQUEUE_COUNT];
      } g2_quiet;

      /* Cross-subqueue waits that barriers deferred (PANVK_G2_LAZY_WAITS):
       * per waiting subqueue, the source subqueues, their relative sync
       * points at the barrier and the cache flush to redo after waiting.
       * Compute waits until it records anything; the vertex/tiler subqueue
       * defers only its wait on the fragment subqueue, until a draw could
       * observe fragment output or it records anything outside a render
       * pass. */
      struct {
         uint32_t mask[PANVK_SUBQUEUE_COUNT];
         int32_t sync_point[PANVK_SUBQUEUE_COUNT][PANVK_SUBQUEUE_COUNT];
         struct panvk_cache_flush_info flush[PANVK_SUBQUEUE_COUNT];
         bool in_render;
         /* barrier and flush code touching the builders themselves */
         bool suppress;
         /* set around plain CmdPipelineBarrier2 barriers, the only ones that
          * defer */
         bool allow;
         /* Fragment shaders with storage writes recorded before / after the
          * last barrier the vertex/tiler wait was deferred at. */
         bool fs_storage_before, fs_storage_after;
         /* Diagnostics: fragment shaders with any global memory access, before / after the
          * last barrier the vertex/tiler wait was deferred at, and with stores / any access
          * before / after the last one the compute wait was deferred at. */
         bool fs_global_before, fs_global_after;
         bool cfs_w_before, cfs_w_after, cfs_g_before, cfs_g_after;
         /* PANVK_G2_SKIP_CLEAN_SITES: the draw emitting the wait needs it anyway */
         bool keep_clean;
         /* PANVK_G2_VT_TRACK bit 1: whoever the barrier being recorded makes wait for the
          * vertex/tiler subqueue waits for the other two at this barrier itself, so the signal
          * need not stand for waits the vertex/tiler subqueue has not done yet. */
         bool vt_signal_covered;
         /* The same for waits earlier command buffers left to their successors. */
         bool vt_open_covered;
         /* Diagnostics: a dispatch writing buffers was recorded since the vertex/tiler
          * subqueue last emitted a wait on the compute subqueue. */
         bool cs_wbuf;
         /* Diagnostics: the vertex/tiler subqueue emitted a wait on the compute subqueue
          * in this command buffer already. */
         bool vtc_seen;
         /* PANVK_G2_QUIET_SKIP deferred vertex/tiler waits, which a render
          * pass has to emit before it starts. */
         bool vt_any;
         bool owed_frag;
         uintptr_t compute_pos;
      } g2_lazy;

      /* PANVK_G2_BARRIER_SB: tokens in the shared scoreboard entry of an ordered pair of
       * subqueues. out[src][dst]: put there by src, not taken by dst yet. tok_point[src][dst]:
       * the relative sync point of src the newest one stands for. covered[dst][src]: the sync
       * point of src that dst has waited up to. partial: pairs (src * 3 + dst) whose newest token
       * only waited for part of what src did (g2_partial_signal()): it stands for no more than
       * the older ones, and tok_point stays what it was. */
      struct {
         uint16_t out[PANVK_SUBQUEUE_COUNT][PANVK_SUBQUEUE_COUNT];
         int32_t tok_point[PANVK_SUBQUEUE_COUNT][PANVK_SUBQUEUE_COUNT];
         int32_t covered[PANVK_SUBQUEUE_COUNT][PANVK_SUBQUEUE_COUNT];
         uint16_t partial;
         /* PANVK_G2_SBW_PARTIAL: the point of each token not taken yet, oldest at head, and
          * the defer slots of every token put in the entry in this command buffer. */
         int32_t fifo[PANVK_SUBQUEUE_COUNT][PANVK_SUBQUEUE_COUNT][16];
         uint8_t head[PANVK_SUBQUEUE_COUNT][PANVK_SUBQUEUE_COUNT];
         uint16_t slots[PANVK_SUBQUEUE_COUNT][PANVK_SUBQUEUE_COUNT];
         /* inside emit_barrier_csf(), which records builder positions itself */
         uint32_t in_barrier;
         /* g2_poly_throttle(): draws with a geometry shader so far, and whether the vertex/tiler
          * subqueue owes the compute one a token for them. */
         uint32_t poly_draws;
         bool poly_out;
      } g2_sbw;

      /* PANVK_G2_PROMO_REUSE: bumped by every dependency, so memory a draw's promoted words
       * come from can only have been written in between if this changed. */
      uint32_t g2_write_gen;
      /* The last promoted copy of each stage (0 vertex, 1 fragment): which shader, the
       * source of each run, and the uniform block it went to. */
      struct {
         const void *shader;
         uint32_t gen;
         uint64_t fau;
         uint64_t ptrs[96];
         uint32_t words[96];
      } g2_promo_last[2];

      /* PANVK_G2_IRD. */
      struct {
         /* A fragment job was recorded in this command buffer. */
         bool started;
         /* The fragment job being recorded lists its outputs as IRD buffers:
          * cur[0..cur_n). */
         bool cur_ok;
         uint8_t cur_n;
         uint64_t cur[11];
         /* set_jobs fragment jobs were recorded since the fragment subqueue
          * last drained or ran a job with IRD tile writeback wait; all of
          * them wrote exactly set[0..set_n) with IRD buffers unless
          * set_mixed. */
         bool set_any, set_mixed;
         uint8_t set_n;
         uint32_t set_jobs;
         uint64_t set[11];
         /* The CRCs written since the fragment subqueue last drained, through jobs with IRD tile
          * writeback wait as well: that does not order the CRC reads. crc_any: more than fit. */
         bool crc_any;
         uint8_t crc_n;
         uint64_t crc[6];
         /* What the job being recorded does about owed: nothing to order,
          * rely on IRD, IRD tile writeback wait, or drain first. */
         enum { G2_IRD_NONE, G2_IRD_SKIP, G2_IRD_WB, G2_IRD_DRAIN } decision;
         /* The fragment subqueue may have work in flight that IRD doesn't
          * order: fragment jobs without IRD buffers, fragment shader stores,
          * or work of an earlier or secondary command buffer. Cleared when a
          * barrier drains the fragment subqueue. */
         bool need_drain;
         /* A barrier dropped the fragment self-wait since the last fragment
          * job, which has to drain itself unless it has IRD buffers. Stays set after a job that
          * did without a wait (G2_IRD_SKIP): one that writes something else may still need it. */
         bool owed;
         /* IRD does not order the job being recorded after the ones before it: it reads its
          * targets outside the tile, or its shaders write memory. */
         bool force_drain;
         /* One of the set_jobs jobs samples a target it stores, in any tile: IRD orders that after
          * the jobs before it, but not what a later job writes to the target after the read. */
         bool set_self;
      } g2_ird;

      /* The attachments of the render pass being recorded that its layouts let shaders sample,
       * [0] colour, [1] depth and stencil, and which of the two a draw has sampled (or may have,
       * where that is not known). */
      struct {
         struct g2_ranges att[2];
         uint8_t read;
         uint8_t want;
      } g2_self;

      /* g2_bda_push_widen_dst(): subqueues the vertex/tiler subqueue has waited for at a
       * barrier since work that can write a buffer was last recorded on them (compute
       * dispatches, fragment shaders that store, query result copies, secondary command
       * buffers). Zero at the start: nothing is known about earlier command buffers. */
      uint8_t g2_vt_synced;
      /* g2_vt_relay(): per subqueue, those whose buffer writes its later work comes after by way of
       * a barrier the vertex/tiler subqueue had no part in, and has not waited for since. */
      uint8_t g2_vt_owed[PANVK_SUBQUEUE_COUNT];
      /* PANVK_G2_BDA_WIDEN_TRACK: inside a transfer command, 1 when its destination buffer
       * cannot be read by a promoted load (no uniform and no device address usage), 2 when it
       * can; 0 outside. g2_meta_compute counts open meta compute brackets. */
      uint8_t g2_xfer_dst;
      /* PANVK_G2_VT_TRACK: the memory the transfer command being recorded writes and reads. */
      bool g2_xfer_known;
      /* g2_xfer_w/r only cover buffer memory: no image takes part. */
      bool g2_xfer_bufonly;
      /* PANVK_G2_VT_TRACK bit 12: a dispatch of the application is being recorded; its arguments
       * and predicate (or, when fill[1] is set, vkCmdFillBuffer and the memory it writes), and which of the waits still deferred it goes ahead of (keep), looked up
       * once for the sync points in point. */
      struct {
         bool active, valid;
         uint32_t mask, keep;
         uint64_t args, cond, fill[2];
         int32_t point[PANVK_SUBQUEUE_COUNT];
      } g2_ahead;
      uint64_t g2_xfer_w[2], g2_xfer_r[2];
      struct g2_track g2_track;
      struct g2_cc g2_cc;
      struct {
         bool valid, indirect;
         uint32_t wg_size;
         struct pan_compute_dim dim;
      } g2_grid;
      /* PANVK_G2_IDVS_EARLY: draws shade their varyings with their positions. */
      bool g2_idvs_early;
      bool g2_idvs_early_hw;
      /* pixels per tile of small passes, 0 for the usual size (PANVK_G2_SMALL_TILE) */
      uint32_t g2_small_tile;
      /* which descriptor of a spilling fragment program (PANVK_G2_FS_TLS_WARPS) */
      uint32_t g2_fs_warp_level;
      /* PANVK_G2_INV_LAZY: subqueues that have to invalidate the read-only caches before their
       * next shader that reads images. */
      uint32_t g2_inv_owed;
      uint8_t g2_meta_compute;
      /* The meta entry point that last opened such a bracket (G2_META_SITE()). */
      uint8_t g2_meta_site;
      /* PANVK_G2_DIAGNOSTICS: the last entry point that recorded on the compute subqueue
       * without saying what it writes (G2_CUNK_TAG()), until the tracker notices. */
      uint8_t g2_cunk_tag;
      /* Diagnostics: pass merging, count only. held: a render pass ended that the next one
       * could go on with, key says what it was, why what came after it since; cand: the pass
       * being recorded could go on with the one before, in_why what it met since; att: the
       * memory of its attachments. */
      struct {
         bool held, cand;
         uint32_t why, in_why;
         uint64_t key;
         struct g2_ranges att;
      } g2_merge;
      /* PANVK_G2_PASS_PROF: slot + 1 of the render pass being recorded, the draws and passes that
       * went into it, and why it ended: enum panvk_g2_pm_why, 32 + it when the pass was divided,
       * 64 + enum panvk_g2_pm_no when it was never held. */
      struct {
         uint32_t slot, draws, passes, why;
      } g2_pprof;
      /* PANVK_G2_PASS_MERGE: a render pass whose fragment job is held back at its end, so that the
       * next one on the same attachments can go on with its tiler context and frame descriptors.
       * Nothing but plain barriers and work on the other subqueues may come in between: whoever
       * has to wait for the job, or records anything else on the fragment subqueue, records the
       * job first (g2_pm_close()). */
      struct {
         /* a pass has ended, its job is held */
         bool hold;
         /* the pass being recorded goes on with the ones before it */
         bool cont;
         /* the barrier being recorded leaves the held job where it is */
         bool barrier_ok;
         /* info is the pass recorded last, and it can take part */
         bool known;
         /* g2_ird.owed, for the job */
         bool owed;
         /* A barrier came between two of the passes: jobs after this one have to come after the
          * passes before it, which the barrier left to g2_ird.owed. */
         bool next_owed;
         uint32_t passes;
         /* what the draws so far can put into the tiler heap at most, see g2_pm_try_hold() */
         uint64_t bytes;
         /* The sync point the fragment subqueue had reached when the first of the passes ended:
          * who waits for a later one waits for the job, too. */
         int32_t base;
         /* Read-only caches the barriers since invalidate once fragment work is done: left to the
          * job, or they would be invalidated before it has run (g2_pm_recorded()). */
         uint32_t others;
         uint64_t tiler;
         struct pan_ptr fbds;
         VkRenderingInfo info;
         VkRenderingAttachmentInfo att[MAX_RTS + 2];
         /* memory of the attachments, known while cont is set */
         struct g2_ranges mem;
      } g2_pm;
      /* PANVK_G2_AFBC_STORAGE: panvk_g2_plain_binds() was called for the thread that records. */
      bool g2_plain_binds;
      /* PANVK_G2_AFBC_STORAGE: the render pass being recorded, for g2_plain_convert() to divide.
       * ok: it can. */
      struct {
         bool ok;
         VkRenderingInfo info;
         VkRenderingAttachmentInfo att[MAX_RTS + 2];
      } g2_plain_pass;
      /* PANVK_G2_OQ_LAZY: occlusion queries that have ended and whose fragment jobs are recorded,
       * or held back in g2_pm, but that nothing makes available yet: runs of neighbours in a
       * pool. See g2_oq_settle(). */
      struct {
         uint32_t n;
         struct {
            uint64_t addr;
            uint32_t count;
         } run[32];
      } g2_oq;

      struct panvk_cond_render_state cond_render;
   } state;
};

#if PAN_ARCH == 15
#define G2_CUNK_TAG(cmdbuf, n) ((cmdbuf)->state.g2_cunk_tag = (n))

/* Diagnostics: something recorded between two render passes, or inside one that could go on with
 * the pass before it, that a held-back pass end would have to give way to. */
static inline void
g2_merge_note(struct panvk_cmd_buffer *cmdbuf, enum panvk_g2_merge_why why)
{
   __typeof__(cmdbuf->state.g2_merge) *m = &cmdbuf->state.g2_merge;

   if (m->held)
      m->why |= BITFIELD_BIT(why);
   else if (m->cand && (why == PANVK_G2_MERGE_WAIT_VT || why == PANVK_G2_MERGE_WAIT_CS ||
                        why == PANVK_G2_MERGE_BARRIER))
      m->in_why |= BITFIELD_BIT(PANVK_G2_MERGE_IN_WAIT);
}
#endif

#if PAN_ARCH == 15
/* PANVK_G2_PASS_MERGE: record the fragment job held back now, or the one of the passes so far
 * while another goes on with them (the rest of it then gets a job of its own). why: enum
 * panvk_g2_pm_why. after: the rest needs the first job done everywhere, not just where it draws. */
void panvk_per_arch(g2_pm_close)(struct panvk_cmd_buffer *cmdbuf, unsigned why);
void panvk_per_arch(g2_pm_split)(struct panvk_cmd_buffer *cmdbuf, unsigned why, bool after);

static inline void
g2_pm_break(struct panvk_cmd_buffer *cmdbuf, unsigned why)
{
   if (cmdbuf->state.g2_pm.hold)
      panvk_per_arch(g2_pm_close)(cmdbuf, why);
}

/* PANVK_G2_OQ_LAZY: leave it to g2_oq_settle() to make the occlusion queries with the count
 * availability objects at addr available. False if the caller has to see to it. */
bool panvk_per_arch(g2_oq_defer)(struct panvk_cmd_buffer *cmdbuf, uint64_t addr, uint32_t count);
/* Outside render passes, with no fragment job held back: do it. at_end: finish_cs() has just
 * waited for everything and cleaned the caches. */
void panvk_per_arch(g2_oq_settle)(struct panvk_cmd_buffer *cmdbuf, bool at_end);
#endif

VK_DEFINE_HANDLE_CASTS(panvk_cmd_buffer, vk.base, VkCommandBuffer,
                       VK_OBJECT_TYPE_COMMAND_BUFFER)

struct panvk_cond_render_ctx {
   bool active;
   struct cs_if_else if_else;
};

static inline struct panvk_cond_render_ctx *
panvk_cond_render_begin(struct panvk_cmd_buffer *cmdbuf, struct cs_builder *b,
                        struct panvk_cond_render_ctx *ctx)
{
   ctx->active =
      cmdbuf->state.cond_render.enabled || cmdbuf->state.cond_render.inherited;

   if (ctx->active) {
      struct cs_index pred_val = cs_scratch_reg32(b, 16);

      if (cmdbuf->state.cond_render.enabled) {
         /* Direct: load predicate from the buffer. */
         struct cs_index pred_addr = cs_scratch_reg64(b, 14);

         cs_move64_to(b, pred_addr, cmdbuf->state.cond_render.addr);
         cs_load32_to(b, pred_val, pred_addr, 0);
         cs_if_start(b, &ctx->if_else, cmdbuf->state.cond_render.exec_cond,
                     pred_val);
      } else {
         /* Inherited: load flag from subqueue context. */
         cs_load32_to(b, pred_val, cs_subqueue_ctx_reg(b),
                      offsetof(struct panvk_cs_subqueue_context,
                               cond_render_flag));
         cs_if_start(b, &ctx->if_else, MALI_CS_CONDITION_NEQUAL, pred_val);
      }
   }

   return ctx;
}

static inline void
panvk_cond_render_end(struct cs_builder *b, struct panvk_cond_render_ctx *ctx)
{
   if (ctx->active)
      cs_if_end(b, &ctx->if_else);
}

/* Wrap GPU commands (draws/dispatches) with conditional rendering.
 * When conditional rendering is inactive, the body executes with zero
 * overhead. When active, the body is wrapped in a cs_if that loads
 * the predicate from the buffer and branches over the commands if
 * the condition says to skip.
 */
#define panvk_cond_render(cmdbuf, b)                                           \
   for (struct panvk_cond_render_ctx __cond_ctx,                               \
        *__cond_p = panvk_cond_render_begin(cmdbuf, b, &__cond_ctx);           \
        __cond_p != NULL; panvk_cond_render_end(b, __cond_p), __cond_p = NULL)

static bool
inherits_render_ctx(struct panvk_cmd_buffer *cmdbuf)
{
   return (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY &&
           (cmdbuf->flags &
            VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)) ||
          (cmdbuf->state.gfx.render.flags & VK_RENDERING_RESUMING_BIT);
}

#if PAN_ARCH == 15
void panvk_per_arch(g2_flush_lazy_waits)(struct panvk_cmd_buffer *cmdbuf,
                                         uint32_t subqueue);
/* Emit the waits deferred for subqueue except those on the subqueues in keep, which stay
 * deferred (with the cache flush, redone when they are emitted). site: enum
 * panvk_g2_lazy_site, for diagnostics. */
struct panvk_shader_variant;
void panvk_per_arch(g2_copy_compute_promoted)(struct panvk_cmd_buffer *cmdbuf,
                                              struct cs_builder *b,
                                              const struct panvk_shader_variant *shader,
                                              struct pan_ptr fau);
void panvk_per_arch(g2_flush_lazy_waits_ex)(struct panvk_cmd_buffer *cmdbuf,
                                            uint32_t subqueue, uint32_t keep,
                                            unsigned site);
/* PANVK_G2_BARRIER_SB: make subqueue dst wait until subqueue src has passed its relative sync
 * point `point`. False when the switch is off and the caller has to wait on the sync object. */
void panvk_per_arch(g2_poly_throttle)(struct panvk_cmd_buffer *cmdbuf);
bool panvk_per_arch(g2_sbw_wait)(struct panvk_cmd_buffer *cmdbuf, uint32_t dst,
                                 uint32_t src, int32_t point);
unsigned panvk_per_arch(g2_ird_mode)(void);
bool panvk_per_arch(g2_inv_begin)(struct panvk_cmd_buffer *cmdbuf, uint32_t subqueue);
void panvk_per_arch(g2_inv_now)(struct panvk_cmd_buffer *cmdbuf, uint32_t subqueue);
/* PANVK_G2_MARK, see panvk_vX_cmd_dispatch.c. */
void panvk_per_arch(g2_mark_report)(struct panvk_device *dev);
bool panvk_per_arch(g2_mark_read)(uint64_t va, void *out, size_t size);
/* PANVK_G2_PASS_PROF, the dispatches. */
void panvk_per_arch(g2_cprof_dump)(struct panvk_device *dev);
uint32_t panvk_per_arch(g2_cprof_begin)(struct panvk_cmd_buffer *cmdbuf,
                                        const struct panvk_shader_variant *cs, bool indirect,
                                        bool precomp);
void panvk_per_arch(g2_cprof_end)(struct panvk_cmd_buffer *cmdbuf, uint32_t slot);
void panvk_per_arch(g2_mark_dispatch)(struct panvk_cmd_buffer *cmdbuf,
                                      const struct panvk_shader_variant *cs,
                                      uint64_t indirect_va, bool indirect, bool precomp);
/* Whether waits and signals are set up the way PANVK_G2_PASS_MERGE relies on. */
bool panvk_per_arch(g2_pm_sync_ok)(void);
unsigned panvk_per_arch(g2_pass_merge)(void);
unsigned panvk_per_arch(g2_vt_split)(void);
unsigned panvk_per_arch(g2_vt_follow_buffers)(void);
unsigned panvk_per_arch(g2_vt_track)(void);
unsigned panvk_per_arch(g2_idvs_early)(void);
uint32_t panvk_per_arch(g2_small_tile)(void);
unsigned panvk_per_arch(g2_fs_warp_level)(void);
unsigned panvk_per_arch(g2_vt_async)(void);
uintptr_t panvk_per_arch(g2_compute_pos)(struct panvk_cmd_buffer *cmdbuf);
/* Around what the driver records on the compute subqueue for itself and no shader can see. */
void panvk_per_arch(g2_track_own_compute)(struct panvk_cmd_buffer *cmdbuf, bool begin);
/* The same; flush false: the waits barriers left deferred for the compute subqueue stay deferred
 * (what is recorded in between depends on none of them). */
/* Whether PANVK_G2_VT_TRACK bit 12 applies to what is recorded next on the compute subqueue. */
bool panvk_per_arch(g2_ahead_on)(const struct panvk_cmd_buffer *cmdbuf);
void panvk_per_arch(g2_track_fill_begin)(struct panvk_cmd_buffer *cmdbuf, uint64_t lo, uint64_t hi,
                                         bool inline_store);
/* PANVK_G2_VT_TRACK bit 14: emit the wait of the compute subqueue for its own work if a barrier
 * left it out. */
void panvk_per_arch(g2_cc_settle)(struct panvk_cmd_buffer *cmdbuf);
/* Call before recording a dispatch (after the state it uses is bound). */
void panvk_per_arch(g2_cc_dispatch)(struct panvk_cmd_buffer *cmdbuf,
                                    const struct panvk_shader *shader, uint64_t args,
                                    uint64_t cond, bool wls);
void panvk_per_arch(g2_track_own_compute_ex)(struct panvk_cmd_buffer *cmdbuf, bool begin,
                                             bool flush);
void panvk_per_arch(g2_track_dispatch)(struct panvk_cmd_buffer *cmdbuf,
                                       const struct panvk_shader *shader);
/* PANVK_G2_EMPTY_CLEAR bit 1: issue a deferred clear now (outside a render pass). */
void panvk_per_arch(g2_flush_pending_clear)(struct panvk_cmd_buffer *cmdbuf);
/* The same when an image barrier lets something other than a colour attachment see it. */
void panvk_per_arch(g2_pending_clear_barrier)(struct panvk_cmd_buffer *cmdbuf,
                                              const VkDependencyInfo *info);
#endif

static inline struct cs_builder *
panvk_get_cs_builder(struct panvk_cmd_buffer *cmdbuf, uint32_t subqueue)
{
#if PAN_ARCH == 15
   if (subqueue == PANVK_SUBQUEUE_FRAGMENT && !cmdbuf->state.g2_pm.barrier_ok)
      g2_pm_break(cmdbuf, PANVK_G2_PM_BUILDER);
   /* Recording on a subqueue first emits the waits barriers deferred for it
    * (PANVK_G2_LAZY_WAITS); inside a render pass the draw path decides for
    * the vertex/tiler subqueue. */
   if (cmdbuf->state.g2_lazy.mask[subqueue] && !cmdbuf->state.g2_lazy.suppress &&
       (subqueue != PANVK_SUBQUEUE_VERTEX_TILER || !cmdbuf->state.g2_lazy.in_render))
      panvk_per_arch(g2_flush_lazy_waits_ex)(cmdbuf, subqueue, 0, 1 /* BUILDER */);
   if (subqueue == PANVK_SUBQUEUE_COMPUTE && cmdbuf->state.g2_cc.pending &&
       !cmdbuf->state.g2_cc.pass && !cmdbuf->state.g2_lazy.suppress)
      panvk_per_arch(g2_cc_settle)(cmdbuf);
   if (subqueue == PANVK_SUBQUEUE_VERTEX_TILER && cmdbuf->state.g2_track.open &&
       !cmdbuf->state.g2_lazy.suppress && !cmdbuf->state.g2_lazy.in_render)
      cmdbuf->state.g2_track.early_all |= G2_EARLY_BUILDER;
#endif
   return &cmdbuf->state.cs[subqueue].builder;
}

/* For time stamps and their query pools: every subqueue only touches its own words of a pool. On the
 * vertex/tiler one that neither needs the waits barriers left pending nor counts as work that went
 * ahead of them (PANVK_G2_VT_TRACK bit 6). */
static inline struct cs_builder *
panvk_get_timestamp_cs_builder(struct panvk_cmd_buffer *cmdbuf, uint32_t subqueue)
{
#if PAN_ARCH == 15
   if (subqueue == PANVK_SUBQUEUE_VERTEX_TILER && cmdbuf->state.g2_track.carry)
      return &cmdbuf->state.cs[subqueue].builder;
#endif
   return panvk_get_cs_builder(cmdbuf, subqueue);
}

static inline struct panvk_descriptor_state *
panvk_cmd_get_desc_state(struct panvk_cmd_buffer *cmdbuf,
                         VkPipelineBindPoint bindpoint)
{
   switch (bindpoint) {
   case VK_PIPELINE_BIND_POINT_GRAPHICS:
      return &cmdbuf->state.gfx.desc_state;

   case VK_PIPELINE_BIND_POINT_COMPUTE:
      return &cmdbuf->state.compute.desc_state;

   default:
      assert(!"Unsupported bind point");
      return NULL;
   }
}

static bool
panvk_cache_flush_is_nop(const struct panvk_cache_flush_info *cache_flush)
{
   return cache_flush->l2 == MALI_CS_FLUSH_MODE_NONE &&
          cache_flush->lsc == MALI_CS_FLUSH_MODE_NONE &&
          cache_flush->others == MALI_CS_OTHER_FLUSH_MODE_NONE;
}

extern const struct vk_command_buffer_ops panvk_per_arch(cmd_buffer_ops);

void panvk_per_arch(cmd_fb_barrier)(struct panvk_cmd_buffer *cmdbuf);

#if PAN_ARCH == 10
/* Match against all possible iter_sb values. The constant iter_sb value for
 * the current match arm is in '__val'. */
#define cs_match_iter_sb(__b, __val, __iter_sb, __scratch)                     \
   cs_match(__b, __iter_sb, __scratch)                                         \
      for (unsigned __val = 0; __val < PANVK_SB_ITER_COUNT; __val++)           \
         cs_case(__b, SB_ITER(__val))
#endif

#if PAN_ARCH >= 11
struct cs_iter_sb_update_ctx {
   struct cs_builder *b;
   uint16_t all_iters_mask;

   struct {
      struct cs_index next_sb;
      struct cs_index sb_mask;
   } regs;
};

static inline struct cs_iter_sb_update_ctx
cs_iter_sb_update_start(struct panvk_cmd_buffer *cmdbuf,
                        enum panvk_subqueue_id subqueue,
                        struct cs_index scratch_regs)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, subqueue);
   struct cs_index next_sb = cs_extract32(b, scratch_regs, 0);
   struct cs_iter_sb_update_ctx ctx = {
      .b = b,
      .all_iters_mask = dev->csf.sb.all_iters_mask,
      .regs = {
         .next_sb = next_sb,
         .sb_mask = cs_extract32(b, scratch_regs, 1),
      },
   };

   cs_next_sb_entry(b, next_sb, MALI_CS_SCOREBOARD_TYPE_ENDPOINT,
                    MALI_CS_NEXT_SB_ENTRY_FORMAT_INDEX);

   return ctx;
}

static inline void
cs_iter_sb_update_end(struct cs_iter_sb_update_ctx *ctx)
{
   struct cs_builder *b = ctx->b;
   struct cs_index next_sb = ctx->regs.next_sb;
   struct cs_index sb_mask = ctx->regs.sb_mask;
   uint16_t all_iters_mask = ctx->all_iters_mask;

   /* Setup indirect scoreboard wait mask now for indirect defer */
   cs_move32_to(b, sb_mask, 0);
   cs_bit_set32(b, sb_mask, sb_mask, next_sb);
   cs_set_state(b, MALI_CS_SET_STATE_TYPE_SB_MASK_WAIT, sb_mask);

   /* Prevent direct re-use of the current SB to avoid conflict between
    * wait(current),signal(next) (can't wait on an SB we signal).
    */
   cs_move32_to(b, sb_mask, all_iters_mask);
   cs_bit_clear32(b, sb_mask, sb_mask, next_sb);
   cs_set_state(b, MALI_CS_SET_STATE_TYPE_SB_MASK_STREAM, sb_mask);

   ctx->b = NULL;
}

#define cs_iter_sb_update(__cmdbuf, __subq, __scratch_regs, __upd_ctx)         \
   for (struct cs_iter_sb_update_ctx __upd_ctx =                               \
           cs_iter_sb_update_start(__cmdbuf, __subq, __scratch_regs);          \
        __upd_ctx.b; cs_iter_sb_update_end(&__upd_ctx))

#else
struct cs_iter_sb_update_ctx {
   struct cs_builder *b;
   uint8_t cur_sb;
   uint8_t next_sb;

   struct {
      struct cs_index next_sb;
      struct cs_index cmp_scratch;
   } regs;
};

static inline struct cs_iter_sb_update_ctx
cs_iter_sb_update_start(struct panvk_cmd_buffer *cmdbuf,
                        enum panvk_subqueue_id subqueue,
                        struct cs_index scratch_regs)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, subqueue);
   struct cs_index next_sb = cs_extract32(b, scratch_regs, 0);
   struct cs_index cmp_scratch = cs_extract32(b, scratch_regs, 1);
   struct cs_iter_sb_update_ctx ctx = {
      .b = b,
      .regs = {
         .next_sb = next_sb,
         .cmp_scratch = cmp_scratch,
      },
   };

   cs_load32_to(b, next_sb, cs_subqueue_ctx_reg(b),
                offsetof(struct panvk_cs_subqueue_context, iter_sb));

   /* Select next scoreboard entry and wrap around if we get past the limit */
   cs_add_imm32(b, next_sb, next_sb, 1);
   cs_add_imm32(b, cmp_scratch, next_sb, -SB_ITER(dev->csf.sb.iter_count));

   cs_if(b, MALI_CS_CONDITION_GEQUAL, cmp_scratch) {
      cs_move32_to(b, next_sb, SB_ITER(0));
   }

   cs_store32(b, next_sb, cs_subqueue_ctx_reg(b),
              offsetof(struct panvk_cs_subqueue_context, iter_sb));
   cs_flush_stores(b);

   return ctx;
}

static inline void
cs_iter_sb_update_end(struct cs_iter_sb_update_ctx *ctx)
{
   ctx->b = NULL;
}

static void
cs_iter_sb_update_first_case(struct cs_iter_sb_update_ctx *ctx)
{
   ctx->cur_sb = PANVK_SB_ITER_COUNT - 1;
   ctx->next_sb = 0;
}

static void
cs_iter_sb_update_next_case(struct cs_iter_sb_update_ctx *ctx)
{
   ctx->cur_sb = (ctx->cur_sb + 1) % PANVK_SB_ITER_COUNT;
   ctx->next_sb++;
}

static inline bool
cs_iter_sb_update_case_preamble(struct cs_iter_sb_update_ctx *ctx)
{
   struct cs_builder *b = ctx->b;

   cs_wait_slot(b, SB_ITER(ctx->next_sb));
   cs_select_endpoint_sb(b, SB_ITER(ctx->next_sb));
   return false;
}

#define cs_iter_sb_update_case(__upd_ctx)                                      \
   cs_case(__upd_ctx.b, SB_ITER(__upd_ctx.next_sb))                            \
      for (bool __done = cs_iter_sb_update_case_preamble(&__upd_ctx); !__done; \
           __done = true)

#define cs_iter_sb_update(__cmdbuf, __subq, __scratch_regs, __upd_ctx)         \
   for (struct cs_iter_sb_update_ctx __upd_ctx =                               \
           cs_iter_sb_update_start(__cmdbuf, __subq, __scratch_regs);          \
        __upd_ctx.b; cs_iter_sb_update_end(&__upd_ctx))                        \
      cs_match((__upd_ctx).b, __upd_ctx.regs.next_sb,                          \
               __upd_ctx.regs.cmp_scratch)                                     \
         for (cs_iter_sb_update_first_case(&__upd_ctx);                        \
              __upd_ctx.next_sb < PANVK_SB_ITER_COUNT;                         \
              cs_iter_sb_update_next_case(&__upd_ctx))                         \
            cs_iter_sb_update_case(__upd_ctx)

#endif

static inline void
cs_next_iter_sb(struct panvk_cmd_buffer *cmdbuf,
                enum panvk_subqueue_id subqueue, struct cs_index scratch_regs)
{
   /* Scoreboard transitions on the fragment subqueue is more complex than just
    * updating the scoreboard slot, so make sure we never hit that path on a
    * fragment subqueue. See issue_fragment_jobs() for more details.
    */
   assert(subqueue != PANVK_SUBQUEUE_FRAGMENT);

   cs_iter_sb_update(cmdbuf, subqueue, scratch_regs, _) {
      /* We only want to move to the new scoreboard, so nothing to do here. */
   }
}

void panvk_per_arch(add_cs_deps)(
   struct panvk_cmd_buffer *cmdbuf,
   const VkDependencyInfo *in,
   struct panvk_cs_deps *out,
   bool is_set_event);

#if PAN_ARCH == 15
/* Before a pipeline barrier or a wait for an event is recorded; before what follows cannot know
 * of g2_vt_owed. */
void panvk_per_arch(g2_vt_relay)(struct panvk_cmd_buffer *cmdbuf, const VkDependencyInfo *info);
void panvk_per_arch(g2_vt_relay_settle)(struct panvk_cmd_buffer *cmdbuf);

/* The storage descriptor of a compute shader without memory of its own, one for the whole command
 * buffer. 0: out of memory. */
uint64_t panvk_per_arch(g2_empty_compute_tsd)(struct panvk_cmd_buffer *cmdbuf);
#endif

VkResult panvk_per_arch(cmd_prepare_exec_cmd_for_draws)(
   struct panvk_cmd_buffer *primary, struct panvk_cmd_buffer *secondary);

void panvk_per_arch(cmd_inherit_render_state)(
   struct panvk_cmd_buffer *cmdbuf, const VkCommandBufferBeginInfo *pBeginInfo);

static inline void
panvk_per_arch(calculate_task_axis_and_increment)(
   const struct panvk_shader_variant *shader,
   struct panvk_physical_device *phys_dev, const struct pan_compute_dim *wg_dim,
   unsigned *task_axis, unsigned *task_increment)
{
   /* Pick the task_axis and task_increment to maximize thread
    * utilization. */
   const struct pan_kmod_dev_props *props = &phys_dev->kmod.dev->props;
   const unsigned max_thread_cnt =
      pan_compute_max_thread_count(props, shader->info.work_reg_count);
   const unsigned threads_per_wg = shader->cs.local_size.x *
                                   shader->cs.local_size.y *
                                   shader->cs.local_size.z;
   const unsigned wg_count[3] = {wg_dim->x, wg_dim->y, wg_dim->z};
   const unsigned total_wgs = wg_dim->x * wg_dim->y * wg_dim->z;
   const unsigned total_cores = util_bitcount64(phys_dev->compute_core_mask);
   /* Split workgroups among cores evenly. */
   const unsigned wgs_per_core = DIV_ROUND_UP(total_wgs, total_cores);
   unsigned threads_per_task;
   unsigned wgs_per_task;

   if (!total_wgs) {
      *task_axis = MALI_TASK_AXIS_X;
      *task_increment = 1;
      return;
   }

   /* We used to maximize threads_per_task, but that is ideal when the system
    * has a single gpu client. When there are multiple gpu clients, we want
    * smaller threads_per_task such that cores can be more fairly shared among
    * the clients.
    */
   threads_per_task = DIV_ROUND_UP(max_thread_cnt, props->max_tasks_per_core);

   wgs_per_task = threads_per_task / threads_per_wg;
   wgs_per_task = CLAMP(wgs_per_task, 1, wgs_per_core);

   *task_axis = MALI_TASK_AXIS_X;
   *task_increment = wgs_per_task;
   for (unsigned i = 0; i < 2; i++) {
      if (*task_increment <= wg_count[i])
         break;

      (*task_axis)++;
      *task_increment /= wg_count[i];
   }

   assert(*task_axis <= MALI_TASK_AXIS_Z);
   assert(*task_increment > 0);
}

void panvk_per_arch(cmd_emit_compute_grid)(struct cs_builder *b,
                                          const struct pan_compute_dim *dim);

void panvk_per_arch(cmd_dispatch_shader)(
   struct panvk_cmd_buffer *cmdbuf,
   const struct panvk_shader_variant *cs,
   const struct panvk_shader_desc_state *cs_desc_state,
   uint64_t push_uniforms, uint64_t tsd,
   const struct panvk_dispatch_info *info);

static VkPipelineStageFlags2
panvk_get_subqueue_stages(enum panvk_subqueue_id subqueue)
{
   switch (subqueue) {
   case PANVK_SUBQUEUE_VERTEX_TILER:
      return VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
             VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
             VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
             VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
             VK_PIPELINE_STAGE_2_CONDITIONAL_RENDERING_BIT_EXT;
   case PANVK_SUBQUEUE_FRAGMENT:
      return VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
             VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
             VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_RESOLVE_BIT |
             VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT |
             VK_PIPELINE_STAGE_2_CONDITIONAL_RENDERING_BIT_EXT;
   case PANVK_SUBQUEUE_COMPUTE:
      /* vkCmdDispatchIndirect reads its arguments at this stage, too. */
      return VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
             VK_PIPELINE_STAGE_2_COPY_BIT |
             VK_PIPELINE_STAGE_2_COPY_INDIRECT_BIT_KHR |
             VK_PIPELINE_STAGE_2_CONDITIONAL_RENDERING_BIT_EXT;
   default:
      UNREACHABLE("Invalid subqueue id");
   }
}

/* Hint for vk_stages_to_subqueue_mask if stages refer to first or second
 * synchronization scope
 */
enum sync_scope {
   /* First scope (sometimes called 'source' in Vulkan)
    * is the first stage(s) of an execution dependency chain.
    */
   SYNC_SCOPE_FIRST,
   /* Second scope (sometimes called 'destination' in Vulkan)
    * is the second stage(s) of an execution dependency chain.
    */
   SYNC_SCOPE_SECOND,
};

static uint32_t
vk_stages_to_subqueue_mask(VkPipelineStageFlags2 vk_stages,
                           enum sync_scope scope)
{
   /* Handle other compound stages by expanding. */
   switch (scope) {
   case SYNC_SCOPE_FIRST:
      vk_stages = vk_expand_src_stage_flags2(vk_stages);
      break;
   case SYNC_SCOPE_SECOND:
      vk_stages = vk_expand_dst_stage_flags2(vk_stages);
      break;
   default:
      UNREACHABLE("Invalid sync_scope");
   }

   VkPipelineStageFlags2 flags[PANVK_SUBQUEUE_COUNT];
   for (uint32_t sq = 0; sq < PANVK_SUBQUEUE_COUNT; ++sq)
      flags[sq] = panvk_get_subqueue_stages(sq);

   uint32_t result = 0;
   if (flags[PANVK_SUBQUEUE_VERTEX_TILER] & vk_stages)
      result |= BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);

   if (flags[PANVK_SUBQUEUE_FRAGMENT] & vk_stages)
      result |= BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT);

   if (flags[PANVK_SUBQUEUE_COMPUTE] & vk_stages)
      result |= BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);

   return result;
}

void panvk_per_arch(emit_barrier)(struct panvk_cmd_buffer *cmdbuf,
                                  struct panvk_cs_deps deps);

VkResult panvk_per_arch(cmd_init_poly_heap)(struct panvk_cmd_buffer *cmdbuf);

/* How many cores thread stacks (TLS) and workgroup memory (WLS) are allocated for. */
unsigned panvk_per_arch(local_storage_cores)(const struct panvk_physical_device *phys_dev);

#if PAN_ARCH >= 14
static inline void
cs_emit_layer_fragment_state(struct cs_builder *b, struct cs_index fbd_ptr)
{
   /* Emit the dynamic fragment state. This state may change per-layer. */

   cs_load32_to(b, cs_sr_reg32(b, FRAGMENT, FLAGS_0), fbd_ptr,
                offsetof(struct panvk_fb_layer_state, flags0));
   cs_load32_to(b, cs_sr_reg32(b, FRAGMENT, FLAGS_2), fbd_ptr,
                offsetof(struct panvk_fb_layer_state, flags2));
   cs_load32_to(b, cs_sr_reg32(b, FRAGMENT, Z_CLEAR), fbd_ptr,
                offsetof(struct panvk_fb_layer_state, z_clear));
   cs_load64_to(b, cs_sr_reg64(b, FRAGMENT, TILER_DESCRIPTOR_POINTER), fbd_ptr,
                offsetof(struct panvk_fb_layer_state, tiler));
   cs_load64_to(b, cs_sr_reg64(b, FRAGMENT, RTD_POINTER), fbd_ptr,
                offsetof(struct panvk_fb_layer_state, rtd_pointer));
   cs_load64_to(b, cs_sr_reg64(b, FRAGMENT, DBD_POINTER), fbd_ptr,
                offsetof(struct panvk_fb_layer_state, dbd_pointer));
   cs_load64_to(b, cs_sr_reg64(b, FRAGMENT, FRAME_ARG), fbd_ptr,
                offsetof(struct panvk_fb_layer_state, frame_argument));
   cs_load64_to(b, cs_sr_reg64(b, FRAGMENT, FRAME_SHADER_DCD_POINTER), fbd_ptr,
                offsetof(struct panvk_fb_layer_state, dcd_pointer));
}
#endif /* PAN_ARCH >= 14 */

void panvk_per_arch(collect_crc_invalidation_deps)(const VkDependencyInfo *info,
                                                   struct panvk_cs_deps *deps,
                                                   uint64_t *crc_addrs);
void panvk_per_arch(cmd_invalidate_crc)(struct cs_builder *b,
                                        uint64_t crc_header_addr);

#endif /* PANVK_CMD_BUFFER_H */
