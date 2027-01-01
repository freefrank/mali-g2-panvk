/*
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2026 Arm Ltd.
 *
 * Derived from tu_cmd_buffer.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include "drm-uapi/panthor_drm.h"

#include "genxml/gen_macros.h"

#include "panvk_buffer.h"
#include "panvk_cmd_alloc.h"
#include "kmod/kbase_kmod.h"
#include "panvk_cmd_buffer.h"
#include "panvk_cmd_desc_state.h"
#include "panvk_cmd_pool.h"
#include "panvk_cmd_push_constant.h"
#include "panvk_cmd_ts.h"
#include "panvk_device.h"
#include "panvk_entrypoints.h"
#include "panvk_instance.h"
#include "panvk_instr.h"
#include "panvk_meta.h"
#include "panvk_physical_device.h"
#include "panvk_priv_bo.h"
#include "panvk_tracepoints.h"
#include "panvk_utrace.h"
#include "panvk_g2_trace.h"
#include "panvk_g2_rec.h"
#include "panvk_g2_track.h"

#include "pan_desc.h"
#include "pan_encoder.h"
#include "pan_props.h"
#include "pan_samples.h"

#include "util/bitscan.h"
#include "util/os_time.h"
#include "poly/geometry.h"
#include "vk_descriptor_update_template.h"
#include "vk_format.h"
#include "vk_synchronization.h"
#include "compiler/pan_compiler.h"

static void
emit_tls_desc(struct panvk_tls_state *tls)
{
#if PAN_ARCH == 15
   if (tls->patch_count) {
      struct mali_local_storage_packed packed;
      GENX(pan_emit_tls)(&tls->info, &packed);
      memcpy(tls->desc.cpu, &packed, sizeof(packed));
      for (unsigned i = 0; i < tls->patch_count; i++) {
         struct mali_local_storage_packed *dst = tls->patch[i];
         dst->opaque[0] = packed.opaque[0];
         dst->opaque[2] = packed.opaque[2];
         dst->opaque[3] = packed.opaque[3];
      }
      return;
   }
#endif
   GENX(pan_emit_tls)(&tls->info, tls->desc.cpu);
}

unsigned
panvk_per_arch(local_storage_cores)(const struct panvk_physical_device *phys_dev)
{
   const struct pan_kmod_dev_props *props = &phys_dev->kmod.dev->props;

#if PAN_ARCH == 15
   /* The hardware finds a core's part by how many present cores come before it, not by core ID. Measured
    * on XRing O3 (shader_present 0x4770777, 16 cores, IDs up to 26), for TLS and for WLS: 16 parts give
    * the same output as 27, 15 fault, and every fault was in the part of that number, core 26 in part 15
    * (2.71 section 350). */
   /* A wrong guess loses the device: other masks keep the larger size unless bit 2 asks for it. */
   if (pan_kmod_dev_is_kbase(phys_dev->kmod.dev) &&
       ((panvk_g2_mem_save() & 4) || ((panvk_g2_mem_save() & 1) && props->shader_present == 0x4770777)))
      return util_bitcount64(props->shader_present);
#endif

   return pan_query_core_id_range(props);
}

static void
emit_tls(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   const unsigned cores = panvk_per_arch(local_storage_cores)(phys_dev);

   if (cmdbuf->state.tls.info.tls.size) {
      unsigned thread_tls_alloc =
         pan_query_thread_tls_alloc(&phys_dev->kmod.dev->props);
      unsigned shift = pan_get_stack_shift(cmdbuf->state.tls.info.tls.size);
      const bool one_stride =
         panvk_g2_live(PANVK_G2_LIVE_MEM_SAVE, panvk_g2_mem_save()) & 8;
      struct panvk_priv_bo *old = cmdbuf->tls_bo;
      uint64_t gpu = 0;

      cmdbuf->tls_bo = NULL;

      /* One block per stack shift for the whole device (panvk_device::wls).
       * Per command buffer, a game recording many command buffers that spill
       * kept 54 MiB in each. Work with different shifts runs at the same time, so
       * a block is only ever used with its own. With one_stride the largest
       * there is serves all smaller stacks as well, by its shift, and the device
       * lets go of the others: they stay until the last command buffer finished
       * with them is reset. */
      if (shift < ARRAY_SIZE(dev->wls.tls)) {
         struct panvk_priv_bo *drop[ARRAY_SIZE(dev->wls.tls)];
         unsigned nr_drop = 0;

         simple_mtx_lock(&dev->wls.lock);
         for (unsigned i = ARRAY_SIZE(dev->wls.tls) - 1; one_stride && i > shift; i--) {
            if (dev->wls.tls[i]) {
               shift = i;
               cmdbuf->state.tls.info.tls.size = 16u << shift;
               break;
            }
         }
         const unsigned size = pan_get_total_stack_size(
            cmdbuf->state.tls.info.tls.size, thread_tls_alloc, cores);
         if (!dev->wls.tls[shift]) {
            struct panvk_priv_bo *bo;
            if (panvk_priv_bo_create_for(
                   dev, PANVK_G2_LEDGER_TLS, size,
                   panvk_device_adjust_bo_flags(dev, PAN_KMOD_BO_FLAG_NO_MMAP),
                   VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &bo) == VK_SUCCESS)
               dev->wls.tls[shift] = bo;
         }
         if (dev->wls.tls[shift]) {
            cmdbuf->tls_bo = panvk_priv_bo_ref(dev->wls.tls[shift]);
            gpu = cmdbuf->tls_bo->addr.dev;
            for (unsigned i = 0; one_stride && i < shift; i++) {
               if (dev->wls.tls[i])
                  drop[nr_drop++] = dev->wls.tls[i];
               dev->wls.tls[i] = NULL;
            }
         }
         simple_mtx_unlock(&dev->wls.lock);
         while (nr_drop)
            panvk_priv_bo_unref(drop[--nr_drop]);
      }
      panvk_priv_bo_unref(old);

      if (!gpu) {
         const unsigned size = pan_get_total_stack_size(
            cmdbuf->state.tls.info.tls.size, thread_tls_alloc, cores);
         gpu = panvk_cmd_alloc_dev_mem(cmdbuf, tls, size, 4096).gpu;
      }
      cmdbuf->state.tls.info.tls.ptr = gpu;
   }

   assert(!cmdbuf->state.tls.info.wls.size);

   if (cmdbuf->state.tls.desc.cpu)
      emit_tls_desc(&cmdbuf->state.tls);
}

#if PAN_ARCH == 15
static void g2_sbw_drain(struct panvk_cmd_buffer *cmdbuf);
static void g2_track_check_compute(struct panvk_cmd_buffer *cmdbuf);

/* PANVK_G2_SEC_TRACK, needs bits 1 and 6 of PANVK_G2_VT_TRACK. Bit 0: a secondary command buffer
 * with the draws of a render pass lists what they touch, and vkCmdExecuteCommands makes its
 * vertex/tiler work wait only when that is something the work before wrote, the way single draws
 * do. D3D11 translation records every pass like that. Without it a secondary waits for everything
 * before it, and what comes after takes it to have written anything. Bit 1: what its fragment
 * work touched is known to the compute subqueue as well. Bit 2: never wait, wrong, as a check of
 * tests only. */
DEBUG_GET_ONCE_NUM_OPTION(g2_sec_track, "PANVK_G2_SEC_TRACK", DETECT_OS_ANDROID ? 0 : 3)

/* Whether whoever executes this secondary may leave its own waits pending across it: it used no
 * sync point and no token. */
static void
g2_sec_end(struct panvk_cmd_buffer *cmdbuf)
{
   struct g2_track *t = &cmdbuf->state.g2_track;
   const __typeof__(cmdbuf->state.g2_sbw) *sbw = &cmdbuf->state.g2_sbw;
   bool ok = !cmdbuf->state.uses_poly_heap &&
             !cmdbuf->state.gfx.render.invalidate_inherited_ctx &&
             !cmdbuf->state.cond_render.inherited &&
             !sbw->poly_out;

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      ok &= !cmdbuf->state.cs[i].relative_sync_point && !cmdbuf->state.g2_lazy.mask[i];
      for (uint32_t j = 0; j < PANVK_SUBQUEUE_COUNT; j++)
         ok &= !sbw->out[i][j] && !sbw->tok_point[i][j] && !sbw->covered[i][j];
   }
   t->sec_ok = ok;
   /* Time stamps say that they touch nothing a shader can. */
   g2_track_check_compute(cmdbuf);
   t->sec_no_compute =
      cs_is_empty(&cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
}
#endif

/**
 * Write all sync point updates to seqno registers and reset the relative sync
 * points to 0.
 */
static void
flush_sync_points(struct panvk_cmd_buffer *cmdbuf)
{
#if PAN_ARCH == 15
   g2_sbw_drain(cmdbuf);
#endif
   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++) {
      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, i);

      if (!cs_is_valid(b)) {
         vk_command_buffer_set_error(&cmdbuf->vk,
                                     VK_ERROR_OUT_OF_DEVICE_MEMORY);
         return;
      }

      cs_update_progress_seqno(b) {
         for (uint32_t j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
            uint32_t rel_sync_point = cmdbuf->state.cs[j].relative_sync_point;

            if (!rel_sync_point)
               continue;

            cs_add_imm64(b, cs_progress_seqno_reg(b, j),
                         cs_progress_seqno_reg(b, j), rel_sync_point);
         }
      }
   }

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++)
      cmdbuf->state.cs[i].relative_sync_point = 0;
#if PAN_ARCH == 15
   memset(&cmdbuf->state.g2_quiet, 0, sizeof(cmdbuf->state.g2_quiet));
   memset(&cmdbuf->state.g2_sbw, 0, sizeof(cmdbuf->state.g2_sbw));
#endif
}

#if PAN_ARCH == 15
/* PANVK_G2_FINISH_NOFLUSH (default 1): no clean at the end of a command buffer on kbase. Every kbase submission ends with an L2/LSC
 * clean+invalidate on all subqueues before it signals, and pool memory is only recycled after
 * that signal. */
DEBUG_GET_ONCE_NUM_OPTION(g2_finish_noflush, "PANVK_G2_FINISH_NOFLUSH", 1)
#endif

static void
finish_cs(struct panvk_cmd_buffer *cmdbuf, uint32_t subqueue)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, subqueue);

   cs_wait_slots(b, dev->csf.sb.all_mask);

   /* save CS error if non-zero */
   if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY) {
      struct cs_index sync_addr = cs_scratch_reg64(b, 0);
      struct cs_index error = cs_scratch_reg32(b, 2);

      cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, syncobjs));
      cs_load32_to(b, error, sync_addr,
                   sizeof(struct panvk_cs_sync64) * subqueue +
                      offsetof(struct panvk_cs_sync64, error));
      cs_flush_loads(b);

      cs_if(b, MALI_CS_CONDITION_NEQUAL, error) {
         cs_store32(b, error, cs_subqueue_ctx_reg(b),
                    offsetof(struct panvk_cs_subqueue_context, last_error));
         cs_flush_stores(b);
      }
   }

   /* We need a clean because descriptor/CS memory can be returned to the
    * command pool where they get recycled. If we don't clean dirty cache lines,
    * those cache lines might get evicted asynchronously and their content
    * pushed back to main memory after the CPU has written new stuff there. */
   struct cs_index flush_id = cs_scratch_reg32(b, 0);

#if PAN_ARCH == 15
   if (debug_get_option_g2_finish_noflush() && pan_kmod_kbase_is_csf(dev->kmod.dev) &&
       !(subqueue == PANVK_SUBQUEUE_FRAGMENT && cmdbuf->state.g2_oq.n))
      goto skip_flush;
#endif
   panvk_per_arch(panvk_instr_begin_work)(subqueue, cmdbuf,
                                          PANVK_INSTR_WORK_TYPE_FLUSH_CACHE);
   cs_move32_to(b, flush_id, 0);
   cs_flush_caches(b, MALI_CS_FLUSH_MODE_CLEAN, MALI_CS_FLUSH_MODE_CLEAN,
                   MALI_CS_OTHER_FLUSH_MODE_NONE, flush_id,
                   cs_defer(SB_IMM_MASK, SB_ID(IMM_FLUSH)));
   cs_wait_slot(b, SB_ID(IMM_FLUSH));
   struct panvk_instr_end_args instr_info_flush = {
      .flush_cache = {
         .l2 = MALI_CS_FLUSH_MODE_CLEAN,
         .lsc = MALI_CS_FLUSH_MODE_CLEAN,
         .other = MALI_CS_OTHER_FLUSH_MODE_NONE,
      }};
   panvk_per_arch(panvk_instr_end_work)(
      subqueue, cmdbuf, PANVK_INSTR_WORK_TYPE_FLUSH_CACHE, &instr_info_flush);
#if PAN_ARCH == 15
skip_flush:
   if (subqueue == PANVK_SUBQUEUE_FRAGMENT)
      panvk_per_arch(g2_oq_settle)(cmdbuf, true);
#endif

   /* If this is a secondary command buffer, we don't poison the reg file to
    * preserve the render pass context. We also don't poison the reg file if the
    * last render pass was suspended. In practice we could preserve only the
    * registers that matter, but this is a debug feature so let's keep things
    * simple with this all-or-nothing approach. */
   if (PANVK_DEBUG(CS) &&
       cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_SECONDARY &&
       !cmdbuf->state.gfx.render.suspended) {
      static const reg_perm_cb_t ctx_reg_perms[PANVK_SUBQUEUE_COUNT] = {
         [PANVK_SUBQUEUE_VERTEX_TILER] = panvk_cs_vt_ctx_reg_perm,
         [PANVK_SUBQUEUE_FRAGMENT] = panvk_cs_frag_ctx_reg_perm,
         [PANVK_SUBQUEUE_COMPUTE] = panvk_cs_compute_ctx_reg_perm,
      };
      static const reg_perm_cb_t default_reg_perms[PANVK_SUBQUEUE_COUNT] = {
         [PANVK_SUBQUEUE_VERTEX_TILER] = panvk_cs_vt_reg_perm,
         [PANVK_SUBQUEUE_FRAGMENT] = panvk_cs_frag_reg_perm,
         [PANVK_SUBQUEUE_COMPUTE] = panvk_cs_compute_reg_perm,
      };
      const reg_perm_cb_t ctx_perm = ctx_reg_perms[subqueue];
      const reg_perm_cb_t default_perm = default_reg_perms[subqueue];

      cs_update_cmdbuf_regs(b) {
         /* Poison all cmdbuf registers to make sure we don't inherit state from
          * a previously executed cmdbuf. */
         for (uint32_t i = 0; i <= PANVK_CS_REG_SCRATCH_END; i++) {
            /* If the default or context access has the WR bit, we're good to
             * poison, otherwise we assume this is a RO register that's expected
             * to stay zero. */
             if ((default_perm(b, i) | ctx_perm(b, i)) & CS_REG_WR)
                cs_move32_to(b, cs_reg32(b, i), 0xdead | i << 24);
         }
      }
   }

   struct panvk_instr_end_args instr_info_cmdbuf = {.cmdbuf = {
                                                       .flags = cmdbuf->flags,
                                                    }};
   panvk_per_arch(panvk_instr_end_work)(
      subqueue, cmdbuf, PANVK_INSTR_WORK_TYPE_CMDBUF, &instr_info_cmdbuf);

   cs_end(&cmdbuf->state.cs[subqueue].builder);
}

#if PAN_ARCH == 15
static void g2_track_check_compute(struct panvk_cmd_buffer *cmdbuf);
#endif

static void
finish_queries(struct panvk_cmd_buffer *cmdbuf)
{
   enum panvk_subqueue_id signal_queue = PANVK_QUERY_TS_INFO_SUBQUEUE;

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, signal_queue);
   struct cs_index next = cs_scratch_reg64(b, 6);
   struct cs_index syncobj = cs_scratch_reg64(b, 2);
   struct cs_index signal_val = cs_scratch_reg32(b, 4);

   cs_load64_to(
      b, next, cs_subqueue_ctx_reg(b),
      offsetof(struct panvk_cs_subqueue_context, render.ts_done_chain.head));

   /* If there are queries to signal, wait for other subqueues before
    * signalling the syncobjs. */
   struct panvk_cs_deps deps = {0};
   deps.dst[signal_queue].wait_subqueue_mask =
      BITFIELD_MASK(PANVK_SUBQUEUE_COUNT) & ~BITFIELD_BIT(signal_queue);
   deps.dst[signal_queue].conditional = true;
   deps.dst[signal_queue].cond_value = next;
   deps.dst[signal_queue].cond = MALI_CS_CONDITION_NEQUAL;
   /* Wait for DEFERRED_SYNC in addition to LS so that we don't overtake the
    * deferred SYNC_ADDs added after frag jobs. */
   u_foreach_bit(i, deps.dst[signal_queue].wait_subqueue_mask)
      deps.src[i].wait_sb_mask = SB_MASK(LS) | SB_MASK(DEFERRED_SYNC);
#if PAN_ARCH == 15
   /* Only the time stamps matter here, and this queue waits for both others itself: what the
    * vertex/tiler subqueue still has to wait for can stay pending. */
   cmdbuf->state.g2_lazy.vt_signal_covered = cmdbuf->state.g2_track.carry;
#endif
   panvk_per_arch(emit_barrier)(cmdbuf, deps);
#if PAN_ARCH == 15
   cmdbuf->state.g2_lazy.vt_signal_covered = false;
#endif

   cs_single_link_list_for_each_from(b, next, struct panvk_cs_timestamp_query,
                                     node) {
      cs_load64_to(b, syncobj, next,
                   offsetof(struct panvk_cs_timestamp_query, avail));

      cs_move32_to(b, signal_val, 1);
      cs_sync32_set(b, true, MALI_CS_SYNC_SCOPE_CSG, signal_val, syncobj,
                    cs_defer(SB_IMM_MASK, SB_ID(DEFERRED_SYNC)));
   }

   cs_move64_to(b, next, 0);
   cs_store64(
      b, next, cs_subqueue_ctx_reg(b),
      offsetof(struct panvk_cs_subqueue_context, render.ts_done_chain.head));
   cs_flush_stores(b);
}

#if PAN_ARCH == 15
/* finish_queries() makes the compute subqueue wait for everything the other two were given; with
 * PANVK_G2_BARRIER_SB it does so whether or not there is a time stamp to signal. Without time
 * stamps written here, or taken over from a suspended render pass (handle_deferred_queries()),
 * nothing is in the chain it walks: leave it out. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_end_drain, "PANVK_G2_END_DRAIN", false)
#endif

static bool
needs_finish_queries(const struct panvk_cmd_buffer *cmdbuf)
{
#if PAN_ARCH == 15
   if (!cmdbuf->state.contains_timestamp_queries && !debug_get_option_g2_end_drain())
      return false;
#endif
   return true;
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_per_arch(EndCommandBuffer)(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

#if PAN_ARCH == 15
   g2_pm_break(cmdbuf, PANVK_G2_PM_END);
   panvk_per_arch(g2_flush_pending_clear)(cmdbuf);
   if (cmdbuf->state.g2_merge.held)
      panvk_g2_rec_stat(PANVK_G2_REC_MERGE_WHY + PANVK_G2_MERGE_END);
   cmdbuf->state.g2_merge.held = false;
   /* With carry set the next submission looks at all that was written. */
   if (!cmdbuf->state.g2_track.carry)
      panvk_per_arch(g2_vt_relay_settle)(cmdbuf);
#endif

   /* Finishing queries requires a barrier. We don't want to do that more
    * often than necessary. At the end of a primary is usually enough.
    * Additionally, simultaneous use secondaries also need to flush if they
    * contain timestamp query writes to avoid adding the same node more than
    * once into panvk_cs_subqueue_context::render.ts_chain. */
   const bool sim_use_sec_with_ts =
      cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY &&
      (cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) &&
      cmdbuf->state.contains_timestamp_queries;
   if ((cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY && needs_finish_queries(cmdbuf)) ||
       unlikely(sim_use_sec_with_ts)) {
#if PAN_ARCH == 15
      panvk_per_arch(g2_track_own_compute)(cmdbuf, true);
#endif
      finish_queries(cmdbuf);
#if PAN_ARCH == 15
      panvk_per_arch(g2_track_own_compute)(cmdbuf, false);
#endif
   }

   emit_tls(cmdbuf);
#if PAN_ARCH == 15
   if (panvk_per_arch(g2_vt_track)()) {
      if (cmdbuf->state.g2_track.pend & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT))
         panvk_g2_rec_stat(PANVK_G2_REC_TRACK_F + PANVK_G2_TRACK_END);
      if (cmdbuf->state.g2_track.pend & BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE))
         panvk_g2_rec_stat(PANVK_G2_REC_TRACK_C + PANVK_G2_TRACK_END);
   }
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (i == PANVK_SUBQUEUE_VERTEX_TILER &&
          ((panvk_per_arch(g2_vt_track)() & 8) || cmdbuf->state.g2_track.carry))
         continue;
      /* Bit 3, pricing only: nor does the compute subqueue make up for what it still owes. */
      if (i == PANVK_SUBQUEUE_COMPUTE && (panvk_per_arch(g2_vt_track)() & 8)) {
         cmdbuf->state.g2_lazy.mask[i] = 0;
         cmdbuf->state.g2_lazy.flush[i] = (struct panvk_cache_flush_info){0};
         continue;
      }
      panvk_per_arch(g2_flush_lazy_waits_ex)(cmdbuf, i, 0, PANVK_G2_LAZY_SITE_END);
   }
   panvk_per_arch(g2_cc_settle)(cmdbuf);
   if (cmdbuf->state.g2_track.carry) {
      /* Whoever recorded on the compute subqueue last may not have said what it wrote. */
      g2_track_check_compute(cmdbuf);
      /* The next submission decides whether its vertex/tiler work has to wait. */
      cmdbuf->state.g2_lazy.mask[PANVK_SUBQUEUE_VERTEX_TILER] = 0;
      cmdbuf->state.g2_lazy.flush[PANVK_SUBQUEUE_VERTEX_TILER] =
         (struct panvk_cache_flush_info){0};
      cmdbuf->state.g2_lazy.vt_any = false;
      /* From here on whoever asks for a builder adds nothing that depends on memory. */
      cmdbuf->state.g2_lazy.suppress = true;
   }
   if (cmdbuf->state.g2_track.sec)
      g2_sec_end(cmdbuf);
#endif
   flush_sync_points(cmdbuf);

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++) {
      struct cs_builder *b = &cmdbuf->state.cs[i].builder;

      if (!cs_is_valid(b)) {
         vk_command_buffer_set_error(&cmdbuf->vk,
                                     VK_ERROR_OUT_OF_DEVICE_MEMORY);
      } else {
         finish_cs(cmdbuf, i);
      }
   }

   if (panvk_g2_rec_opt() & PANVK_G2_REC_OPT_CS_FLUSH) {
      /* A chunk is a whole BO (alloc_cs_buffer()), and a subqueue rarely fills its last one. */
      struct panvk_pool_end ends[PANVK_SUBQUEUE_COUNT];
      unsigned count = 0;

      for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++) {
         const struct cs_builder *b = &cmdbuf->state.cs[i].builder;

         if (b->end_chunk)
            ends[count++] = (struct panvk_pool_end){b->end_chunk, b->end_pos * sizeof(uint64_t)};
      }
      panvk_pool_flush_maps_ends(&cmdbuf->cs_pool, ends, count);
   } else {
      panvk_pool_flush_maps(&cmdbuf->cs_pool);
   }
   panvk_pool_flush_maps(&cmdbuf->desc_pool);

   return vk_command_buffer_end(&cmdbuf->vk);
}

/* Experiment (debug.mesa.panvk.g2.vt.no.frag.wait): the vertex/tiler subqueue does not wait for
 * the fragment subqueue at barriers. Unsafe if a vertex shader reads what a fragment shader or an
 * attachment write produced before the barrier; only for measuring what the serialisation costs. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_vt_no_frag_wait, "PANVK_G2_VT_NO_FRAG_WAIT", false)
/* Experimental: rely on RUN_FRAGMENT's implicit read-only cache invalidation on the fragment
 * subqueue instead of an explicit FLUSH_CACHE2 and wait at each barrier. */
#if PAN_ARCH == 15
DEBUG_GET_ONCE_BOOL_OPTION(g2_frag_implicit_inv, "PANVK_G2_FRAG_IMPLICIT_INV", false)
/* Host accesses only count when the barrier's stage masks include HOST. Changes nothing:
 * normalize_dependency() has expanded MEMORY_READ/MEMORY_WRITE for the stages of the barrier
 * already, and drops those two bits, so that ALL_COMMANDS barriers never touch the L2. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_host_access_by_stage, "PANVK_G2_HOST_BY_STAGE", false)
/* Skip a cache flush a back-to-back barrier repeats on a subqueue that has no
 * new work to wait for. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_flush_dedup, "PANVK_G2_FLUSH_DEDUP", false)
/* Limit the visibility operation (read-only L1 invalidate) of a barrier to
 * the subqueues that run one of its destination stages. A barrier whose
 * destination is the fragment stages otherwise invalidates and waits on the
 * vertex/tiler and compute subqueues too, because their shaders could do the
 * same kind of read. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_inv_by_stage, "PANVK_G2_INV_BY_STAGE", true)
/* PANVK_G2_INV_LAZY (debug.mesa.panvk.g2.inv.lazy). What a barrier invalidates for vertex or
 * compute work are the read-only L1 caches, which only texture and image reads go through, and
 * few of those shaders have any. Bit 0 for the vertex/tiler and bit 1 for the compute subqueue:
 * leave it to the next draw or dispatch whose shader does. Needs PANVK_G2_INV_BY_STAGE. */
DEBUG_GET_ONCE_NUM_OPTION(g2_inv_lazy, "PANVK_G2_INV_LAZY", 3)

#if PAN_ARCH == 15
static uint32_t
g2_inv_lazy_mask(void)
{
   const unsigned mode = debug_get_option_g2_inv_by_stage() ? debug_get_option_g2_inv_lazy() : 0;

   return (mode & 1 ? BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER) : 0) |
          (mode & 2 ? BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE) : 0);
}

/* Takes the flush of subqueue i over when it can be left for later. */
static void
g2_inv_defer(struct panvk_cmd_buffer *cmdbuf, uint32_t i, struct panvk_cache_flush_info *flush)
{
   if (!(g2_inv_lazy_mask() & BITFIELD_BIT(i)) || flush->others == MALI_CS_OTHER_FLUSH_MODE_NONE ||
       flush->l2 != MALI_CS_FLUSH_MODE_NONE || flush->lsc != MALI_CS_FLUSH_MODE_NONE)
      return;

   flush->others = MALI_CS_OTHER_FLUSH_MODE_NONE;
   cmdbuf->state.g2_inv_owed |= BITFIELD_BIT(i);
   panvk_g2_rec_stat(PANVK_G2_REC_INV_DEFER);
}

/* Subqueue i is about to run a shader that reads images, and has done its waits. */
bool
panvk_per_arch(g2_inv_begin)(struct panvk_cmd_buffer *cmdbuf, uint32_t i)
{
   if (!(cmdbuf->state.g2_inv_owed & BITFIELD_BIT(i)))
      return false;

   struct cs_builder *b = &cmdbuf->state.cs[i].builder;
   struct cs_index flush_id = cs_scratch_reg32(b, 0);

   cs_move32_to(b, flush_id, 0);
   cs_flush_caches(b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_NONE,
                   MALI_CS_OTHER_FLUSH_MODE_INVALIDATE, flush_id,
                   cs_defer(SB_IMM_MASK, SB_ID(IMM_FLUSH)));
   cmdbuf->state.g2_inv_owed &= ~BITFIELD_BIT(i);
   panvk_g2_rec_stat(PANVK_G2_REC_INV_NOW);
   return true;
}

void
panvk_per_arch(g2_inv_now)(struct panvk_cmd_buffer *cmdbuf, uint32_t i)
{
   if (panvk_per_arch(g2_inv_begin)(cmdbuf, i))
      cs_wait_slot(&cmdbuf->state.cs[i].builder, SB_ID(IMM_FLUSH));
}
#endif
/* Measurement only, unsafe: drop parts of pipeline barriers that don't involve
 * the host. Bit 0 cross-subqueue waits, bit 1 fragment self-waits, bit 2
 * vertex/tiler and compute self-waits, bit 3 cache flushes. */
DEBUG_GET_ONCE_NUM_OPTION(g2_barrier_skip, "PANVK_G2_BARRIER_SKIP", 0)
/* Measurement only, unsafe: bit (i * 3 + j) drops subqueue i waiting on
 * subqueue j (0 vertex/tiler, 1 fragment, 2 compute). */
DEBUG_GET_ONCE_NUM_OPTION(g2_barrier_skip_pairs, "PANVK_G2_BARRIER_SKIP_PAIRS", 0)
/* Measurement only, not safe: drop the vertex/tiler (bit 0) or compute (bit 1) wait on the
 * fragment subqueue when no fragment shader recorded since that wait was last deferred
 * touched global memory. Sizes what tracking buffer accesses could save. */
DEBUG_GET_ONCE_NUM_OPTION(g2_skip_noglobal, "PANVK_G2_SKIP_NOGLOBAL", 0)
DEBUG_GET_ONCE_NUM_OPTION(g2_idvs_stage, "PANVK_G2_IDVS_STAGE", 0)
/* Measurement only, not safe: a deferred vertex/tiler (bit = site) or compute (bit = 8 + site)
 * wait on the fragment subqueue is dropped instead of emitted at the sites set here
 * (enum panvk_g2_lazy_site) when no fragment shader recorded before it touched global memory.
 * Draws whose vertex shader reads textures and conditional rendering keep it.
 * Bit 16: the vertex/tiler half asks for fragment shaders that wrote global memory instead, and a
 * draw leaves the wait deferred unless its vertex shader touches global memory too (the ceiling of
 * following buffers by address, vertex, index and uniform buffers taken as never written by the
 * GPU). Bit 17: signals and the end of the command buffer drop it in any case. Bit 18, with bit 16:
 * buffers never make a draw wait, as if no two shaders used the same range. Bit 19, safe on its
 * own: barriers hand out no fragment tokens (PANVK_G2_BARRIER_SB), whoever really waits asks for
 * one then; tokens of dropped waits otherwise pile up until the cap or the end of the command
 * buffer forces the wait after all. Bit 20: textures read by vertex shaders never make a draw
 * wait, as if none had been an attachment. Bit 21: the signal half of bit 17. */
DEBUG_GET_ONCE_NUM_OPTION(g2_skip_clean_sites, "PANVK_G2_SKIP_CLEAN_SITES", 0)

unsigned
panvk_per_arch(g2_vt_follow_buffers)(void)
{
   return (debug_get_option_g2_skip_clean_sites() >> 16) & 21;
}
/* PANVK_G2_VT_TRACK (debug.mesa.panvk.g2.vt.track), default 104674: follow by address what the
 * fragment and compute subqueues write, see panvk_g2_track.h. Bits 5 and 6 let the tiler run next to
 * the fragment work of earlier passes. Bit 11 lets buffer copies between passes go ahead of the
 * fragment work. Bit 0: only count which draws
 * would still have to wait (with PANVK_G2_DIAGNOSTICS), nothing recorded changes. Bit 1: the
 * vertex/tiler subqueue leaves the waits of pipeline barriers (PANVK_G2_QUIET_SKIP bit 1)
 * pending until a draw touches memory the work waited for wrote, a vertex shader reads a
 * texture, or the command buffer ends. Needs PANVK_G2_BARRIER_SB.
 * Pricing only, they lose dependencies: bit 2 takes the work of earlier command buffers as known
 * to write nothing, bit 3 drops the waits still pending at the end of a command buffer, bit 4
 * lets vertex shaders that read textures go on without a wait.
 * Bit 5: a vertex shader that reads textures only waits when one of them lies in memory the work
 * waited for wrote. Without it every such draw waits.
 * Bit 6, kbase only: the vertex/tiler subqueue does not wait at the end of a command buffer, nor
 * for work of earlier ones it has not waited for; the submission compares what that work wrote
 * with every buffer alive and with the images read by its vertex shaders, and waits there.
 * Bit 7: a vertex shader that loads through device addresses waits only when the work waited for
 * wrote to a buffer whose address can be had. Without it every such draw waits.
 * Bit 8: log every 5 s how often and why a submission waited.
 * Bit 12, with bits 1 and 11: a dispatch goes ahead of the fragment and vertex/tiler work the
 * compute subqueue would wait for when it reads no buffer and no image that work writes, and
 * writes none that it touches; what a dispatch writes to storage images is listed as well. On by
 * default. Bit 13, with bit 12 or 14: whatever it touches, wrong, as a check of tests only.
 * Bit 14, with bit 1 and PANVK_G2_BARRIER_SB: the same among dispatches. At a barrier the compute
 * subqueue does not wait for its own work but for what comes next that depends on it: a dispatch
 * or vkCmdFillBuffer that reads what that work wrote or writes what it touched, or anything it is
 * not known of what it touches.
 * Bit 15: a null image descriptor touches no memory, and the descriptors of small partially bound
 * bindings are null until written. Without it an array of mip levels with unused elements counts
 * as unknown memory, and what follows the dispatch waits for it. On by default.
 * Bit 16: texel buffers, uniform and storage, are listed like the other buffers of a shader.
 * Without it a shader with one may touch anything. D3D11 typed buffers are texel buffers. On by
 * default. */
DEBUG_GET_ONCE_NUM_OPTION(g2_vt_track, "PANVK_G2_VT_TRACK", -1)

unsigned
panvk_per_arch(g2_vt_track)(void)
{
   static int value = -1;
   int v = p_atomic_read_relaxed(&value);

   if (unlikely(v < 0)) {
      v = debug_get_option_g2_vt_track();
      const bool set = v >= 0;
      /* 2274 = bits 1, 5, 6, 7, 11. */
      if (!set)
         v = 2274 | 4096 | 32768 | 65536;
      mesa_logi("panvk g2: vt.track=%d (%s)", v, set ? "set" : "default");
      p_atomic_set(&value, v);
   }
   return v;
}

/* PANVK_G2_IDVS_EARLY: 1 shades varyings with positions, on the vertex/tiler subqueue,
 * instead of when the fragment subqueue gets to the draw. Then the fragment work reads no memory of
 * the vertex shader, and a copy that goes ahead of it (VT_TRACK bit 11) need not avoid that memory.
 * 2, the default: once copies often wait for that and nothing else. Applications that
 * update constants in place between draws otherwise make the next draw wait for all fragment work.
 * 6, unsafe, a negative control for tests: as 2, but the hardware shades them late all the same. */
DEBUG_GET_ONCE_NUM_OPTION(g2_idvs_early, "PANVK_G2_IDVS_EARLY", 2)

unsigned
panvk_per_arch(g2_idvs_early)(void)
{
   return debug_get_option_g2_idvs_early();
}

/* PANVK_G2_IDVS_EARLY=2: early from the 16th such copy in 64 command buffers on. With varyings
 * shaded early there is none left to count, so every 8192 command buffers it is found out anew. */
#define G2_EARLY_WAITS 16

static bool
g2_early_begin(struct panvk_device *dev)
{
   const unsigned mode = panvk_per_arch(g2_idvs_early)() & 3;

   if (mode != 2)
      return mode == 1;

   const uint32_t n = p_atomic_inc_return(&dev->g2_early.begun);
   if (n % 64 == 0)
      p_atomic_set(&dev->g2_early.waits, 0);
   if (n % 8192 == 0)
      p_atomic_set(&dev->g2_early.on, false);
   return p_atomic_read(&dev->g2_early.on);
}

/* PANVK_G2_BARRIER_SB (debug.mesa.panvk.g2.barrier.sb), default 3, 0 turns it off. N > 0: a subqueue
 * that has to wait for another one at a barrier takes a token from a shared scoreboard entry
 * instead of waiting on the other's sync object, the way the vendor driver orders its queues
 * (one entry per ordered pair of subqueues: SHARED_SB_INC on the source where it signalled its
 * sync object, SHARED_SB_DEC on the waiter). A queue blocked on a sync object is taken off its
 * hardware interface by the firmware and put back when the object changes; one blocked on a
 * scoreboard entry stays where it is. Sync points keep their meaning: the source's relative sync
 * point still counts its signals, only the object is no longer written, and every wait on a
 * subqueue sync object goes through g2_sbw_wait(). A wait for a point that has no token for the
 * waiter (PANVK_G2_QUIET_SKIP waits for older points) puts one at the source's current position.
 * N is the most tokens left in one entry: a waiter whose waits are still deferred takes the older
 * ones before the source puts another. Every command buffer leaves the entries empty. Errors are
 * not handed on to the waiter. */
DEBUG_GET_ONCE_NUM_OPTION(g2_barrier_sb, "PANVK_G2_BARRIER_SB", 3)
/* Probes for what the firmware accepts in SHARED_SB_INC: scoreboard slots added to every token's
 * defer mask, and the entry used in place of 7 (compute to fragment). An immediate-mode
 * SHARED_SB_INC with an empty mask is FATAL_CS_INVALID_INSTRUCTION on this firmware (any non-zero
 * mask is accepted, the vendor driver always passes 0xfffc), so a token
 * with nothing to wait for is deferred on the load/store slot. */
DEBUG_GET_ONCE_NUM_OPTION(g2_barrier_sb_mask, "PANVK_G2_BARRIER_SB_MASK", 0)
DEBUG_GET_ONCE_NUM_OPTION(g2_barrier_sb_e7, "PANVK_G2_BARRIER_SB_E7", 7)
/* Defer barrier waits of the compute subqueue until it records something, and
 * the vertex/tiler wait on the fragment subqueue until a draw could observe
 * fragment output (see panvk_cmd_buffer.h, g2_lazy). */
DEBUG_GET_ONCE_BOOL_OPTION(g2_lazy_waits, "PANVK_G2_LAZY_WAITS", false)
/* Bit 0: a source subqueue with no work since its last barrier signal does
 * not signal again; its waiters wait for that signal and for what it had
 * waited for, unless they already have (see panvk_cmd_buffer.h, g2_quiet).
 * Bit 1 as well: pipeline barriers leave their waits pending (g2_lazy) until
 * the waiting subqueue records anything or signals, or for the vertex/tiler
 * subqueue a render pass starts. */
DEBUG_GET_ONCE_NUM_OPTION(g2_quiet_skip, "PANVK_G2_QUIET_SKIP", 3)
/* PANVK_G2_VT_SPLIT (default 0). Bit 0: when a render pass starts with vertex/tiler waits
 * deferred on the compute subqueue (or others), emit only those; a deferred wait on the
 * fragment subqueue stays with the draw path's rules, as when it is deferred alone. */
DEBUG_GET_ONCE_NUM_OPTION(g2_vt_split, "PANVK_G2_VT_SPLIT", 0)

unsigned
panvk_per_arch(g2_vt_split)(void)
{
   return debug_get_option_g2_vt_split();
}
DEBUG_GET_ONCE_NUM_OPTION(g2_owed_compute, "PANVK_G2_OWED_COMPUTE", 0)
/* Bit 0: fragment jobs list the buffers they write as IRD buffers and use
 * image-region serialisation (FLAGS_3), as the vendor driver does. Bit 1 as
 * well: pipeline barriers that only order fragment work after fragment work
 * drop the fragment subqueue's self-wait and read-only cache invalidation,
 * leaving the ordering to IRD and RUN_FRAGMENT's implicit invalidation. */
/* The fragment job after such a barrier still drains first unless it writes
 * the same targets as every fragment job since the last drain: IRD orders
 * accesses to a job's own outputs, but not a later job's writes to what an
 * earlier one samples (write-after-read). Bit 2, measurement only, unsafe:
 * skip that check, as the vendor driver does. */
/* Bit 3 (with bit 1): such a job sets IRD tile writeback wait instead of
 * draining in the command stream, when it is the only fragment job since the
 * last drain or writeback wait (the wait is only known to order a job after
 * its direct predecessor). */
/* Bit 4 (with bit 1): such barriers are relaxed too when other subqueues
 * wait on the fragment subqueue; their signal is deferred on the fragment
 * iterators instead of draining first. Unsafe on its own (27):
 * while other processes render, the waiter can run before the fragment job has
 * written its targets, whichever way the signal is sent (PANVK_G2_BARRIER_SB 3 or 0). */
/* Bit 5 (with bit 4): keep the barrier's read-only cache invalidation (texture and other
 * caches the waiter reads through), issued asynchronously after the fragment iterators and
 * before the deferred signal, instead of dropping it. Bit 4 dropped it as if only fragment
 * jobs waited, which get it implicitly from RUN_FRAGMENT; a compute copy does not.
 * Default 59 (bits 0, 1, 3, 4, 5). */
/* Bit 6, for comparison: a pass on the same targets waits like one on others (bit 3) instead of
 * overlapping the one before. Bit 7, unsafe, a negative control: such a pass still reads the CRCs
 * (g2_ird_no_crc_read()). */
DEBUG_GET_ONCE_NUM_OPTION(g2_ird, "PANVK_G2_IRD", 59)

/* PANVK_G2_PASS_MERGE. Bit 0: a render pass on the attachments of the one before it goes on with
 * that pass's tiler context and fragment job instead of writing the attachments back and loading
 * them again, as long as nothing in between or in it needs the first job done (see
 * panvk_cmd_buffer.h, g2_pm). Emulators can end a pass for every constant buffer update.
 * Default 1.
 * Bit 1, unsafe, a negative control for tests: compute work does not wait for a held job. */
DEBUG_GET_ONCE_NUM_OPTION(g2_pass_merge, "PANVK_G2_PASS_MERGE", 1)

unsigned
panvk_per_arch(g2_pass_merge)(void)
{
   return debug_get_option_g2_pass_merge();
}

bool
panvk_per_arch(g2_pm_sync_ok)(void)
{
   /* Waits stay pending until somebody needs them, tokens stand for any point, and barriers leave
    * the order of fragment jobs to IRD even when other subqueues wait. */
   return debug_get_option_g2_barrier_sb() &&
          (debug_get_option_g2_lazy_waits() || (debug_get_option_g2_quiet_skip() & 2)) &&
          !debug_get_option_g2_owed_compute() && (panvk_per_arch(g2_ird_mode)() & 16) &&
          (panvk_per_arch(g2_vt_track)() & (2 | 2048)) == (2 | 2048);
}

unsigned
panvk_per_arch(g2_ird_mode)(void)
{
   unsigned mode = debug_get_option_g2_ird();
   if (mode & 32)
      mode |= 16;
   if (mode & 28)
      mode |= 2;
   if (mode & 2)
      mode |= 1;
   return mode;
}
#endif

static void
add_execution_dependency(uint32_t wait_masks[static PANVK_SUBQUEUE_COUNT],
                         VkPipelineStageFlags2 src_stages,
                         VkPipelineStageFlags2 dst_stages)
{
   /* convert stages to subqueues */
   uint32_t src_subqueues = 0;
   uint32_t dst_subqueues = 0;
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      const VkPipelineStageFlags2 subqueue_stages = panvk_get_subqueue_stages(i);
      if (src_stages & subqueue_stages)
         src_subqueues |= BITFIELD_BIT(i);
      if (dst_stages & subqueue_stages)
         dst_subqueues |= BITFIELD_BIT(i);
   }

   const bool dst_host = dst_stages & VK_PIPELINE_STAGE_2_HOST_BIT;

   /* nothing to wait */
   if (!src_subqueues || (!dst_subqueues && !dst_host))
      return;

   u_foreach_bit(i, dst_subqueues) {
      /* each dst subqueue should wait for all src subqueues */
      uint32_t wait_mask = src_subqueues;

      switch (i) {
      case PANVK_SUBQUEUE_VERTEX_TILER:
         /* Indirect draw buffers are read from the command stream, and
          * load/store operations are synchronized with the LS scoreboard
          * immediately after the read, so no need to wait in that case.
          */
         if ((src_stages & panvk_get_subqueue_stages(i)) ==
             VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT)
            wait_mask &= ~BITFIELD_BIT(i);
         if (PAN_ARCH == 15 && debug_get_option_g2_vt_no_frag_wait())
            wait_mask &= ~BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT);
         break;
      case PANVK_SUBQUEUE_FRAGMENT:
         /* The fragment subqueue always waits for the tiler subqueue already.
          * Explicit waits can be skipped.
          */
         wait_mask &= ~BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
         break;
      default:
         break;
      }

      wait_masks[i] |= wait_mask;
   }

   /* The host does not wait for src subqueues.  All src subqueues should
    * self-wait instead.
    *
    * Also, our callers currently expect src subqueues to self-wait when there
    * are dst subqueues.  Until that changes, make all src subqueues self-wait.
    */
   if (dst_host || dst_subqueues) {
      u_foreach_bit(i, src_subqueues)
         wait_masks[i] |= BITFIELD_BIT(i);
   }
}

static void
add_memory_dependency(struct panvk_cache_flush_info *cache_flush,
                      VkAccessFlags2 src_access, VkAccessFlags2 dst_access)
{
   /* Note on the cache organization:
    *
    * - L2 cache is unified, so all changes to this cache are automatically
    *   visible to all GPU sub-components (shader cores, tiler, ...). This
    *   means we only need to flush when the host (AKA CPU) is involved.
    * - LS caches (which are basically just read-write L1 caches) are coherent
    *   with each other and with the L2 cache, so again, we only need to flush
    *   when the host is involved.
    * - Other read-only L1 caches (like the ones in front of the texture unit)
    *   are not coherent with the LS or L2 caches, and thus need to be
    *   invalidated any time a write happens.
    *
    * Translating to the Vulkan memory model:
    *
    * - The device domain is the L2 cache.
    * - An availability operation from device writes to the device domain is
    *   nop.
    * - A visibility operation from the device domain to device accesses that
    *   are coherent with L2/LS is nop.
    * - A visibility operation from the device domain to device accesses that
    *   are incoherent with L2/LS invalidates the other RO L1 caches.
    * - A host-to-device domain operation invalidates all caches.
    * - A device-to-host domain operation flushes L2/LS.
    */
   const VkAccessFlags2 ro_l1_access =
      VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
      VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
      VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
      VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT;

   /* visibility op */
   if (dst_access & ro_l1_access)
      cache_flush->others |= MALI_CS_OTHER_FLUSH_MODE_INVALIDATE;

   /* host-to-device domain op */
   if (src_access & VK_ACCESS_2_HOST_WRITE_BIT) {
      cache_flush->l2 |= MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE;
      cache_flush->lsc |= MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE;
      cache_flush->others |= MALI_CS_OTHER_FLUSH_MODE_INVALIDATE;
   }

   /* device-to-host domain op */
   if (dst_access & (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT)) {
      cache_flush->l2 |= MALI_CS_FLUSH_MODE_CLEAN;
      cache_flush->lsc |= MALI_CS_FLUSH_MODE_CLEAN;
   }
}

/* vk_filter_{src,dst}_access_flags2 test every access type against the stage
 * mask, and a barrier calls them eight times (normalize_dependency, then per
 * subqueue). Both are pure and games
 * pass the same few (stages, access) pairs, so remember the last ones per
 * thread. A zeroed entry is right as it is: both filters give 0 for (0, 0). */
#define PANVK_ACCESS_MEMO 16

struct panvk_access_memo {
   VkPipelineStageFlags2 stages;
   VkAccessFlags2 access, result;
};

static thread_local struct panvk_access_memo
   panvk_src_access_memo[PANVK_ACCESS_MEMO],
   panvk_dst_access_memo[PANVK_ACCESS_MEMO];

static inline struct panvk_access_memo *
panvk_access_memo_get(struct panvk_access_memo *memo,
                      VkPipelineStageFlags2 stages, VkAccessFlags2 access)
{
   const uint64_t h =
      (stages ^ (access * 0x9e3779b97f4a7c15ull)) * 0xbf58476d1ce4e5b9ull;
   return &memo[h >> 60];
}

static VkAccessFlags2
panvk_filter_src_access(VkPipelineStageFlags2 stages, VkAccessFlags2 access)
{
   struct panvk_access_memo *m =
      panvk_access_memo_get(panvk_src_access_memo, stages, access);

   if (m->stages != stages || m->access != access) {
      m->stages = stages;
      m->access = access;
      m->result = vk_filter_src_access_flags2(stages, access);
   }
   return m->result;
}

static VkAccessFlags2
panvk_filter_dst_access(VkPipelineStageFlags2 stages, VkAccessFlags2 access)
{
   struct panvk_access_memo *m =
      panvk_access_memo_get(panvk_dst_access_memo, stages, access);

   if (m->stages != stages || m->access != access) {
      m->stages = stages;
      m->access = access;
      m->result = vk_filter_dst_access_flags2(stages, access);
   }
   return m->result;
}

static void
collect_cache_flush_info(enum panvk_subqueue_id subqueue,
                         struct panvk_cache_flush_info *cache_flush,
                         struct panvk_sync_scope src, struct panvk_sync_scope dst)
{
   /* limit access to the subqueue and host */
   VkPipelineStageFlags2 src_host = VK_PIPELINE_STAGE_2_HOST_BIT;
   VkPipelineStageFlags2 dst_host = VK_PIPELINE_STAGE_2_HOST_BIT;
#if PAN_ARCH == 15
   if (debug_get_option_g2_host_access_by_stage()) {
      src_host &= src.stages;
      dst_host &= dst.stages;
   }
#endif
   const VkPipelineStageFlags2 subqueue_stages = panvk_get_subqueue_stages(subqueue);
   VkAccessFlags2 src_access =
      panvk_filter_src_access(subqueue_stages | src_host, src.access);
   VkPipelineStageFlags2 dst_stages = subqueue_stages;
#if PAN_ARCH == 15
   if (debug_get_option_g2_inv_by_stage())
      dst_stages &= dst.stages;
#endif
   VkAccessFlags2 dst_access =
      panvk_filter_dst_access(dst_stages | dst_host, dst.access);

#if PAN_ARCH == 15
   /* RUN_FRAGMENT invalidates the read-only L1 caches itself since v13, so
    * the fragment subqueue only needs the explicit invalidate around host
    * accesses. */
   if (subqueue == PANVK_SUBQUEUE_FRAGMENT &&
       debug_get_option_g2_frag_implicit_inv()) {
      struct panvk_cache_flush_info tmp = {0};
      add_memory_dependency(&tmp, src_access, dst_access);
      if (tmp.l2 == MALI_CS_FLUSH_MODE_NONE && tmp.lsc == MALI_CS_FLUSH_MODE_NONE)
         tmp.others = MALI_CS_OTHER_FLUSH_MODE_NONE;
      cache_flush->l2 |= tmp.l2;
      cache_flush->lsc |= tmp.lsc;
      cache_flush->others |= tmp.others;
      return;
   }
#endif

   add_memory_dependency(cache_flush, src_access, dst_access);
}

#if PAN_ARCH == 15
struct g2_scope_memo {
   struct panvk_sync_scope src, dst;
   VkPipelineStageFlags2 exec_src;
   uint32_t waits[PANVK_SUBQUEUE_COUNT];
   struct panvk_cache_flush_info flush[PANVK_SUBQUEUE_COUNT];
};

static const struct g2_scope_memo *
g2_scope_lookup(struct panvk_sync_scope src, struct panvk_sync_scope dst,
                VkPipelineStageFlags2 exec_src)
{
   static thread_local struct g2_scope_memo cache[8];
   const uint64_t h = (src.stages ^ (dst.stages << 1) ^ (src.access << 3) ^
                       (dst.access << 5)) * 0x9e3779b97f4a7c15ull;
   struct g2_scope_memo *m = &cache[h >> 61];

   if (m->exec_src != exec_src || m->src.stages != src.stages ||
       m->src.access != src.access ||
       m->dst.stages != dst.stages || m->dst.access != dst.access) {
      *m = (struct g2_scope_memo){.src = src, .dst = dst, .exec_src = exec_src};
      add_execution_dependency(m->waits, exec_src, dst.stages);
      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
         collect_cache_flush_info(i, &m->flush[i], src, dst);
   }

   return m;
}
#endif

static void
collect_cs_deps(struct panvk_cmd_buffer *cmdbuf, const VkDependencyInfo *info,
                struct panvk_sync_scope src, struct panvk_sync_scope dst,
                struct panvk_cs_deps *deps)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   uint32_t wait_masks[PANVK_SUBQUEUE_COUNT] = {0};
   VkPipelineStageFlags2 exec_src = src.stages;

#if PAN_ARCH == 15
   /* With varyings shaded late (PANVK_IDVS_SHADING_MODE) the vertex shaders of earlier draws are
    * done, and through with their buffers, when the fragment jobs are. Whether that goes for a
    * command buffer is decided when it begins, so ask what earlier ones may have used. */
   if ((panvk_per_arch(g2_idvs_early)() & 3) != 1 && !cmdbuf->state.gfx.render.tiler &&
       !inherits_render_ctx(cmdbuf) &&
       (exec_src & (VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
                    VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT)))
      exec_src |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
   const struct g2_scope_memo *memo = g2_scope_lookup(src, dst, exec_src);
   memcpy(wait_masks, memo->waits, sizeof(wait_masks));
#else
   add_execution_dependency(wait_masks, exec_src, dst.stages);
#endif

   if (cmdbuf->state.gfx.render.tiler || inherits_render_ctx(cmdbuf)) {
      if (info->dependencyFlags & VK_DEPENDENCY_BY_REGION_BIT) {
         /* Instead of doing an actual fragment job dependency, use a FB
          * barrier instead.
          */
         deps->needs_fb_barrier = true;
         wait_masks[PANVK_SUBQUEUE_FRAGMENT] &=
            ~BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT);
      }

      /* From the Vulkan 1.4.335 spec:
       *
       *    VUID-vkCmdPipelineBarrier-dependencyFlags-07891
       *
       *    "If vkCmdPipelineBarrier is called within a render pass
       *    instance, and the source stage masks of any memory barriers
       *    include framebuffer-space stages, then dependencyFlags must
       *    include VK_DEPENDENCY_BY_REGION_BIT"
       */
      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
         assert(!(wait_masks[i] & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)));

      /* skip the tiler subqueue self-wait because we use the same
       * scoreboard slot for the idvs jobs
       */
      if (wait_masks[PANVK_SUBQUEUE_VERTEX_TILER] &
          BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER)) {
         /* the self-wait is still needed to synchronize across subqueues
          * though, so we can't drop it if any other subqueues wait on the
          * tiler subqueue
          */
         bool self_wait_needed = false;
         for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
            if (i != PANVK_SUBQUEUE_VERTEX_TILER)
               self_wait_needed |=
                  wait_masks[i] & BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
         }

         if (!self_wait_needed)
            wait_masks[PANVK_SUBQUEUE_VERTEX_TILER] &=
               ~BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
      }
   }

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (wait_masks[i] & BITFIELD_BIT(i)) {
         /* We need to self-wait for all previously submitted jobs, and given
          * the iterator scoreboard is a moving target, we just wait for the
          * whole dynamic scoreboard range.
          */
         deps->src[i].wait_sb_mask |= dev->csf.sb.all_iters_mask;
      }

#if PAN_ARCH == 15
      deps->src[i].cache_flush.l2 |= memo->flush[i].l2;
      deps->src[i].cache_flush.lsc |= memo->flush[i].lsc;
      deps->src[i].cache_flush.others |= memo->flush[i].others;
#else
      collect_cache_flush_info(i, &deps->src[i].cache_flush, src, dst);
#endif

      deps->dst[i].wait_subqueue_mask |= wait_masks[i];
   }

#if PAN_ARCH == 15
   /* A subqueue that only reads invalidates its caches before it waits, and RUN_FRAGMENT does so
    * before it loads the old contents of the attachments. When vertex or compute work reads what
    * the fragment subqueue wrote, that is too early: the fragment subqueue does it once its jobs
    * are done, too. Whatever the access masks say: the write can have been in an earlier barrier
    * of a chain, and the read in a later one. */
   if ((src.stages & panvk_get_subqueue_stages(PANVK_SUBQUEUE_FRAGMENT)) &&
       (dst.stages & (panvk_get_subqueue_stages(PANVK_SUBQUEUE_VERTEX_TILER) |
                      panvk_get_subqueue_stages(PANVK_SUBQUEUE_COMPUTE))) &&
       debug_get_option_g2_inv_by_stage())
      deps->g2_frag_inv = true;
#endif
}

static void
normalize_dependency(struct panvk_sync_scope *src,
                     struct panvk_sync_scope *dst,
                     uint32_t src_qfi, uint32_t dst_qfi)
{
   /* Perform queue family ownership transfer if src and dst are unequal. */
   if (src_qfi != dst_qfi) {
      /* queue family acquire operation */
      switch (src_qfi) {
      case VK_QUEUE_FAMILY_EXTERNAL:
         /* no execution dependency and no availability operation */
         *src = (struct panvk_sync_scope){VK_PIPELINE_STAGE_2_NONE,
                                          VK_ACCESS_2_NONE};
         break;
      case VK_QUEUE_FAMILY_FOREIGN_EXT:
         /* treat the foreign queue as the host */
         *src = (struct panvk_sync_scope){VK_PIPELINE_STAGE_2_HOST_BIT,
                                          VK_ACCESS_2_HOST_WRITE_BIT};
         break;
      default:
         break;
      }

      /* queue family release operation */
      switch (dst_qfi) {
      case VK_QUEUE_FAMILY_EXTERNAL:
         /* no execution dependency and no visibility operation */
         *dst = (struct panvk_sync_scope){VK_PIPELINE_STAGE_2_NONE,
                                          VK_ACCESS_2_NONE};
         break;
      case VK_QUEUE_FAMILY_FOREIGN_EXT:
         /* treat the foreign queue as the host */
         *dst = (struct panvk_sync_scope){VK_PIPELINE_STAGE_2_HOST_BIT,
                                          VK_ACCESS_2_HOST_WRITE_BIT};
         break;
      default:
         break;
      }
   }

   src->stages = vk_expand_src_stage_flags2(src->stages);
   src->access = panvk_filter_src_access(src->stages, src->access);
   dst->stages = vk_expand_dst_stage_flags2(dst->stages);
   dst->access = panvk_filter_dst_access(dst->stages, dst->access);
}

/* PAN_G2_BDA_PUSH: the constants a fragment shader reads through push constant
 * pointers are copied by the vertex/tiler subqueue when it reaches the draw.
 * A buffer write the fragment stage has to see must therefore be finished
 * before that subqueue goes on, not only before the fragment subqueue does.
 * Image barriers are left alone, they do not cover buffer contents. Barriers
 * inside a render pass too: its fragment job has not been issued yet, and a
 * buffer written and read by fragment shaders of one pass is not covered.
 *
 * Promoted words only come from loads through buffer device addresses, so they can only read
 * a buffer created with SHADER_DEVICE_ADDRESS usage. A device that has not created one (and
 * has not loaded a shader with promoted words) keeps its barriers as recorded: a game that
 * holds back fragment work only, to let the tiler run ahead, would otherwise wait at every one
 * of them for nothing. The buffer is created before anything can write to it, so no barrier
 * that matters is recorded before the flag is set. The feature bit is not enough: games
 * enable it without using it. PANVK_G2_BDA_WIDEN_ALWAYS=1
 * (debug.mesa.panvk.g2.bda.widen.always) widens on every device, as before. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_bda_widen_always, "PANVK_G2_BDA_WIDEN_ALWAYS", false)
/* PANVK_G2_BDA_WIDEN_NEVER (debug.mesa.panvk.g2.bda.widen.never): measurement only, a buffer
 * written by a fragment or compute job right before a barrier may be copied too early. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_bda_widen_never, "PANVK_G2_BDA_WIDEN_NEVER", false)
/* PANVK_G2_BDA_WIDEN_TRACK (debug.mesa.panvk.g2.bda.widen.track, default 1): a
 * barrier is only widened when one of its source subqueues has had buffer-writing work
 * recorded since the vertex/tiler subqueue last waited for it (state.g2_vt_synced). */
DEBUG_GET_ONCE_BOOL_OPTION(g2_bda_widen_track, "PANVK_G2_BDA_WIDEN_TRACK", true)

#if PAN_ARCH == 15
static bool
g2_writes_buffers(const struct panvk_sync_scope *src)
{
   return src->access &
          (VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
           VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT |
           VK_ACCESS_2_TRANSFORM_FEEDBACK_WRITE_BIT_EXT |
           VK_ACCESS_2_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT);
}

static bool
g2_fs_reads_buffers(const struct panvk_sync_scope *dst)
{
   return (dst->stages & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) &&
          (dst->access & (VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                          VK_ACCESS_2_SHADER_READ_BIT));
}
#endif

static void
g2_bda_push_widen_dst(struct panvk_cmd_buffer *cmdbuf,
                      const struct panvk_sync_scope *src,
                      struct panvk_sync_scope *dst)
{
#if PAN_ARCH == 15
   if (!((pan_g2_bda_push() | pan_g2_ubo_push()) & 1))
      return;
   if (cmdbuf->state.gfx.render.tiler || inherits_render_ctx(cmdbuf))
      return;
   /* Only writes that can land in a buffer matter. A barrier whose source is
    * attachment writes alone (what a game records between passes) keeps the
    * tiler free to run ahead of the previous pass's fragment job. */
   if (!g2_writes_buffers(src) || !g2_fs_reads_buffers(dst))
      return;

   panvk_g2_rec_stat(PANVK_G2_REC_WIDEN_ELIG);
   if (debug_get_option_g2_bda_widen_never())
      return;
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   if (!p_atomic_read(&dev->g2_bda_buffer_seen) && !p_atomic_read(&dev->g2_promo_seen) &&
       !debug_get_option_g2_bda_widen_always())
      return;

   uint32_t src_subqueues = 0;
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (i != PANVK_SUBQUEUE_VERTEX_TILER && (src->stages & panvk_get_subqueue_stages(i)))
         src_subqueues |= BITFIELD_BIT(i);
   }
   if (debug_get_option_g2_bda_widen_track() && !debug_get_option_g2_bda_widen_always() &&
       !(src_subqueues & ~cmdbuf->state.g2_vt_synced))
      return;

   panvk_g2_rec_stat(PANVK_G2_REC_WIDEN_APPLIED);
   dst->stages |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
#endif
}

#if PAN_ARCH == 15
/* The vertex/tiler subqueue waits at a pipeline barrier for all the subqueues in mask have done so
 * far, unless a switch takes the wait away or leaves it pending. A wait for an event is no such
 * thing: more may have been recorded since it was set. */
static void
g2_vt_waits(struct panvk_cmd_buffer *cmdbuf, uint32_t mask)
{
   if (debug_get_option_g2_lazy_waits() || debug_get_option_g2_vt_no_frag_wait())
      return;
   cmdbuf->state.g2_vt_synced |= mask & ~BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      cmdbuf->state.g2_vt_owed[i] &= ~cmdbuf->state.g2_vt_synced;
}

static void
g2_vt_wait_for(struct panvk_cmd_buffer *cmdbuf, uint32_t mask)
{
   const VkMemoryBarrier2 barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = (mask & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)
                          ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : 0) |
                      (mask & BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE)
                          ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : 0),
      .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
      .dstAccessMask = VK_ACCESS_2_UNIFORM_READ_BIT,
   };
   const VkDependencyInfo info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &barrier,
   };

   panvk_g2_rec_stat(PANVK_G2_REC_WIDEN_APPLIED);
   panvk_per_arch(CmdPipelineBarrier2)(panvk_cmd_buffer_to_handle(cmdbuf), &info);
}

/* g2_bda_push_widen_dst() sees one barrier. The write and the fragment shader that reads it can
 * be two or more apart: compute -> colour output, then colour output -> fragment shader. The
 * fragment subqueue follows, but the vertex/tiler subqueue, which copies the constants, was in
 * neither. So keep what the later work of a subqueue comes after that the vertex/tiler subqueue
 * has not waited for, and when a barrier hands that on to a fragment shader that reads buffers,
 * make it wait first. Image barriers hand on the order as well, but let nobody see a buffer. */
void
panvk_per_arch(g2_vt_relay)(struct panvk_cmd_buffer *cmdbuf, const VkDependencyInfo *info)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   uint8_t *owed = cmdbuf->state.g2_vt_owed;
   uint8_t next[PANVK_SUBQUEUE_COUNT];
   uint32_t now = 0;

   if (!((pan_g2_bda_push() | pan_g2_ubo_push()) & 1) || cmdbuf->state.gfx.render.tiler ||
       inherits_render_ctx(cmdbuf) || debug_get_option_g2_bda_widen_never() ||
       (!p_atomic_read(&dev->g2_bda_buffer_seen) && !p_atomic_read(&dev->g2_promo_seen) &&
        !debug_get_option_g2_bda_widen_always()))
      return;

   memcpy(next, owed, sizeof(next));
   const uint32_t buffers = info->memoryBarrierCount + info->bufferMemoryBarrierCount;
   for (uint32_t k = 0; k < buffers + info->imageMemoryBarrierCount; k++) {
      struct panvk_sync_scope src, dst;
      uint32_t src_qfi = VK_QUEUE_FAMILY_IGNORED, dst_qfi = VK_QUEUE_FAMILY_IGNORED;

      if (k < info->memoryBarrierCount) {
         const VkMemoryBarrier2 *b = &info->pMemoryBarriers[k];
         src = (struct panvk_sync_scope){b->srcStageMask, b->srcAccessMask};
         dst = (struct panvk_sync_scope){b->dstStageMask, b->dstAccessMask};
      } else if (k < buffers) {
         const VkBufferMemoryBarrier2 *b =
            &info->pBufferMemoryBarriers[k - info->memoryBarrierCount];
         src = (struct panvk_sync_scope){b->srcStageMask, b->srcAccessMask};
         dst = (struct panvk_sync_scope){b->dstStageMask, b->dstAccessMask};
         src_qfi = b->srcQueueFamilyIndex;
         dst_qfi = b->dstQueueFamilyIndex;
      } else {
         const VkImageMemoryBarrier2 *b = &info->pImageMemoryBarriers[k - buffers];
         src = (struct panvk_sync_scope){b->srcStageMask, b->srcAccessMask};
         dst = (struct panvk_sync_scope){b->dstStageMask, b->dstAccessMask};
         src_qfi = b->srcQueueFamilyIndex;
         dst_qfi = b->dstQueueFamilyIndex;
      }
      normalize_dependency(&src, &dst, src_qfi, dst_qfi);

      /* The vertex/tiler subqueue waits for the sources itself then. */
      if (dst.stages & panvk_get_subqueue_stages(PANVK_SUBQUEUE_VERTEX_TILER))
         continue;

      uint32_t before = 0;
      for (uint32_t i = PANVK_SUBQUEUE_FRAGMENT; i <= PANVK_SUBQUEUE_COMPUTE; i++) {
         if (src.stages & panvk_get_subqueue_stages(i))
            before |= owed[i];
      }
      before &= ~cmdbuf->state.g2_vt_synced;
      if (k < buffers && g2_fs_reads_buffers(&dst))
         now |= before;
      if (k < buffers && g2_writes_buffers(&src)) {
         for (uint32_t i = PANVK_SUBQUEUE_FRAGMENT; i <= PANVK_SUBQUEUE_COMPUTE; i++) {
            if (src.stages & panvk_get_subqueue_stages(i))
               before |= BITFIELD_BIT(i) & ~cmdbuf->state.g2_vt_synced;
         }
      }
      for (uint32_t i = PANVK_SUBQUEUE_FRAGMENT; before && i <= PANVK_SUBQUEUE_COMPUTE; i++) {
         if (dst.stages & panvk_get_subqueue_stages(i))
            next[i] |= before;
      }
   }

   if (now)
      g2_vt_wait_for(cmdbuf, now);
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      owed[i] = next[i] & ~cmdbuf->state.g2_vt_synced;
}

/* What is recorded next starts without g2_vt_owed. */
void
panvk_per_arch(g2_vt_relay_settle)(struct panvk_cmd_buffer *cmdbuf)
{
   uint32_t mask = 0;

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      mask |= cmdbuf->state.g2_vt_owed[i];
   mask &= ~cmdbuf->state.g2_vt_synced;
   if (mask)
      g2_vt_wait_for(cmdbuf, mask);
   memset(cmdbuf->state.g2_vt_owed, 0, sizeof(cmdbuf->state.g2_vt_owed));
}
#endif

/* With a geometry or tessellation shader the vertex shader runs on the compute subqueue, and so
 * does what they write themselves, and all of transform feedback (csf/panvk_poly_draw.h): that has
 * to wait, and be waited for, where the application names the stages of a draw. Only a device that
 * has loaded such a shader pays for it, as for g2_bda_push_widen_dst(). What is not covered: a
 * barrier recorded before the first one was loaded, in a command buffer submitted again after draws
 * with it. */
static void
poly_widen_scopes(const struct panvk_cmd_buffer *cmdbuf, struct panvk_sync_scope *src,
                  struct panvk_sync_scope *dst)
{
   const VkPipelineStageFlags2 gs = VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT |
                                    VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |
                                    VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT;
   const VkPipelineStageFlags2 stages =
      VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
      VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFORM_FEEDBACK_BIT_EXT | gs;
   struct panvk_sync_scope *scopes[] = {src, dst};

   if (likely(!p_atomic_read(&to_panvk_device(cmdbuf->vk.base.device)->poly_seen)))
      return;
   for (uint32_t i = 0; i < ARRAY_SIZE(scopes); i++) {
      if (!(scopes[i]->stages & stages))
         continue;
      if (scopes[i]->stages & gs)
         scopes[i]->stages |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
      scopes[i]->stages |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
      if (scopes[i]->access & (VK_ACCESS_2_TRANSFORM_FEEDBACK_WRITE_BIT_EXT |
                               VK_ACCESS_2_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT))
         scopes[i]->access |= VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
      if (scopes[i]->access & VK_ACCESS_2_TRANSFORM_FEEDBACK_COUNTER_READ_BIT_EXT)
         scopes[i]->access |= VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
   }
}

void
panvk_per_arch(add_cs_deps)(struct panvk_cmd_buffer *cmdbuf,
                            const VkDependencyInfo *in,
                            struct panvk_cs_deps *out,
                            bool is_set_event)
{
#if PAN_ARCH == 15
   cmdbuf->state.g2_write_gen++;
#endif
   bool is_asymmetric_event =
      is_set_event &&
      in->dependencyFlags & VK_DEPENDENCY_ASYMMETRIC_EVENT_BIT_KHR;

   /* As per Vulkan spec, this should look like a vkCmdSetEvent */
   assert(!is_asymmetric_event ||
          (in->memoryBarrierCount == 1 && in->bufferMemoryBarrierCount == 0 &&
           in->imageMemoryBarrierCount == 0));

   for (uint32_t i = 0; i < in->memoryBarrierCount; i++) {
      const VkMemoryBarrier2 *barrier = &in->pMemoryBarriers[i];
      struct panvk_sync_scope src = {barrier->srcStageMask, barrier->srcAccessMask};
      struct panvk_sync_scope dst = {barrier->dstStageMask, barrier->dstAccessMask};

      /* In case of asymmetric event, we need to use the src stages mask just
       * like vkCmdSetEvent */
      if (is_asymmetric_event)
         dst.stages = src.stages;

      normalize_dependency(&src, &dst, VK_QUEUE_FAMILY_IGNORED,
                           VK_QUEUE_FAMILY_IGNORED);
      g2_bda_push_widen_dst(cmdbuf, &src, &dst);
      poly_widen_scopes(cmdbuf, &src, &dst);

      collect_cs_deps(cmdbuf, in, src, dst, out);
   }

   for (uint32_t i = 0; i < in->bufferMemoryBarrierCount; i++) {
      const VkBufferMemoryBarrier2 *barrier = &in->pBufferMemoryBarriers[i];
      struct panvk_sync_scope src = {barrier->srcStageMask, barrier->srcAccessMask};
      struct panvk_sync_scope dst = {barrier->dstStageMask, barrier->dstAccessMask};
      normalize_dependency(&src, &dst, barrier->srcQueueFamilyIndex,
                           barrier->dstQueueFamilyIndex);
      g2_bda_push_widen_dst(cmdbuf, &src, &dst);
      poly_widen_scopes(cmdbuf, &src, &dst);

      collect_cs_deps(cmdbuf, in, src, dst, out);
   }

   for (uint32_t i = 0; i < in->imageMemoryBarrierCount; i++) {
      const VkImageMemoryBarrier2 *barrier = &in->pImageMemoryBarriers[i];
      struct panvk_sync_scope src = {barrier->srcStageMask, barrier->srcAccessMask};
      struct panvk_sync_scope dst = {barrier->dstStageMask, barrier->dstAccessMask};
      normalize_dependency(&src, &dst, barrier->srcQueueFamilyIndex,
                           barrier->dstQueueFamilyIndex);
      poly_widen_scopes(cmdbuf, &src, &dst);

      collect_cs_deps(cmdbuf, in, src, dst, out);
   }

#if PAN_ARCH == 15
   out->g2_frag_others = out->src[PANVK_SUBQUEUE_FRAGMENT].cache_flush.others;
   if (out->g2_frag_inv)
      out->src[PANVK_SUBQUEUE_FRAGMENT].cache_flush.others |= MALI_CS_OTHER_FLUSH_MODE_INVALIDATE;
#endif
}

static void
emit_barrier_insert_waits(struct cs_builder *b, struct panvk_cmd_buffer *cmdbuf,
                          struct panvk_cs_deps *deps, enum panvk_subqueue_id i,
                          struct cs_index tmp_regs)
{
   assert(tmp_regs.size == 4);
   u_foreach_bit(j, deps->dst[i].wait_subqueue_mask) {
      struct panvk_cs_state *cs_state = &cmdbuf->state.cs[j];
      struct cs_index sync_addr = cs_reg64(b, tmp_regs.reg);
      struct cs_index wait_val = cs_reg64(b, tmp_regs.reg + 2);

#if PAN_ARCH == 15
      if (panvk_per_arch(g2_sbw_wait)(cmdbuf, i, j, cs_state->relative_sync_point))
         continue;
#endif

      cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, syncobjs));
      cs_add_imm64(b, sync_addr, sync_addr, sizeof(struct panvk_cs_sync64) * j);

      cs_add_imm64(b, wait_val, cs_progress_seqno_reg(b, j),
                   cs_state->relative_sync_point);

      panvk_instr_sync64_wait(cmdbuf, i, false, MALI_CS_CONDITION_GREATER,
                              wait_val, sync_addr);
   }
}

#if PAN_ARCH == 15
static uintptr_t
g2_cs_pos(struct cs_builder *b)
{
   if (cs_cur_block(b) != NULL)
      return 0;

   return (uintptr_t)((uint64_t *)b->cur_chunk.buffer.cpu + b->cur_chunk.pos);
}

uintptr_t
panvk_per_arch(g2_compute_pos)(struct panvk_cmd_buffer *cmdbuf)
{
   return g2_cs_pos(&cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
}

/* PANVK_G2_VT_TRACK bit 14: what is recorded on the compute subqueue here touches memory nothing is known of. */
static void
g2_cc_unknown(struct panvk_cmd_buffer *cmdbuf)
{
   cmdbuf->state.g2_cc.w[1].all = cmdbuf->state.g2_cc.a[1].all = true;
}

/* Called before recording anything on the compute subqueue that is accounted for: whatever was
 * recorded since the last such thing is not. */
static void
g2_track_check_compute(struct panvk_cmd_buffer *cmdbuf)
{
   struct g2_track *t = &cmdbuf->state.g2_track;
   const uintptr_t pos = panvk_per_arch(g2_compute_pos)(cmdbuf);

   if (t->own_compute)
      return;
   /* No chunk yet: nothing has been recorded. */
   if (!pos && !t->compute_pos &&
       cs_cur_block(&cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE].builder) == NULL)
      return;

   if (!pos || pos != t->compute_pos) {
      g2_track_unknown(t, PANVK_SUBQUEUE_COMPUTE);
      g2_cc_unknown(cmdbuf);
      panvk_g2_rec_stat(PANVK_G2_REC_TRACK_CUNK_OTHER);
      panvk_g2_rec_stat(PANVK_G2_REC_TRACK_CUNK_TAG + MIN2(cmdbuf->state.g2_cunk_tag, 7));
      t->compute_pos = pos;
   }
   cmdbuf->state.g2_cunk_tag = 0;
}

static bool
g2_cc_on(const struct panvk_cmd_buffer *cmdbuf)
{
   return (panvk_per_arch(g2_vt_track)() & (16384 | 2)) == (16384 | 2) &&
          cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY;
}

/* The compute subqueue has just waited for all of its own work. */
static void
g2_cc_waited(struct panvk_cmd_buffer *cmdbuf)
{
   struct g2_cc *cc = &cmdbuf->state.g2_cc;

   for (uint32_t w = 0; w < cmdbuf->wls.count; w++)
      cmdbuf->wls.blocks[w].busy = false;
   cmdbuf->wls.shared_busy = 0;
   cmdbuf->wls.active_bytes = 0;

   if (!g2_cc_on(cmdbuf))
      return;
   /* The caches may have been invalidated since the barrier, but ahead of this wait. */
   if (cc->pending)
      cmdbuf->state.g2_inv_owed |= g2_inv_lazy_mask() & BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
   cc->pending = false;
   for (uint32_t k = 0; k < 2; k++) {
      cc->global[k] = false;
      g2_ranges_clear(&cc->w[k]);
      g2_ranges_clear(&cc->a[k]);
      g2_ranges_clear(&cc->flushed_stores[k]);
   }
}

static void
g2_cc_emit(struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct cs_builder *b = &cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE].builder;
   const uintptr_t before = g2_cs_pos(b);

   assert(cs_cur_block(b) == NULL);
   cs_wait_slots(b, dev->csf.sb.all_iters_mask);
   const uintptr_t after = g2_cs_pos(b);

   /* It touches no memory. */
   if (cmdbuf->state.g2_track.compute_pos == before)
      cmdbuf->state.g2_track.compute_pos = after;
   if (cmdbuf->state.g2_lazy.compute_pos == before)
      cmdbuf->state.g2_lazy.compute_pos = after;
   g2_cc_waited(cmdbuf);
}

void
panvk_per_arch(g2_cc_settle)(struct panvk_cmd_buffer *cmdbuf)
{
   if (!cmdbuf->state.g2_cc.pending)
      return;
   g2_cc_emit(cmdbuf);
   /* Nobody said what comes now. */
   g2_cc_unknown(cmdbuf);
   panvk_g2_rec_stat(PANVK_G2_REC_CC_WAIT_OTHER);
}

/* Adds [lo, hi) to what is recorded now. Returns whether that has to wait for what came before. */
static bool
g2_cc_access(struct panvk_cmd_buffer *cmdbuf, uint64_t lo, uint64_t hi, bool write,
             bool inline_store)
{
   struct g2_cc *cc = &cmdbuf->state.g2_cc;
   bool hit = false;

   if (hi <= lo)
      return false;
   if (cc->pending) {
      hit = g2_ranges_hit(&cc->w[0], lo, hi) || (write && g2_ranges_hit(&cc->a[0], lo, hi));
      if (!inline_store)
         hit |= g2_ranges_hit(&cc->flushed_stores[0], lo, hi);
      if (!hit && write && cc->global[0]) {
         struct panvk_g2_buf_list *l =
            &to_panvk_device(cmdbuf->vk.base.device)->g2_bufs[1];

         simple_mtx_lock(&l->lock);
         hit = panvk_g2_bufs_hit(l, lo, hi);
         simple_mtx_unlock(&l->lock);
      }
   }
   if (inline_store) {
      g2_ranges_add(&cc->flushed_stores[1], lo, hi);
      return hit;
   }
   if (write)
      g2_ranges_add(&cc->w[1], lo, hi);
   g2_ranges_add(&cc->a[1], lo, hi);
   return hit;
}

static bool
g2_cc_add(struct panvk_cmd_buffer *cmdbuf, uint64_t lo, uint64_t hi, bool write)
{
   return g2_cc_access(cmdbuf, lo, hi, write, false);
}

/* Lists what the dispatch being recorded touches. */
static bool
g2_cc_add_dispatch(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader *shader,
                   uint64_t args, uint64_t cond)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct g2_cc *cc = &cmdbuf->state.g2_cc;
   const struct panvk_descriptor_state *ds = &cmdbuf->state.compute.desc_state;
   const struct panvk_g2_mem_info *m = &shader->desc_info.g2_mem;
   struct panvk_g2_view_cache *vc = &cmdbuf->g2_view_cache;
   bool hit = false, known, known_w;
   uint64_t lo, hi;

   if (args)
      hit |= g2_cc_add(cmdbuf, args, args + 12, false);
   if (cond)
      hit |= g2_cc_add(cmdbuf, cond, cond + 4, false);

   if (cmdbuf->state.g2_meta_compute) {
      known = known_w = cmdbuf->state.g2_xfer_known;
      if (known) {
         hit |= g2_cc_add(cmdbuf, cmdbuf->state.g2_xfer_w[0], cmdbuf->state.g2_xfer_w[1], true);
         hit |= g2_cc_add(cmdbuf, cmdbuf->state.g2_xfer_r[0], cmdbuf->state.g2_xfer_r[1], false);
      }
   } else {
      known_w = m->valid && !m->unknown_w;
      known = known_w && !m->unknown_r && !m->img_unknown;
      for (uint32_t k = 0; k < m->count; k++) {
         for (uint32_t e = 0; e < m->use[k].count; e++) {
            if (g2_track_use_range(ds, &m->use[k], e, &lo, &hi)) {
               hit |= g2_cc_add(cmdbuf, lo, hi, m->use[k].write);
            } else {
               known = false;
               known_w &= !m->use[k].write;
            }
         }
      }
      g2_track_views_begin(dev, vc);
      for (uint32_t k = 0; k < m->img_count; k++) {
         if (dev->g2_views.ht && g2_track_view(dev, vc, ds, m, k, &lo, &hi))
            hit |= g2_cc_add(cmdbuf, lo, hi, false);
         else
            known = false;
      }
      for (uint32_t k = 0; k < m->simg_count; k++) {
         if (dev->g2_views.ht && g2_track_desc_view(dev, vc, ds, m->simg[k].set,
                                                    m->simg[k].index, &lo, &hi)) {
            hit |= g2_cc_add(cmdbuf, lo, hi, m->simg[k].write);
         } else {
            known = false;
            known_w &= !m->simg[k].write;
         }
      }
      if (m->global_r) {
         hit |= cc->pending && (g2_ranges_hit_bufs(dev, &cc->w[0], 1) ||
                                g2_ranges_hit_bufs(dev, &cc->flushed_stores[0], 1));
         cc->global[1] = true;
      }
   }

   if (g2_track_aliased(dev))
      known = known_w = false;
   if (!known)
      cc->a[1].all = true;
   if (!known_w)
      cc->w[1].all = true;
   return hit || !known;
}

DEBUG_GET_ONCE_NUM_OPTION(g2_wls_budget, "PANVK_G2_WLS_BUDGET_MB", 0)

void
panvk_per_arch(g2_cc_dispatch)(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader *shader,
                               uint64_t args, uint64_t cond, bool wls)
{
   struct g2_cc *cc = &cmdbuf->state.g2_cc;

   if (wls && cmdbuf->wls.active_bytes && !cmdbuf->state.g2_meta_compute) {
      const int64_t budget = debug_get_option_g2_wls_budget();
      if (budget > 0 && (cmdbuf->wls.active_bytes >> 20) >= (uint64_t)budget &&
          !cs_cur_block(&cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE].builder)) {
         if (panvk_g2_diagnostics)
            panvk_g2_trace("wls_wait bytes=%" PRIu64, cmdbuf->wls.active_bytes);
         g2_cc_emit(cmdbuf);
      }
   }

   if (!g2_cc_on(cmdbuf))
      return;

   const bool pending = cc->pending;
   bool wait = g2_cc_add_dispatch(cmdbuf, shader, args, cond);

   if (panvk_per_arch(g2_vt_track)() & 8192)
      wait = false;
   /* Out of shared memory that no dispatch still uses. */
   if (wls && cmdbuf->wls.shared_busy >=
                 ARRAY_SIZE(to_panvk_device(cmdbuf->vk.base.device)->wls.slot))
      wait = true;
   if (pending && wait) {
      g2_cc_emit(cmdbuf);
      g2_cc_add_dispatch(cmdbuf, shader, args, cond);
   }
   if (pending)
      panvk_g2_rec_stat(wait ? PANVK_G2_REC_CC_WAIT : PANVK_G2_REC_CC_SKIP);
   cc->pass = true;
}

void
panvk_per_arch(g2_track_own_compute)(struct panvk_cmd_buffer *cmdbuf, bool begin)
{
   panvk_per_arch(g2_track_own_compute_ex)(cmdbuf, begin, true);
}

bool
panvk_per_arch(g2_ahead_on)(const struct panvk_cmd_buffer *cmdbuf)
{
   return !cmdbuf->state.g2_meta_compute &&
          (panvk_per_arch(g2_vt_track)() & (4096 | 2048 | 2)) == (4096 | 2048 | 2) &&
          panvk_g2_live(PANVK_G2_LIVE_AHEAD, 1);
}

/* g2_track_own_compute(true) for vkCmdFillBuffer writing [lo, hi). Of the waits left for the
 * compute subqueue it only emits those the fill needs (PANVK_G2_VT_TRACK bit 12): applications
 * reset a counter with one before nearly every group of dispatches, which would then find nothing
 * left to go ahead of. */
void
panvk_per_arch(g2_track_fill_begin)(struct panvk_cmd_buffer *cmdbuf, uint64_t lo, uint64_t hi,
                                    bool inline_store)
{
   __typeof__(cmdbuf->state.g2_ahead) *ah = &cmdbuf->state.g2_ahead;

   if (!panvk_per_arch(g2_vt_track)())
      return;
   if (panvk_g2_diagnostics && to_panvk_device(cmdbuf->vk.base.device)->g2_cprof)
      panvk_g2_trace("cdep fill w=%" PRIx64 "/%" PRIx64 ", a=", lo >> 6,
                     DIV_ROUND_UP(hi, 64) - (lo >> 6));
   ah->active = panvk_per_arch(g2_ahead_on)(cmdbuf);
   ah->valid = false;
   ah->args = ah->cond = 0;
   ah->fill[0] = lo;
   ah->fill[1] = hi;
   panvk_per_arch(g2_flush_lazy_waits_ex)(cmdbuf, PANVK_SUBQUEUE_COMPUTE, 0,
                                          ah->active ? PANVK_G2_LAZY_SITE_BUILDER
                                                     : PANVK_G2_LAZY_SITE_OTHER);
   panvk_per_arch(g2_track_own_compute_ex)(cmdbuf, true, false);

   if (g2_cc_on(cmdbuf)) {
      struct g2_cc *cc = &cmdbuf->state.g2_cc;
      const bool pending = cc->pending;
      const bool wait = (g2_cc_access(cmdbuf, lo, hi, true, inline_store) ||
                         g2_track_aliased(to_panvk_device(cmdbuf->vk.base.device))) &&
                        !(panvk_per_arch(g2_vt_track)() & 8192);

      if (pending && wait) {
         g2_cc_emit(cmdbuf);
         g2_cc_access(cmdbuf, lo, hi, true, inline_store);
      }
      if (pending)
         panvk_g2_rec_stat(wait ? PANVK_G2_REC_CC_WAIT : PANVK_G2_REC_CC_SKIP);
      cc->pass = true;
   }
}

void
panvk_per_arch(g2_track_own_compute_ex)(struct panvk_cmd_buffer *cmdbuf, bool begin, bool flush)
{
   struct g2_track *t = &cmdbuf->state.g2_track;

   if (!panvk_per_arch(g2_vt_track)())
      return;
   if (begin) {
      /* Waits left for the compute subqueue are not part of it. */
      if (flush)
         panvk_per_arch(g2_flush_lazy_waits)(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
      g2_track_check_compute(cmdbuf);
      /* No shader sees it, but other commands of the same kind do. */
      if (flush)
         g2_cc_unknown(cmdbuf);
   } else {
      t->compute_pos = panvk_per_arch(g2_compute_pos)(cmdbuf);
      cmdbuf->state.g2_cunk_tag = 0;
      cmdbuf->state.g2_ahead.active = false;
      cmdbuf->state.g2_cc.pass = false;
   }
   t->own_compute = begin;
}

void
panvk_per_arch(g2_track_dispatch)(struct panvk_cmd_buffer *cmdbuf,
                                  const struct panvk_shader *shader)
{
   struct g2_track *t = &cmdbuf->state.g2_track;
   struct g2_ranges *w = &t->w[PANVK_SUBQUEUE_COMPUTE][1];
   struct g2_ranges *a = &t->a[PANVK_SUBQUEUE_COMPUTE][1];

   g2_track_check_compute(cmdbuf);
   if (t->compute_buffers_tracked && !cmdbuf->state.g2_meta_compute &&
       !compute_state_dirty(cmdbuf, CS) && !compute_state_dirty(cmdbuf, DESC_STATE))
      return;

   t->compute_buffers_tracked = false;
   if (!cmdbuf->state.g2_meta_compute) {
      const struct panvk_descriptor_state *ds = &cmdbuf->state.compute.desc_state;
      const struct panvk_g2_mem_info *m = &shader->desc_info.g2_mem;
      const bool list = panvk_per_arch(g2_vt_track)() & 4096;
      struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

      g2_track_add_shader(w, a, ds, m);
      if (!m->simg_count) {
         t->compute_buffers_tracked = true;
         return;
      }
      g2_track_views_begin(dev, &cmdbuf->g2_view_cache);
      for (uint32_t k = 0; k < m->simg_count; k++) {
         uint64_t lo, hi;

         if (a->all) {
            if (w->all)
               return;
            if (!m->simg[k].write)
               continue;
         }
         if (!list || !dev->g2_views.ht ||
             !g2_track_desc_view(dev, &cmdbuf->g2_view_cache, ds, m->simg[k].set, m->simg[k].index,
                                 &lo, &hi)) {
            a->all = true;
            w->all |= m->simg[k].write;
            continue;
         }
         g2_ranges_add(a, lo, hi);
         if (m->simg[k].write)
            g2_ranges_add(w, lo, hi);
      }
   } else if (cmdbuf->state.g2_xfer_known) {
      g2_ranges_add(w, cmdbuf->state.g2_xfer_w[0], cmdbuf->state.g2_xfer_w[1]);
      g2_ranges_add(a, cmdbuf->state.g2_xfer_w[0], cmdbuf->state.g2_xfer_w[1]);
      g2_ranges_add(a, cmdbuf->state.g2_xfer_r[0], cmdbuf->state.g2_xfer_r[1]);
   } else {
      g2_track_unknown(t, PANVK_SUBQUEUE_COMPUTE);
      panvk_g2_rec_stat(PANVK_G2_REC_TRACK_CUNK_META);
      panvk_g2_rec_stat(PANVK_G2_REC_TRACK_CUNK_SITE + MIN2(cmdbuf->state.g2_meta_site, 7));
   }
}

/* PANVK_G2_BARRIER_SB: the shared scoreboard entry of the ordered pair (source, waiter). Entry 1
 * is the tiling one (panvk_vX_cmd_draw.c). */
static uint32_t
g2_sbw_entry(uint32_t src, uint32_t dst)
{
   const uint32_t e = 2 + src * (PANVK_SUBQUEUE_COUNT - 1) + (dst > src ? dst - 1 : dst);

   return e == 7 ? debug_get_option_g2_barrier_sb_e7() : e;
}

/* PANVK_G2_SBW_PARTIAL bit 0: a waiter takes only the tokens up to the one it needs, and the
 * cap takes only the oldest ones. n decrements then stand for the n oldest tokens only if the
 * increments land in the order they were recorded, which taking every token also relies on.
 * Bit 1: defer each increment on the slots of every earlier token in the same entry in this
 * command buffer as well, so they land in order whatever the hardware does. */
DEBUG_GET_ONCE_NUM_OPTION(g2_sbw_partial, "PANVK_G2_SBW_PARTIAL", 0)

/* The entry is full, and the compute subqueue left all of these waits on fragment work for later
 * because its copies touch other memory (PANVK_G2_VT_TRACK bit 11). Making it take the tokens now
 * is the very wait it was spared. Leave the new token out instead: whoever has to wait for this
 * point after all finds none for it, and g2_sbw_wait() puts one there then. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_sbw_leave, "PANVK_G2_SBW_LEAVE", true)

static bool
g2_sbw_leave_out(const struct panvk_cmd_buffer *cmdbuf, uint32_t src, uint32_t dst)
{
   const bool skips = src == PANVK_SUBQUEUE_FRAGMENT        ? panvk_per_arch(g2_vt_track)() & 2048
                      : src == PANVK_SUBQUEUE_VERTEX_TILER ? panvk_per_arch(g2_vt_async)() & 4
                                                            : false;

   return skips && dst == PANVK_SUBQUEUE_COMPUTE && debug_get_option_g2_sbw_leave() &&
          cmdbuf->state.g2_sbw.out[src][dst] >= debug_get_option_g2_barrier_sb();
}

/* dst takes the n oldest tokens src has put there for it. */
static void
g2_sbw_take_n(struct panvk_cmd_buffer *cmdbuf, uint32_t dst, uint32_t src, uint32_t n)
{
   __typeof__(cmdbuf->state.g2_sbw) *sbw = &cmdbuf->state.g2_sbw;
   struct cs_builder *b = &cmdbuf->state.cs[dst].builder;

   /* Past 16 tokens the points are not all kept: take them all. */
   n = sbw->out[src][dst] > 16 ? sbw->out[src][dst] : MIN2(n, sbw->out[src][dst]);
   if (n && cs_cur_block(b) != NULL)
      panvk_g2_rec_stat(PANVK_G2_REC_SBW_BLOCK);
   for (uint32_t k = 0; k < n; k++) {
      cs_emit(b, SHARED_SB_DEC, I)
         I.shared_entry = g2_sbw_entry(src, dst);
      panvk_g2_rec_stat(PANVK_G2_REC_SBW_DEC);
   }
   if (!n)
      return;

   int32_t point = sbw->tok_point[src][dst];
   if (n < sbw->out[src][dst]) {
      uint8_t *h = &sbw->head[src][dst];

      point = sbw->fifo[src][dst][(*h + n - 1) % 16];
      *h = (*h + n) % 16;
   } else {
      sbw->head[src][dst] = 0;
      sbw->partial &= ~BITFIELD_BIT(src * PANVK_SUBQUEUE_COUNT + dst);
   }
   sbw->out[src][dst] -= n;
   sbw->covered[dst][src] = MAX2(sbw->covered[dst][src], point);
}

/* dst takes every token src has put there for it. */
static void
g2_sbw_take(struct panvk_cmd_buffer *cmdbuf, uint32_t dst, uint32_t src)
{
   g2_sbw_take_n(cmdbuf, dst, src, cmdbuf->state.g2_sbw.out[src][dst]);
}

/* src puts a token there for dst, once its scoreboard slots in defer_mask are idle. The token
 * stands for the current relative sync point of src, unless the signal is a partial one. */
static void
g2_sbw_give(struct panvk_cmd_buffer *cmdbuf, uint32_t src, uint32_t dst, uint16_t defer_mask,
            bool partial_signal)
{
   __typeof__(cmdbuf->state.g2_sbw) *sbw = &cmdbuf->state.g2_sbw;
   struct cs_builder *b = &cmdbuf->state.cs[src].builder;

   const bool partial = debug_get_option_g2_sbw_partial() & 1;

   if (sbw->out[src][dst] >= debug_get_option_g2_barrier_sb()) {
      /* dst left its waits for later: it waits for the older ones now. */
      if (cs_cur_block(&cmdbuf->state.cs[dst].builder) == NULL &&
          (dst != PANVK_SUBQUEUE_VERTEX_TILER || !cmdbuf->state.g2_lazy.in_render)) {
         if (partial)
            g2_sbw_take_n(cmdbuf, dst, src,
                          sbw->out[src][dst] + 1 - debug_get_option_g2_barrier_sb());
         else
            g2_sbw_take(cmdbuf, dst, src);
         panvk_g2_rec_stat(PANVK_G2_REC_SBW_CAP);
         panvk_g2_rec_stat(PANVK_G2_REC_SBW_CAP_PAIR + src * PANVK_SUBQUEUE_COUNT + dst);
      } else {
         panvk_g2_rec_stat(PANVK_G2_REC_SBW_OVER);
      }
   }

   const uintptr_t before = g2_cs_pos(b);

   if (cs_cur_block(b) != NULL)
      panvk_g2_rec_stat(PANVK_G2_REC_SBW_BLOCK);
   defer_mask |= debug_get_option_g2_barrier_sb_mask();
   if (!defer_mask)
      defer_mask = SB_MASK(LS);
   if (debug_get_option_g2_sbw_partial() & 2)
      defer_mask |= sbw->slots[src][dst];
   if (src == PANVK_SUBQUEUE_COMPUTE && dst == PANVK_SUBQUEUE_FRAGMENT)
      panvk_g2_rec_stat(PANVK_G2_REC_SBW_E7);
   cs_emit(b, SHARED_SB_INC, I) {
      I.sb_mask = defer_mask;
      I.shared_entry = g2_sbw_entry(src, dst);
      I.defer_mode = MALI_CS_SHARED_SB_INCREMENT_DEFER_MODE_DEFER_IMMEDIATE;
   }
   /* Outside a barrier this is the only thing recorded on src: whoever remembered where src
    * stood (a quiet source, compute owing nothing) still finds it there. */
   if (before && !sbw->in_barrier) {
      const uintptr_t after = g2_cs_pos(b);

      if (cmdbuf->state.g2_quiet.pos[src] == before)
         cmdbuf->state.g2_quiet.pos[src] = after;
      if (cmdbuf->state.g2_last_barrier.pos[src] == before)
         cmdbuf->state.g2_last_barrier.pos[src] = after;
      if (src == PANVK_SUBQUEUE_COMPUTE && cmdbuf->state.g2_lazy.compute_pos == before)
         cmdbuf->state.g2_lazy.compute_pos = after;
      if (src == PANVK_SUBQUEUE_COMPUTE && cmdbuf->state.g2_track.compute_pos == before)
         cmdbuf->state.g2_track.compute_pos = after;
   }
   if (sbw->out[src][dst] < 16) {
      const uint32_t t = (sbw->head[src][dst] + sbw->out[src][dst]) % 16;

      sbw->fifo[src][dst][t] = partial_signal ? sbw->tok_point[src][dst]
                                              : cmdbuf->state.cs[src].relative_sync_point;
   }
   sbw->slots[src][dst] |= defer_mask;
   sbw->out[src][dst]++;
   if (partial_signal) {
      sbw->partial |= BITFIELD_BIT(src * PANVK_SUBQUEUE_COUNT + dst);
   } else {
      sbw->partial &= ~BITFIELD_BIT(src * PANVK_SUBQUEUE_COUNT + dst);
      sbw->tok_point[src][dst] = cmdbuf->state.cs[src].relative_sync_point;
   }
   panvk_g2_rec_stat(PANVK_G2_REC_SBW_TOKEN);
}

bool
panvk_per_arch(g2_sbw_wait)(struct panvk_cmd_buffer *cmdbuf, uint32_t dst,
                            uint32_t src, int32_t point)
{
   __typeof__(cmdbuf->state.g2_sbw) *sbw = &cmdbuf->state.g2_sbw;

   if (!debug_get_option_g2_barrier_sb())
      return false;

   if (point <= sbw->covered[dst][src]) {
      panvk_g2_rec_stat(PANVK_G2_REC_SBW_COVERED);
      return true;
   }

   /* The wait for a partial signal itself. */
   if ((sbw->partial & BITFIELD_BIT(src * PANVK_SUBQUEUE_COUNT + dst)) &&
       point == cmdbuf->state.cs[src].relative_sync_point) {
      g2_sbw_take(cmdbuf, dst, src);
      return true;
   }

   if (sbw->tok_point[src][dst] < point) {
      /* src signalled that point for somebody else. A token put where src stands now, once
       * its jobs are done, says at least as much. */
      struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

      /* The barrier's own flush may still be on its way too. */
      const uint16_t flush_sb =
         (debug_get_option_g2_skip_clean_sites() & BITFIELD_BIT(19)) ||
               src == PANVK_SUBQUEUE_FRAGMENT ||
               (dst == PANVK_SUBQUEUE_VERTEX_TILER && (panvk_per_arch(g2_vt_track)() & 2))
            ? SB_MASK(DEFERRED_FLUSH) : 0;

      g2_sbw_give(cmdbuf, src, dst, dev->csf.sb.all_iters_mask | flush_sb, false);
      panvk_g2_rec_stat(PANVK_G2_REC_SBW_ONDEMAND);
   }
   if (debug_get_option_g2_sbw_partial() & 1) {
      /* Up to the oldest token that stands for point or later. */
      uint32_t n = 0;

      while (n < sbw->out[src][dst] &&
             sbw->fifo[src][dst][(sbw->head[src][dst] + n) % 16] < point)
         n++;
      g2_sbw_take_n(cmdbuf, dst, src, n + 1);
   } else {
      g2_sbw_take(cmdbuf, dst, src);
   }
   return true;
}

/* Every draw with a geometry shader has the vertex/tiler subqueue wait for the compute one, so a
 * pass of them puts hundreds of tokens in one entry if the compute subqueue runs ahead. How many
 * an entry holds is not known, and one lost is
 * a hang. So the vertex/tiler subqueue says how far it has come every few draws, through entry 0
 * that nothing else uses, and the compute one stays less than two such steps ahead. */
#define G2_POLY_THROTTLE_DRAWS 3

static void
g2_poly_throttle_take(struct panvk_cmd_buffer *cmdbuf)
{
   if (!cmdbuf->state.g2_sbw.poly_out)
      return;
   cs_emit(panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE), SHARED_SB_DEC, I)
      I.shared_entry = 0;
   cmdbuf->state.g2_sbw.poly_out = false;
}

void
panvk_per_arch(g2_poly_throttle)(struct panvk_cmd_buffer *cmdbuf)
{
   if (!debug_get_option_g2_barrier_sb() ||
       cmdbuf->state.g2_sbw.poly_draws++ % G2_POLY_THROTTLE_DRAWS)
      return;

   g2_poly_throttle_take(cmdbuf);
   /* Not for the jobs: only for the waits recorded before it. */
   cs_emit(panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER), SHARED_SB_INC, I) {
      I.sb_mask = SB_MASK(LS);
      I.shared_entry = 0;
      I.defer_mode = MALI_CS_SHARED_SB_INCREMENT_DEFER_MODE_DEFER_IMMEDIATE;
   }
   cmdbuf->state.g2_sbw.poly_out = true;
}

/* Every command buffer leaves the entries empty: one recorded on its own, a secondary, or the
 * same one executed again starts from nothing. Deferred waits are flushed before this, so
 * usually nothing is left. */
static void
g2_sbw_drain(struct panvk_cmd_buffer *cmdbuf)
{
   __typeof__(cmdbuf->state.g2_sbw) *sbw = &cmdbuf->state.g2_sbw;

   g2_poly_throttle_take(cmdbuf);
   for (uint32_t src = 0; src < PANVK_SUBQUEUE_COUNT; src++) {
      for (uint32_t dst = 0; dst < PANVK_SUBQUEUE_COUNT; dst++) {
         if (!sbw->out[src][dst])
            continue;
         panvk_g2_rec_stat(PANVK_G2_REC_SBW_END);
         g2_sbw_take(cmdbuf, dst, src);
      }
   }
}

static bool
g2_flush_covered(const struct panvk_cache_flush_info *f,
                 const struct panvk_cache_flush_info *done)
{
   return !(f->l2 & ~done->l2) && !(f->lsc & ~done->lsc) &&
          !(f->others & ~done->others);
}

/* With nothing emitted on any subqueue since the last barrier, a subqueue that
 * waits for no job the last barrier didn't already wait for is at the same
 * point as when it flushed then, so the same flush again changes nothing. */
static bool
g2_dedup_flushes(struct panvk_cmd_buffer *cmdbuf, struct panvk_cs_deps *deps)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const uint16_t iters = dev->csf.sb.all_iters_mask;
   __typeof__(cmdbuf->state.g2_last_barrier) *last = &cmdbuf->state.g2_last_barrier;

   if (!debug_get_option_g2_flush_dedup() || !last->valid)
      return false;

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (deps->dst[i].conditional ||
          g2_cs_pos(&cmdbuf->state.cs[i].builder) != last->pos[i])
         return false;
   }

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      uint16_t self = deps->src[i].wait_sb_mask & iters;

      if (!(self & ~last->self_wait[i]) &&
          g2_flush_covered(&deps->src[i].cache_flush, &last->flush[i]))
         deps->src[i].cache_flush = (struct panvk_cache_flush_info){0};
   }

   return true;
}

static void
g2_record_barrier(struct panvk_cmd_buffer *cmdbuf,
                  const struct panvk_cs_deps *deps, bool adjacent)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const uint16_t iters = dev->csf.sb.all_iters_mask;
   __typeof__(cmdbuf->state.g2_last_barrier) *last = &cmdbuf->state.g2_last_barrier;
   bool valid = true;

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      const struct panvk_cache_flush_info *f = &deps->src[i].cache_flush;
      uint16_t self = deps->src[i].wait_sb_mask & iters;
      bool new_wait = !adjacent || (self & ~last->self_wait[i]);

      if (!panvk_cache_flush_is_nop(f)) {
         if (new_wait)
            last->flush[i] = *f;
         else {
            last->flush[i].l2 |= f->l2;
            last->flush[i].lsc |= f->lsc;
            last->flush[i].others |= f->others;
         }
      } else if (new_wait) {
         last->flush[i] = (struct panvk_cache_flush_info){0};
      }

      last->self_wait[i] = adjacent ? (last->self_wait[i] | self) : self;
      last->pos[i] = g2_cs_pos(&cmdbuf->state.cs[i].builder);
      if (!last->pos[i] || deps->dst[i].conditional)
         valid = false;
   }

   last->valid = valid;
}
#endif

#if PAN_ARCH == 15
/* PANVK_G2_PASS_MERGE: subqueue i is about to wait for the fragment subqueue. When that wait is
 * for a job not recorded yet, record it: the wait would be for less than it stands for, and the
 * vertex/tiler subqueue, which the job waits for, would never get to its end. */
static void
g2_pm_before_wait(struct panvk_cmd_buffer *cmdbuf, uint32_t i)
{
   const __typeof__(cmdbuf->state.g2_pm) *pm = &cmdbuf->state.g2_pm;
   const bool vt = i == PANVK_SUBQUEUE_VERTEX_TILER;

   if ((!pm->hold && !pm->cont) ||
       cmdbuf->state.g2_lazy.sync_point[i][PANVK_SUBQUEUE_FRAGMENT] <= pm->base)
      return;
   /* Negative control: compute work does not know about the job. */
   if (!vt && (panvk_per_arch(g2_pass_merge)() & 2))
      return;
   if (pm->hold)
      panvk_per_arch(g2_pm_close)(cmdbuf, vt ? PANVK_G2_PM_WAIT_VT : PANVK_G2_PM_WAIT_CS);
   else
      panvk_per_arch(g2_pm_split)(cmdbuf, vt ? PANVK_G2_PM_WAIT_VT : PANVK_G2_PM_WAIT_CS, false);
}

/* The barrier can be recorded with a fragment job held back: it leaves the order of fragment work
 * to IRD (g2_ird_relax_barrier()), so that all it puts on the fragment subqueue are waits for the
 * other subqueues, which the job needs anyway, and signals whose waiters come back for the job
 * (g2_pm_before_wait()). */
static bool g2_barrier_touches_host(const VkDependencyInfo *d);

static bool
g2_pm_barrier_ok(struct panvk_cmd_buffer *cmdbuf, const VkDependencyInfo *info,
                 const struct panvk_cs_deps *deps)
{
   const struct panvk_cache_flush_info *flush = &deps->src[PANVK_SUBQUEUE_FRAGMENT].cache_flush;

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (deps->dst[i].conditional)
         return false;
   }
   return !deps->crc.count && !cmdbuf->state.g2_ird.need_drain &&
          flush->l2 == MALI_CS_FLUSH_MODE_NONE && flush->lsc == MALI_CS_FLUSH_MODE_NONE &&
          !g2_barrier_touches_host(info);
}

/* Diagnostics: every 256th dispatch that has to wait because of a buffer it writes, with the range
 * it hit (trackahead lines). list: which kind of access that was. */
static void
g2_diag_ahead_write(const struct g2_track *t, const struct panvk_descriptor_state *ds,
                    const struct panvk_shader *cs, bool vt)
{
   static unsigned n;
   const struct panvk_g2_mem_info *m = &cs->desc_info.g2_mem;
   const struct {
      const char *name;
      const struct g2_ranges *r;
   } list[] = {
      {"frag", vt ? NULL : &t->ca[0]},
      {"varying", vt ? NULL : &t->cv[0]},
      {"position", vt ? NULL : &t->cp[0]},
      {"vertex", vt ? &t->vr[0] : NULL},
   };

   if (p_atomic_inc_return(&n) % 256)
      return;
   for (uint32_t k = 0; k < m->count; k++) {
      const struct panvk_g2_mem_use *u = &m->use[k];

      for (uint32_t e = 0; u->write && e < u->count; e++) {
         uint64_t lo, hi;

         if (!g2_track_use_range(ds, u, e, &lo, &hi))
            continue;
         for (unsigned l = 0; l < ARRAY_SIZE(list); l++) {
            if (!list[l].r || !g2_ranges_hit(list[l].r, lo, hi))
               continue;
            const uint32_t at = list[l].r->all ? 0 : g2_ranges_find(list[l].r, lo + 1);
            panvk_g2_trace("trackahead vt=%u list=%s all=%u n=%u use=%u/%u%s lo=%" PRIx64
                           " size=%" PRIu64 " hit=%" PRIx64 " hitsize=%" PRIu64,
                           vt, list[l].name, list[l].r->all, list[l].r->count, u->set,
                           u->index + e, u->dyn ? "d" : "", lo, hi - lo, list[l].r->r[at].lo,
                           list[l].r->r[at].hi - list[l].r->r[at].lo);
            return;
         }
      }
   }
}

/* PANVK_G2_VT_TRACK bit 12: of the waits in mask the compute subqueue has deferred, those the
 * dispatch being recorded does not need. They stay deferred, for what is recorded next. */
static uint32_t
g2_dispatch_ahead(struct panvk_cmd_buffer *cmdbuf, uint32_t mask)
{
   const uint32_t f = PANVK_SUBQUEUE_FRAGMENT, vt = PANVK_SUBQUEUE_VERTEX_TILER;
   __typeof__(cmdbuf->state.g2_ahead) *ah = &cmdbuf->state.g2_ahead;
   const int32_t *point = cmdbuf->state.g2_lazy.sync_point[PANVK_SUBQUEUE_COMPUTE];

   if (ah->valid && ah->mask == mask && ah->point[f] == point[f] && ah->point[vt] == point[vt])
      return ah->keep;

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_shader *cs = cmdbuf->state.compute.shader;
   uint32_t keep = 0;

   for (uint32_t x = 0; x < PANVK_SUBQUEUE_COUNT; x++) {
      if (!(mask & BITFIELD_BIT(x)) || x == PANVK_SUBQUEUE_COMPUTE ||
          (x == vt && (panvk_per_arch(g2_vt_async)() & 5) != 5))
         continue;
      const enum g2_ahead_why why = panvk_per_arch(g2_vt_track)() & 8192 ? G2_AHEAD_OK :
         ah->fill[1] ? g2_track_fill_ahead(dev, &cmdbuf->state.g2_track, ah->fill[0], ah->fill[1],
                                           x == vt) :
         g2_track_dispatch_ahead(dev, &cmdbuf->g2_view_cache, &cmdbuf->state.g2_track,
                                 &cmdbuf->state.compute.desc_state, &cs->desc_info.g2_mem,
                                 ah->args, ah->cond, x == vt);
      panvk_g2_rec_stat((x == vt ? PANVK_G2_REC_AHEAD_V : PANVK_G2_REC_AHEAD_F) + why);
      if (why == G2_AHEAD_OK)
         keep |= BITFIELD_BIT(x);
      else if (why == G2_AHEAD_BUF_W && panvk_g2_diagnostics && !ah->fill[1])
         g2_diag_ahead_write(&cmdbuf->state.g2_track, &cmdbuf->state.compute.desc_state, cs,
                             x == vt);
   }
   ah->valid = true;
   ah->mask = mask;
   ah->keep = keep;
   ah->point[f] = point[f];
   ah->point[vt] = point[vt];
   return keep;
}

void
panvk_per_arch(g2_flush_lazy_waits)(struct panvk_cmd_buffer *cmdbuf,
                                    uint32_t i)
{
   panvk_per_arch(g2_flush_lazy_waits_ex)(cmdbuf, i, 0, PANVK_G2_LAZY_SITE_OTHER);
}

void
panvk_per_arch(g2_flush_lazy_waits_ex)(struct panvk_cmd_buffer *cmdbuf,
                                       uint32_t i, uint32_t keep, unsigned site)
{
   __typeof__(cmdbuf->state.g2_lazy) *lazy = &cmdbuf->state.g2_lazy;
   const uint32_t frag_bit = BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT);

   /* PANVK_G2_VT_TRACK bit 11: a buffer copy goes ahead of the fragment work the compute
    * subqueue would wait for when it neither writes what that work touched nor reads what it
    * wrote. The wait stays deferred, for what is recorded next. */
   if (i == PANVK_SUBQUEUE_COMPUTE && site == PANVK_G2_LAZY_SITE_BUILDER &&
       (lazy->mask[i] & ~keep & frag_bit) && cmdbuf->state.g2_meta_compute &&
       (panvk_per_arch(g2_vt_track)() & 2048)) {
      struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
      const struct g2_track *t = &cmdbuf->state.g2_track;
      const uint64_t *w = cmdbuf->state.g2_xfer_w, *r = cmdbuf->state.g2_xfer_r;

      if (!cmdbuf->state.g2_xfer_known || !cmdbuf->state.g2_xfer_bufonly ||
          g2_track_aliased(dev)) {
         panvk_g2_rec_stat(PANVK_G2_REC_CF_NOT_BUF);
      } else if (t->cf_for_vt) {
         panvk_g2_rec_stat(PANVK_G2_REC_CF_STAND_IN);
      } else if (g2_ranges_hit(&t->ca[0], w[0], w[1])) {
         panvk_g2_rec_stat(PANVK_G2_REC_CF_OVER_W);
         if (t->ca[0].all)
            panvk_g2_rec_stat(PANVK_G2_REC_CF_OVER_ALL);
      } else if (g2_ranges_hit(&t->cv[0], w[0], w[1])) {
         panvk_g2_rec_stat(PANVK_G2_REC_CF_OVER_V);
         if (p_atomic_inc_return(&dev->g2_early.waits) == G2_EARLY_WAITS)
            p_atomic_set(&dev->g2_early.on, true);
      } else if (g2_ranges_hit(&t->cw[0], r[0], r[1])) {
         panvk_g2_rec_stat(PANVK_G2_REC_CF_OVER_R);
      } else {
         keep |= frag_bit;
         panvk_g2_rec_stat(PANVK_G2_REC_CF_SKIP);
      }
   }

   /* PANVK_G2_VT_ASYNC bit 2: ahead of the vertex/tiler work, too, when that reads nothing of
    * what the copy writes. After a vertex shader that writes memory vr says all of it. */
   if (i == PANVK_SUBQUEUE_COMPUTE && site == PANVK_G2_LAZY_SITE_BUILDER &&
       (lazy->mask[i] & ~keep & BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER)) &&
       cmdbuf->state.g2_meta_compute && (panvk_per_arch(g2_vt_async)() & 5) == 5) {
      const struct g2_track *t = &cmdbuf->state.g2_track;
      const uint64_t *w = cmdbuf->state.g2_xfer_w;

      if (!cmdbuf->state.g2_xfer_known || !cmdbuf->state.g2_xfer_bufonly ||
          g2_track_aliased(to_panvk_device(cmdbuf->vk.base.device))) {
         panvk_g2_rec_stat(PANVK_G2_REC_CV_NOT);
      } else if (t->cv_for_frag) {
         panvk_g2_rec_stat(PANVK_G2_REC_CV_STAND_IN);
      } else if (g2_ranges_hit(&t->vr[0], w[0], w[1])) {
         panvk_g2_rec_stat(t->vr[0].all ? PANVK_G2_REC_CV_ALL : PANVK_G2_REC_CV_OVER);
      } else {
         keep |= BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
         panvk_g2_rec_stat(PANVK_G2_REC_CV_SKIP);
      }
   }

   if (i == PANVK_SUBQUEUE_COMPUTE && site == PANVK_G2_LAZY_SITE_BUILDER &&
       cmdbuf->state.g2_ahead.active && !cmdbuf->state.g2_meta_compute)
      keep |= g2_dispatch_ahead(cmdbuf, lazy->mask[i] & ~keep);

   if ((lazy->mask[i] & ~keep & frag_bit) && !lazy->owed_frag && !lazy->keep_clean &&
       (i == PANVK_SUBQUEUE_VERTEX_TILER || i == PANVK_SUBQUEUE_COMPUTE)) {
      const bool vt = i == PANVK_SUBQUEUE_VERTEX_TILER;
      const unsigned bit = (vt ? 0 : 8) + MIN2(site, PANVK_G2_LAZY_SITE_OTHER);
      const uint32_t sites = debug_get_option_g2_skip_clean_sites();
      const bool vt_dirty =
         ((sites & BITFIELD_BIT(17)) &&
          (site == PANVK_G2_LAZY_SITE_SIGNAL || site == PANVK_G2_LAZY_SITE_END)) ||
               ((sites & BITFIELD_BIT(21)) && site == PANVK_G2_LAZY_SITE_SIGNAL) ? false
         : (sites & BITFIELD_BIT(16)) ? lazy->fs_storage_before
                                      : lazy->fs_global_before;

      if ((sites & BITFIELD_BIT(bit)) && (vt ? !vt_dirty : !lazy->cfs_g_before)) {
         lazy->mask[i] &= ~frag_bit;
         panvk_g2_rec_stat(PANVK_G2_REC_CLEAN_DROP + (vt ? 0 : 1));
         if (vt) {
            lazy->fs_storage_before = lazy->fs_global_before = false;
            lazy->vt_any = lazy->mask[i] != 0;
         } else {
            lazy->cfs_w_before = lazy->cfs_g_before = false;
         }
         if (!lazy->mask[i]) {
            /* Keep the visibility half of the barriers that deferred it. */
            struct panvk_cache_flush_info cache_flush = lazy->flush[i];
            g2_inv_defer(cmdbuf, i, &cache_flush);
            lazy->flush[i] = (struct panvk_cache_flush_info){0};
            if (!panvk_cache_flush_is_nop(&cache_flush)) {
               struct cs_builder *fb = &cmdbuf->state.cs[i].builder;
               struct cs_index flush_id = cs_scratch_reg32(fb, 0);
               const bool sup = lazy->suppress;

               lazy->suppress = true;
               cs_move32_to(fb, flush_id, 0);
               cs_flush_caches(fb, cache_flush.l2, cache_flush.lsc, cache_flush.others,
                               flush_id, cs_defer(SB_IMM_MASK, SB_ID(IMM_FLUSH)));
               cs_wait_slot(fb, SB_ID(IMM_FLUSH));
               lazy->suppress = sup;
            }
         }
      }
   }

   uint32_t mask = lazy->mask[i] & ~keep;

   if (!mask)
      return;
   if ((mask & frag_bit) && i != PANVK_SUBQUEUE_FRAGMENT)
      g2_merge_note(cmdbuf, i == PANVK_SUBQUEUE_VERTEX_TILER ? PANVK_G2_MERGE_WAIT_VT
                                                             : PANVK_G2_MERGE_WAIT_CS);
   if ((mask & frag_bit) && i != PANVK_SUBQUEUE_FRAGMENT)
      g2_pm_before_wait(cmdbuf, i);
   panvk_g2_trace("lazywait sq=%u for=%#x site=%u", i, mask, site);
   const bool track = panvk_per_arch(g2_vt_track)() && i == PANVK_SUBQUEUE_COMPUTE;
   if (track)
      g2_track_check_compute(cmdbuf);
   if (panvk_g2_diagnostics && i == PANVK_SUBQUEUE_VERTEX_TILER &&
       (mask & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)))
      panvk_g2_rec_stat(PANVK_G2_REC_VTF_SITE + MIN2(site, PANVK_G2_LAZY_SITE_OTHER));
   if (i == PANVK_SUBQUEUE_VERTEX_TILER && (mask & BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE))) {
      if (panvk_g2_diagnostics && !lazy->vtc_seen)
         panvk_g2_rec_stat(PANVK_G2_REC_VTC_FIRST);
      else if (panvk_g2_diagnostics)
         panvk_g2_rec_stat((site == PANVK_G2_LAZY_SITE_BEGIN ? PANVK_G2_REC_VTC_BEGIN_BUF
                                                             : PANVK_G2_REC_VTC_OTHER_BUF) +
                           (lazy->cs_wbuf ? 0 : 1));
      lazy->cs_wbuf = false;
      lazy->vtc_seen = true;
   }

   struct cs_builder *b = &cmdbuf->state.cs[i].builder;
   struct cs_index tmp_regs = cs_scratch_reg_tuple(b, 0, 4);
   const bool suppress = lazy->suppress;

   if (i == PANVK_SUBQUEUE_COMPUTE && lazy->owed_frag) {
      struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
      const uint32_t frag = PANVK_SUBQUEUE_FRAGMENT;
      struct cs_builder *fb = &cmdbuf->state.cs[frag].builder;
      struct cs_index sync_addr = cs_scratch_reg64(fb, 0);
      struct cs_index add_val = cs_scratch_reg64(fb, 2);

      lazy->owed_frag = false;
      if (lazy->mask[frag])
         panvk_per_arch(g2_flush_lazy_waits)(cmdbuf, frag);

      lazy->suppress = true;
      int32_t point = ++cmdbuf->state.cs[frag].relative_sync_point;
      if (debug_get_option_g2_barrier_sb()) {
         g2_sbw_give(cmdbuf, frag, i, dev->csf.sb.all_iters_mask, false);
      } else {
         cs_load64_to(fb, sync_addr, cs_subqueue_ctx_reg(fb),
                      offsetof(struct panvk_cs_subqueue_context, syncobjs));
         cs_add_imm64(fb, sync_addr, sync_addr,
                      sizeof(struct panvk_cs_sync64) * frag);
         cs_move64_to(fb, add_val, 1);
         panvk_instr_sync64_add(cmdbuf, frag, true, MALI_CS_SYNC_SCOPE_CSG,
                                add_val, sync_addr,
                                cs_defer(dev->csf.sb.all_iters_mask,
                                         SB_ID(DEFERRED_SYNC)));
      }
      lazy->sync_point[i][frag] = MAX2(lazy->sync_point[i][frag], point);
      memset(&cmdbuf->state.g2_quiet, 0, sizeof(cmdbuf->state.g2_quiet));
      panvk_g2_rec_stat(PANVK_G2_REC_OWED_EMIT);
   }

   lazy->mask[i] &= keep;
   if (i == PANVK_SUBQUEUE_VERTEX_TILER) {
      lazy->vt_any = (lazy->mask[i] & ~BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)) != 0;
      cmdbuf->state.g2_track.open &= ~mask;
   }
   if (i == PANVK_SUBQUEUE_COMPUTE && (mask & frag_bit))
      g2_track_cf_waited(&cmdbuf->state.g2_track);
   if (i == PANVK_SUBQUEUE_COMPUTE && (mask & BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER)))
      g2_track_cv_waited(&cmdbuf->state.g2_track);
   lazy->suppress = true;

   u_foreach_bit(j, mask) {
      struct cs_index sync_addr = cs_reg64(b, tmp_regs.reg);
      struct cs_index wait_val = cs_reg64(b, tmp_regs.reg + 2);

      if (panvk_per_arch(g2_sbw_wait)(cmdbuf, i, j, lazy->sync_point[i][j])) {
         panvk_g2_rec_stat(PANVK_G2_REC_LAZY_EMIT + i);
         continue;
      }
      cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, syncobjs));
      cs_add_imm64(b, sync_addr, sync_addr, sizeof(struct panvk_cs_sync64) * j);
      cs_add_imm64(b, wait_val, cs_progress_seqno_reg(b, j),
                   lazy->sync_point[i][j]);
      panvk_instr_sync64_wait(cmdbuf, i, false, MALI_CS_CONDITION_GREATER,
                              wait_val, sync_addr);
      panvk_g2_rec_stat(PANVK_G2_REC_LAZY_EMIT + i);
   }

   /* The visibility half of the barriers that deferred this. */
   struct panvk_cache_flush_info cache_flush = lazy->flush[i];
   g2_inv_defer(cmdbuf, i, &cache_flush);
   if (!panvk_cache_flush_is_nop(&cache_flush)) {
      struct cs_index flush_id = cs_scratch_reg32(b, 0);

      cs_move32_to(b, flush_id, 0);
      cs_flush_caches(b, cache_flush.l2, cache_flush.lsc, cache_flush.others,
                      flush_id, cs_defer(SB_IMM_MASK, SB_ID(IMM_FLUSH)));
      cs_wait_slot(b, SB_ID(IMM_FLUSH));
   }
   /* Waits still deferred redo the flush once they are emitted. */
   if (!lazy->mask[i])
      lazy->flush[i] = (struct panvk_cache_flush_info){0};

   if (i == PANVK_SUBQUEUE_VERTEX_TILER &&
       !(lazy->mask[i] & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT))) {
      lazy->fs_storage_before = false;
      lazy->fs_global_before = false;
   }
   if (i == PANVK_SUBQUEUE_COMPUTE &&
       !(lazy->mask[i] & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)))
      lazy->cfs_w_before = lazy->cfs_g_before = false;

   if (track)
      cmdbuf->state.g2_track.compute_pos = panvk_per_arch(g2_compute_pos)(cmdbuf);
   if (i == PANVK_SUBQUEUE_VERTEX_TILER && !lazy->mask[i] && (panvk_per_arch(g2_vt_track)() & 2))
      g2_track_settle(&cmdbuf->state.g2_track);
   lazy->suppress = suppress;
}

static void
g2_lazy_cfs_defer(__typeof__(((struct panvk_cmd_buffer *)0)->state.g2_lazy) *lazy)
{
   lazy->cfs_w_before |= lazy->cfs_w_after;
   lazy->cfs_g_before |= lazy->cfs_g_after;
   lazy->cfs_w_after = lazy->cfs_g_after = false;
}

/* Move the waits a barrier asks for that can wait into g2_lazy. */
static void
g2_defer_waits(struct panvk_cmd_buffer *cmdbuf, struct panvk_cs_deps *deps)
{
   __typeof__(cmdbuf->state.g2_lazy) *lazy = &cmdbuf->state.g2_lazy;

   if (!debug_get_option_g2_lazy_waits() || !lazy->allow)
      return;

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      uint32_t defer = deps->dst[i].wait_subqueue_mask;

      if (deps->dst[i].conditional)
         continue;
      if (i == PANVK_SUBQUEUE_VERTEX_TILER)
         defer &= BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT);
      else if (i != PANVK_SUBQUEUE_COMPUTE)
         continue;
      if (!defer)
         continue;

      u_foreach_bit(j, defer) {
         lazy->sync_point[i][j] = cmdbuf->state.cs[j].relative_sync_point;
         panvk_g2_rec_stat(PANVK_G2_REC_LAZY_DEFER + i);
      }
      lazy->mask[i] |= defer;
      lazy->flush[i].l2 |= deps->src[i].cache_flush.l2;
      lazy->flush[i].lsc |= deps->src[i].cache_flush.lsc;
      lazy->flush[i].others |= deps->src[i].cache_flush.others;
      deps->dst[i].wait_subqueue_mask &= ~defer;

      if (i == PANVK_SUBQUEUE_VERTEX_TILER) {
         lazy->fs_storage_before |= lazy->fs_storage_after;
         lazy->fs_storage_after = false;
         lazy->fs_global_before |= lazy->fs_global_after;
         lazy->fs_global_after = false;
      } else if (defer & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)) {
         g2_lazy_cfs_defer(lazy);
         if (panvk_per_arch(g2_vt_track)() & 2048)
            g2_track_cf_defer(&cmdbuf->state.g2_track);
      }
   }
}

struct g2_quiet_plan {
   bool on, defer;
   uint32_t quiet;
   uintptr_t start[PANVK_SUBQUEUE_COUNT];
   int32_t extra[PANVK_SUBQUEUE_COUNT][PANVK_SUBQUEUE_COUNT];
};

static void
g2_quiet_need(const __typeof__(((struct panvk_cmd_buffer *)0)->state.g2_quiet) *q,
              const struct panvk_cs_deps *deps, struct g2_quiet_plan *plan,
              uint32_t i, uint32_t x, int32_t point)
{
   if (x == i || point <= 0 || q->waited[i][x] >= point)
      return;
   /* Nor through a third subqueue, or the pair is not really gone. */
   if (panvk_g2_live(PANVK_G2_LIVE_SKIP_PAIRS, debug_get_option_g2_barrier_skip_pairs()) &
       BITFIELD_BIT(i * 3 + x))
      return;
   /* It signals now and i waits for that newer point anyway. */
   if (deps->dst[i].wait_subqueue_mask & BITFIELD_BIT(x))
      return;
   plan->extra[i][x] = MAX2(plan->extra[i][x], point);
}

/* A few signals only wait for loads and stores of the command stream itself, or for a cache flush
 * (vkCmdCopyQueryPoolResults of time stamps, vkCmdWaitEvents2), not for the jobs of the subqueue.
 * Such a signal may come before an older one that does wait for them, so it says nothing about
 * older sync points either, nor about the jobs to whoever comes later. */
static bool
g2_partial_signal(const struct panvk_cmd_buffer *cmdbuf, const struct panvk_cs_deps *deps, uint32_t i)
{
   const uint32_t iters = to_panvk_device(cmdbuf->vk.base.device)->csf.sb.all_iters_mask;

   return ((deps->src[i].wait_sb_mask | deps->g2_signal_defer_sb[i]) & iters) != iters;
}

/* Called once the waits are normalized. Takes quiet sources out of the
 * barrier and lists the older sync points their waiters need instead. */
static void
g2_quiet_prepare(struct panvk_cmd_buffer *cmdbuf, struct panvk_cs_deps *deps,
                 struct g2_quiet_plan *plan)
{
   __typeof__(cmdbuf->state.g2_quiet) *q = &cmdbuf->state.g2_quiet;

   memset(plan, 0, sizeof(*plan));
   if (!debug_get_option_g2_quiet_skip())
      return;

   bool usable = !debug_get_option_g2_lazy_waits();
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (deps->dst[i].conditional)
         usable = false;
   }
   if (!usable) {
      memset(q, 0, sizeof(*q));
      return;
   }

   const uint32_t iters = to_panvk_device(cmdbuf->vk.base.device)->csf.sb.all_iters_mask;

   plan->on = true;
   plan->defer = debug_get_option_g2_quiet_skip() & 2;
   uint32_t waited_on = 0;
   if (panvk_g2_diagnostics) {
      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
         waited_on |= deps->dst[i].wait_subqueue_mask;
   }
   for (uint32_t j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
      plan->start[j] = g2_cs_pos(&cmdbuf->state.cs[j].builder);
      const uint32_t signal_sb = q->signal_sb[j];

      if (q->pos[j] && plan->start[j] == q->pos[j] &&
          q->point[j] == cmdbuf->state.cs[j].relative_sync_point &&
          !(deps->src[j].wait_sb_mask & ~q->sb[j]) &&
          /* The last signal was no partial one. */
          (signal_sb & iters) == iters && !(deps->g2_signal_defer_sb[j] & ~signal_sb) &&
          !(deps->g2_defer_others[j] & ~q->flush[j].others) &&
          g2_flush_covered(&deps->src[j].cache_flush, &q->flush[j]))
         plan->quiet |= BITFIELD_BIT(j);
      else if (waited_on & BITFIELD_BIT(j))
         panvk_g2_trace("quietmiss sq=%u pos0=%d pos=%d d=%ld point=%d sb=%d flush=%d",
                        j, q->pos[j] == 0, plan->start[j] == q->pos[j],
                        (long)((intptr_t)plan->start[j] - (intptr_t)q->pos[j]) / 8,
                        q->point[j] == cmdbuf->state.cs[j].relative_sync_point,
                        !(deps->src[j].wait_sb_mask & ~q->sb[j]),
                        g2_flush_covered(&deps->src[j].cache_flush, &q->flush[j]));
   }

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      uint32_t from_quiet = deps->dst[i].wait_subqueue_mask & plan->quiet;

      deps->dst[i].wait_subqueue_mask &= ~plan->quiet;
      u_foreach_bit(j, from_quiet) {
         g2_quiet_need(q, deps, plan, i, j, q->point[j]);
         for (uint32_t k = 0; k < PANVK_SUBQUEUE_COUNT; k++)
            g2_quiet_need(q, deps, plan, i, k, q->waited[j][k]);
      }
   }

   u_foreach_bit(j, plan->quiet) {
      deps->src[j].wait_sb_mask = 0;
      deps->src[j].cache_flush = (struct panvk_cache_flush_info){0};
   }
}

static void
g2_quiet_emit_extra(struct cs_builder *b, struct panvk_cmd_buffer *cmdbuf,
                    const struct g2_quiet_plan *plan, uint32_t i,
                    struct cs_index tmp_regs)
{
   for (uint32_t x = 0; x < PANVK_SUBQUEUE_COUNT; x++) {
      if (!plan->extra[i][x])
         continue;
      if (panvk_per_arch(g2_sbw_wait)(cmdbuf, i, x, plan->extra[i][x]))
         continue;

      struct cs_index sync_addr = cs_reg64(b, tmp_regs.reg);
      struct cs_index wait_val = cs_reg64(b, tmp_regs.reg + 2);

      cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, syncobjs));
      cs_add_imm64(b, sync_addr, sync_addr, sizeof(struct panvk_cs_sync64) * x);
      cs_add_imm64(b, wait_val, cs_progress_seqno_reg(b, x),
                   plan->extra[i][x]);
      panvk_instr_sync64_wait(cmdbuf, i, false, MALI_CS_CONDITION_GREATER,
                              wait_val, sync_addr);
   }
}

static bool
g2_quiet_defer(struct panvk_cmd_buffer *cmdbuf,
               const struct panvk_cs_deps *deps,
               const struct g2_quiet_plan *plan, uint32_t i)
{
   __typeof__(cmdbuf->state.g2_lazy) *lazy = &cmdbuf->state.g2_lazy;

   if (!plan->defer || !lazy->allow ||
       (i == PANVK_SUBQUEUE_VERTEX_TILER && lazy->in_render))
      return false;

   for (uint32_t x = 0; x < PANVK_SUBQUEUE_COUNT; x++) {
      int32_t point = plan->extra[i][x];

      if (deps->dst[i].wait_subqueue_mask & BITFIELD_BIT(x))
         point = cmdbuf->state.cs[x].relative_sync_point;
      if (!point)
         continue;

      if (lazy->mask[i] & BITFIELD_BIT(x))
         point = MAX2(point, lazy->sync_point[i][x]);
      lazy->sync_point[i][x] = point;
      lazy->mask[i] |= BITFIELD_BIT(x);
      /* The barrier invalidated the read-only caches before this wait. Draws recorded in between
       * may have filled them again. */
      if (i == PANVK_SUBQUEUE_VERTEX_TILER && (panvk_per_arch(g2_vt_track)() & 2))
         lazy->flush[i].others |= MALI_CS_OTHER_FLUSH_MODE_INVALIDATE;
      /* The same for a dispatch that goes ahead of the wait. */
      if (i == PANVK_SUBQUEUE_COMPUTE && (panvk_per_arch(g2_vt_track)() & 4096))
         lazy->flush[i].others |= MALI_CS_OTHER_FLUSH_MODE_INVALIDATE;
      /* A wait on the fragment subqueue alone follows the PANVK_G2_LAZY_WAITS
       * rules: the draw path emits it before vertex work that could see
       * fragment output. Anything else is emitted before a pass starts. */
      if (i == PANVK_SUBQUEUE_VERTEX_TILER) {
         if (x == PANVK_SUBQUEUE_FRAGMENT) {
            lazy->fs_storage_before |= lazy->fs_storage_after;
            lazy->fs_storage_after = false;
            lazy->fs_global_before |= lazy->fs_global_after;
            lazy->fs_global_after = false;
            /* It can stand for compute work the fragment subqueue has waited for. */
            if (cmdbuf->state.g2_quiet.waited[x][PANVK_SUBQUEUE_COMPUTE] >
                cmdbuf->state.g2_quiet.waited[i][PANVK_SUBQUEUE_COMPUTE])
               lazy->vt_any = true;
         } else {
            lazy->vt_any = true;
         }
      } else if (i == PANVK_SUBQUEUE_COMPUTE && x == PANVK_SUBQUEUE_FRAGMENT) {
         g2_lazy_cfs_defer(lazy);
         if (panvk_per_arch(g2_vt_track)() & 2048)
            g2_track_cf_defer(&cmdbuf->state.g2_track);
      } else if (i == PANVK_SUBQUEUE_COMPUTE && x == PANVK_SUBQUEUE_VERTEX_TILER) {
         if (panvk_per_arch(g2_vt_async)() & 4)
            g2_track_cv_defer(&cmdbuf->state.g2_track);
      }
   }

   return true;
}

static void
g2_quiet_record(struct panvk_cmd_buffer *cmdbuf,
                const struct panvk_cs_deps *deps,
                const struct g2_quiet_plan *plan, uint32_t signaled, uint32_t partial)
{
   __typeof__(cmdbuf->state.g2_quiet) *q = &cmdbuf->state.g2_quiet;

   if (!plan->on)
      return;

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      u_foreach_bit(x, deps->dst[i].wait_subqueue_mask & ~partial)
         q->waited[i][x] = cmdbuf->state.cs[x].relative_sync_point;
      for (uint32_t x = 0; x < PANVK_SUBQUEUE_COUNT; x++)
         q->waited[i][x] = MAX2(q->waited[i][x], plan->extra[i][x]);
   }

   for (uint32_t j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
      bool keep = false;

      if (signaled & BITFIELD_BIT(j)) {
         q->point[j] = cmdbuf->state.cs[j].relative_sync_point;
         /* A signal that waited for the jobs instead of the subqueue is no wait of its own. */
         q->sb[j] = deps->src[j].wait_sb_mask;
         q->signal_sb[j] = q->sb[j] | deps->g2_signal_defer_sb[j] | deps->g2_defer_flush_sb[j];
         q->flush[j] = deps->src[j].cache_flush;
         q->flush[j].others |= deps->g2_defer_others[j];
         keep = true;
      } else if (plan->start[j] && plan->start[j] == q->pos[j]) {
         /* Only barrier work since the last record. */
         keep = true;
      }

      q->pos[j] = keep ? g2_cs_pos(&cmdbuf->state.cs[j].builder) : 0;
   }
}
#endif

#if PAN_ARCH == 15
/* PANVK_G2_VT_TRACK bit 11: the compute subqueue signals at a barrier with a wait on the fragment
 * subqueue still deferred (a copy went ahead of fragment work). Whoever waits for the signal
 * cannot count on that wait. The fragment subqueue follows its own work anyway; the vertex/tiler
 * subqueue takes the wait over as one deferred on the fragment subqueue, which its draws emit
 * once they touch what fragment work wrote. Returns the waits the compute subqueue keeps
 * deferred instead of emitting them before the signal. */
static uint32_t
g2_cf_hand_over(struct panvk_cmd_buffer *cmdbuf, const struct panvk_cs_deps *deps,
                const struct g2_quiet_plan *plan, bool conditional)
{
   __typeof__(cmdbuf->state.g2_lazy) *lazy = &cmdbuf->state.g2_lazy;
   const uint32_t c = PANVK_SUBQUEUE_COMPUTE, f = PANVK_SUBQUEUE_FRAGMENT,
                  vt = PANVK_SUBQUEUE_VERTEX_TILER;

   if (!(lazy->mask[c] & BITFIELD_BIT(f)) ||
       (panvk_per_arch(g2_vt_track)() & (2 | 2048)) != (2 | 2048))
      return 0;
   const bool vt_waits = deps->dst[vt].wait_subqueue_mask & BITFIELD_BIT(c);
   if (vt_waits && (conditional || !lazy->allow || lazy->in_render)) {
      panvk_g2_rec_stat(PANVK_G2_REC_CF_SIG_EMIT);
      return 0;
   }
   if (vt_waits) {
      int32_t point = lazy->sync_point[c][f];

      if (lazy->mask[vt] & BITFIELD_BIT(f))
         point = MAX2(point, lazy->sync_point[vt][f]);
      lazy->sync_point[vt][f] = point;
      lazy->mask[vt] |= BITFIELD_BIT(f);
      lazy->flush[vt].others |= MALI_CS_OTHER_FLUSH_MODE_INVALIDATE;
      lazy->fs_storage_before |= lazy->fs_storage_after;
      lazy->fs_storage_after = false;
      lazy->fs_global_before |= lazy->fs_global_after;
      lazy->fs_global_after = false;
      cmdbuf->state.g2_track.pend |= BITFIELD_BIT(f);
      if (plan->on)
         cmdbuf->state.g2_quiet.waited[vt][f] = MAX2(cmdbuf->state.g2_quiet.waited[vt][f], point);
   }
   panvk_g2_rec_stat(PANVK_G2_REC_CF_HANDED);
   return BITFIELD_BIT(f);
}

/* PANVK_G2_VT_ASYNC bit 2: the same for a wait on the vertex/tiler subqueue. The fragment subqueue
 * takes it over: a later pass may write what earlier vertex work still reads. The vertex/tiler
 * subqueue only has to follow its own work when a vertex shader writes memory, and then waits for
 * it itself (g2_vt_async_draw()). */
static uint32_t
g2_cv_hand_over(struct panvk_cmd_buffer *cmdbuf, const struct panvk_cs_deps *deps,
                const struct g2_quiet_plan *plan, bool conditional)
{
   __typeof__(cmdbuf->state.g2_lazy) *lazy = &cmdbuf->state.g2_lazy;
   const uint32_t c = PANVK_SUBQUEUE_COMPUTE, f = PANVK_SUBQUEUE_FRAGMENT,
                  vt = PANVK_SUBQUEUE_VERTEX_TILER;

   if (!(lazy->mask[c] & BITFIELD_BIT(vt)) || (panvk_per_arch(g2_vt_async)() & 5) != 5)
      return 0;
   if (conditional || !lazy->allow || lazy->in_render || !plan->on ||
       cmdbuf->state.g2_track.vt_wrote) {
      panvk_g2_rec_stat(PANVK_G2_REC_CV_SIG_EMIT);
      return 0;
   }
   if (deps->dst[f].wait_subqueue_mask & BITFIELD_BIT(c)) {
      int32_t point = lazy->sync_point[c][vt];

      if (cmdbuf->state.g2_quiet.waited[f][vt] < point) {
         if (lazy->mask[f] & BITFIELD_BIT(vt))
            point = MAX2(point, lazy->sync_point[f][vt]);
         lazy->sync_point[f][vt] = point;
         lazy->mask[f] |= BITFIELD_BIT(vt);
         cmdbuf->state.g2_quiet.waited[f][vt] = point;
      }
   }
   cmdbuf->state.g2_track.vt_open = true;
   panvk_g2_rec_stat(PANVK_G2_REC_CV_HANDED);
   return BITFIELD_BIT(vt);
}
#endif

static void
emit_barrier_csf(struct panvk_cmd_buffer *cmdbuf, struct panvk_cs_deps deps)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   uint32_t wait_subqueue_mask = 0;
   uint32_t utrace_subqueue_mask = 0;
#if PAN_ARCH == 15
   const bool g2_tracking = panvk_per_arch(g2_vt_track)();
   const bool g2_own = cmdbuf->state.g2_track.own_compute;
   if (g2_tracking) {
      g2_track_check_compute(cmdbuf);
      /* What the barrier records on the compute subqueue itself writes no memory. Emitting the
       * waits left pending looks again, after it has begun to. */
      cmdbuf->state.g2_track.own_compute = true;
   }
   const uint32_t g2_vt_waits_for = deps.dst[PANVK_SUBQUEUE_VERTEX_TILER].wait_subqueue_mask &
                                    ~BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
   if (cmdbuf->state.g2_lazy.owed_frag) {
      bool resolve = deps.dst[PANVK_SUBQUEUE_VERTEX_TILER].wait_subqueue_mask &
                     BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);

      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
         resolve |= deps.dst[i].conditional;
      if (resolve)
         panvk_per_arch(g2_flush_lazy_waits)(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   }
   const bool g2_suppress = cmdbuf->state.g2_lazy.suppress;
   cmdbuf->state.g2_lazy.suppress = true;
   cmdbuf->state.g2_sbw.in_barrier++;
   const bool g2_adjacent = g2_dedup_flushes(cmdbuf, &deps);
#endif
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      /* no need to perform both types of waits on the same subqueue */
      if (deps.src[i].wait_sb_mask)
         deps.dst[i].wait_subqueue_mask &= ~BITFIELD_BIT(i);
      assert(!(deps.dst[i].wait_subqueue_mask & BITFIELD_BIT(i)));

      wait_subqueue_mask |= deps.dst[i].wait_subqueue_mask;

      if (deps.src[i].wait_sb_mask || deps.dst[i].wait_subqueue_mask ||
          !panvk_cache_flush_is_nop(&deps.src[i].cache_flush))
         utrace_subqueue_mask |= BITFIELD_BIT(i);
   }

#if PAN_ARCH == 15
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (i != PANVK_SUBQUEUE_FRAGMENT &&
          (deps.dst[i].wait_subqueue_mask & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)))
         g2_merge_note(cmdbuf, PANVK_G2_MERGE_BARRIER);
   }
   struct g2_quiet_plan g2_plan;
   uint32_t g2_signaled = 0, g2_partial = 0;

   /* A barrier that lets compute work read through the texture cache, behind one that made it wait
    * for fragment work: the wait is still pending, and what is invalidated here may be filled
    * again before it is over. */
   if ((cmdbuf->state.g2_lazy.mask[PANVK_SUBQUEUE_COMPUTE] &
        BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)) &&
       !(deps.src[PANVK_SUBQUEUE_FRAGMENT].cache_flush.others |
         deps.g2_defer_others[PANVK_SUBQUEUE_FRAGMENT] | cmdbuf->state.g2_pm.others))
      cmdbuf->state.g2_lazy.flush[PANVK_SUBQUEUE_COMPUTE].others |=
         deps.src[PANVK_SUBQUEUE_COMPUTE].cache_flush.others;

   g2_quiet_prepare(cmdbuf, &deps, &g2_plan);
   bool g2_conditional_barrier = false;
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      g2_conditional_barrier |= deps.dst[i].conditional;
   if (g2_plan.on) {
      wait_subqueue_mask = 0;
      utrace_subqueue_mask = 0;
      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
         bool extra = false;

         for (uint32_t x = 0; x < PANVK_SUBQUEUE_COUNT; x++)
            extra |= g2_plan.extra[i][x] != 0;

         wait_subqueue_mask |= deps.dst[i].wait_subqueue_mask;
         if (deps.src[i].wait_sb_mask || deps.dst[i].wait_subqueue_mask ||
             extra || !panvk_cache_flush_is_nop(&deps.src[i].cache_flush))
            utrace_subqueue_mask |= BITFIELD_BIT(i);
      }
   }
#endif

   u_foreach_bit(i, utrace_subqueue_mask)
      panvk_per_arch(panvk_instr_begin_work)(i, cmdbuf,
                                             PANVK_INSTR_WORK_TYPE_BARRIER);

   if (panvk_g2_diagnostics && utrace_subqueue_mask) {
      panvk_g2_rec_stat(PANVK_G2_REC_BARRIERS);
      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
         if (deps.src[i].wait_sb_mask & dev->csf.sb.all_iters_mask)
            panvk_g2_rec_stat(PANVK_G2_REC_SELF_WAIT + i);
         u_foreach_bit(j, deps.dst[i].wait_subqueue_mask)
            panvk_g2_rec_stat(PANVK_G2_REC_CROSS_WAIT + i * 3 + j);
         if (!panvk_cache_flush_is_nop(&deps.src[i].cache_flush))
            panvk_g2_rec_stat(PANVK_G2_REC_FLUSH + i);
      }
   }

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, i);
      struct panvk_cs_state *cs_state = &cmdbuf->state.cs[i];

      if (deps.src[i].wait_sb_mask)
         cs_wait_slots(b, deps.src[i].wait_sb_mask);

      /* Every compute job recorded so far has finished once this wait
       * passes, so their WLS blocks can serve later dispatches. */
      if (i == PANVK_SUBQUEUE_COMPUTE &&
          (deps.src[i].wait_sb_mask & dev->csf.sb.all_iters_mask) ==
             dev->csf.sb.all_iters_mask) {
#if PAN_ARCH == 15
         g2_cc_waited(cmdbuf);
#else
         for (uint32_t w = 0; w < cmdbuf->wls.count; w++)
            cmdbuf->wls.blocks[w].busy = false;
         cmdbuf->wls.shared_busy = 0;
#endif
      }
#if PAN_ARCH == 15
      if (i == PANVK_SUBQUEUE_VERTEX_TILER &&
          (deps.src[i].wait_sb_mask & dev->csf.sb.all_iters_mask) == dev->csf.sb.all_iters_mask)
         cmdbuf->state.g2_track.vt_wrote = cmdbuf->state.g2_track.vt_open = false;
#endif

      struct panvk_cache_flush_info cache_flush = deps.src[i].cache_flush;
      if (!panvk_cache_flush_is_nop(&cache_flush)) {
         struct cs_index flush_id = cs_scratch_reg32(b, 0);

         panvk_per_arch(panvk_instr_begin_work)(
            i, cmdbuf, PANVK_INSTR_WORK_TYPE_FLUSH_CACHE);
         cs_move32_to(b, flush_id, 0);
         cs_flush_caches(b, cache_flush.l2, cache_flush.lsc, cache_flush.others,
                         flush_id, cs_defer(SB_IMM_MASK, SB_ID(IMM_FLUSH)));
         cs_wait_slot(b, SB_ID(IMM_FLUSH));
         struct panvk_instr_end_args instr_info_flush = {
            .flush_cache = {
               .l2 = cache_flush.l2,
               .lsc = cache_flush.lsc,
               .other = cache_flush.others,
            }};
         panvk_per_arch(panvk_instr_end_work)(
            i, cmdbuf, PANVK_INSTR_WORK_TYPE_FLUSH_CACHE, &instr_info_flush);
      }

      /* If no one waits on us, there's no point signaling the sync object. */
      if (wait_subqueue_mask & BITFIELD_BIT(i)) {
         struct cs_index sync_addr = cs_scratch_reg64(b, 0);
         struct cs_index add_val = cs_scratch_reg64(b, 2);

         struct cs_async_op signal_async = cs_now();

#if PAN_ARCH == 15
         if (g2_partial_signal(cmdbuf, &deps, i))
            g2_partial |= BITFIELD_BIT(i);
         if (deps.g2_signal_defer_sb[i] &&
             deps.g2_defer_others[i] != MALI_CS_OTHER_FLUSH_MODE_NONE) {
            struct cs_index flush_id = cs_scratch_reg32(b, 0);

            cs_move32_to(b, flush_id, 0);
            cs_flush_caches(b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_NONE,
                            deps.g2_defer_others[i], flush_id,
                            cs_defer(deps.g2_signal_defer_sb[i], SB_ID(DEFERRED_FLUSH)));
            deps.g2_defer_flush_sb[i] = deps.g2_signal_defer_sb[i];
            deps.g2_signal_defer_sb[i] = SB_MASK(DEFERRED_FLUSH);
         }
         if (deps.g2_signal_defer_sb[i])
            signal_async = cs_defer(deps.g2_signal_defer_sb[i], SB_ID(DEFERRED_SYNC));
         assert(deps.src[i].wait_sb_mask || deps.g2_signal_defer_sb[i]);

         /* The signal covers the waits it deferred, whichever switch deferred them: with
          * PANVK_G2_LAZY_WAITS the plan does not defer, but waits from earlier barriers may
          * still be pending, and whoever waits on this signal relies on them. Not in a
          * conditional barrier: the flush would only run on the taken path, and its caller
          * keeps values in scratch registers across it. */
         if ((g2_plan.defer ||
              (debug_get_option_g2_lazy_waits() && !g2_conditional_barrier)) &&
             cmdbuf->state.g2_lazy.mask[i] &&
             !(i == PANVK_SUBQUEUE_VERTEX_TILER && cmdbuf->state.g2_lazy.vt_signal_covered)) {
            const uint32_t sig_keep =
               i == PANVK_SUBQUEUE_COMPUTE
                  ? g2_cf_hand_over(cmdbuf, &deps, &g2_plan, g2_conditional_barrier) |
                       g2_cv_hand_over(cmdbuf, &deps, &g2_plan, g2_conditional_barrier)
                  : 0;

            panvk_per_arch(g2_flush_lazy_waits_ex)(cmdbuf, i, sig_keep, PANVK_G2_LAZY_SITE_SIGNAL);
         }
         /* Whoever waits here relies on what an earlier command buffer left pending, too. */
         if (i == PANVK_SUBQUEUE_VERTEX_TILER && cmdbuf->state.g2_track.open &&
             !cmdbuf->state.g2_lazy.vt_signal_covered && !cmdbuf->state.g2_lazy.vt_open_covered)
            cmdbuf->state.g2_track.early_all |= G2_EARLY_SIGNAL;

         if (debug_get_option_g2_barrier_sb()) {
            /* One token for every subqueue this barrier makes wait for i, whether it waits
             * now or leaves the wait for later. */
            ++cs_state->relative_sync_point;
            for (uint32_t k = 0; k < PANVK_SUBQUEUE_COUNT; k++) {
               if (i == PANVK_SUBQUEUE_FRAGMENT &&
                   (debug_get_option_g2_skip_clean_sites() & BITFIELD_BIT(19)))
                  continue;
               /* Most of these waits never happen: the token would only pile up. */
               if (k == PANVK_SUBQUEUE_VERTEX_TILER && (panvk_per_arch(g2_vt_track)() & 2))
                  continue;
               if (k == i || !(deps.dst[k].wait_subqueue_mask & BITFIELD_BIT(i)))
                  continue;
               if (g2_plan.defer && cmdbuf->state.g2_lazy.allow && !deps.dst[k].conditional &&
                   g2_sbw_leave_out(cmdbuf, i, k)) {
                  panvk_g2_rec_stat(PANVK_G2_REC_SBW_LEFT);
                  continue;
               }
               g2_sbw_give(cmdbuf, i, k, deps.g2_signal_defer_sb[i], g2_partial & BITFIELD_BIT(i));
            }
            g2_signaled |= BITFIELD_BIT(i);
            continue;
         }
         /* These signals are counted: one that does not wait for the jobs would stand for an older
          * one that still does. */
         if (deps.g2_signal_defer_sb[i])
            signal_async = cs_defer(deps.g2_signal_defer_sb[i] | SB_MASK(DEFERRED_FLUSH),
                                    SB_ID(DEFERRED_SYNC));
         else
            cs_wait_slot(b, SB_ID(DEFERRED_SYNC));
#else
         assert(deps.src[i].wait_sb_mask);
#endif
         cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                      offsetof(struct panvk_cs_subqueue_context, syncobjs));
         cs_add_imm64(b, sync_addr, sync_addr,
                      sizeof(struct panvk_cs_sync64) * i);
         cs_move64_to(b, add_val, 1);
         panvk_instr_sync64_add(cmdbuf, i, true, MALI_CS_SYNC_SCOPE_CSG,
                                add_val, sync_addr, signal_async);
         ++cs_state->relative_sync_point;
#if PAN_ARCH == 15
         g2_signaled |= BITFIELD_BIT(i);
#endif
      }
   }

#if PAN_ARCH == 15
   /* Not before the signals: they emit the waits earlier barriers left to the vertex/tiler
    * subqueue, which then owes nothing any more. What it waits for at this barrier can be more, a
    * job held back (g2_pm) among it. */
   if (g2_tracking)
      g2_track_barrier(&cmdbuf->state.g2_track, g2_vt_waits_for);
   g2_defer_waits(cmdbuf, &deps);
#endif

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, i);
      struct cs_index tmp_regs = cs_scratch_reg_tuple(b, 0, 4);

      if (deps.dst[i].conditional) {
#if PAN_ARCH == 15
         /* The tokens are there whether or not the condition holds. */
         if (debug_get_option_g2_barrier_sb()) {
            emit_barrier_insert_waits(b, cmdbuf, &deps, i, tmp_regs);
            continue;
         }
#endif
         assert(deps.dst[i].cond_value.reg >= tmp_regs.reg + tmp_regs.size ||
                deps.dst[i].cond_value.reg + deps.dst[i].cond_value.size <=
                   tmp_regs.reg);
         cs_if(b, deps.dst[i].cond, deps.dst[i].cond_value)
            emit_barrier_insert_waits(b, cmdbuf, &deps, i, tmp_regs);
      } else {
#if PAN_ARCH == 15
         if (g2_quiet_defer(cmdbuf, &deps, &g2_plan, i))
            continue;
#endif
         emit_barrier_insert_waits(b, cmdbuf, &deps, i, tmp_regs);
#if PAN_ARCH == 15
         if (g2_plan.on)
            g2_quiet_emit_extra(b, cmdbuf, &g2_plan, i, tmp_regs);
#endif
      }
   }

   u_foreach_bit(i, utrace_subqueue_mask) {
      struct panvk_instr_end_args info = {
         .barrier = {
            .wait_sb_mask = deps.src[i].wait_sb_mask,
            .wait_subqueue_mask = deps.dst[i].wait_subqueue_mask,
         }};
      panvk_per_arch(panvk_instr_end_work)(
         i, cmdbuf, PANVK_INSTR_WORK_TYPE_BARRIER, &info);
   }

#if PAN_ARCH == 15
   if (debug_get_option_g2_flush_dedup())
      g2_record_barrier(cmdbuf, &deps, g2_adjacent);
   g2_quiet_record(cmdbuf, &deps, &g2_plan, g2_signaled, g2_partial);
   cmdbuf->state.g2_lazy.compute_pos =
      g2_cs_pos(&cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
   cmdbuf->state.g2_lazy.suppress = g2_suppress;
   if (g2_tracking) {
      cmdbuf->state.g2_track.compute_pos = panvk_per_arch(g2_compute_pos)(cmdbuf);
      cmdbuf->state.g2_track.own_compute = g2_own;
   }
   cmdbuf->state.g2_sbw.in_barrier--;
#endif
}

void
panvk_per_arch(emit_barrier)(struct panvk_cmd_buffer *cmdbuf,
                             struct panvk_cs_deps deps)
{
#if PAN_ARCH == 15
   if (!cmdbuf->state.g2_pm.barrier_ok)
      g2_pm_break(cmdbuf, PANVK_G2_PM_BARRIER);
#endif
   /* Execute CRC invalidation after all source work and before releasing any
    * destination subqueue. One subqueue performs the state writes.
    */
   if (deps.crc.count) {
      struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
      uint32_t mask = deps.crc.dst_subqueue_mask;
      enum panvk_subqueue_id exec = panvk_crc_exec_subqueue(mask);

      u_foreach_bit(src, deps.crc.src_subqueue_mask) {
         deps.src[src].wait_sb_mask |= dev->csf.sb.all_iters_mask;

         if (src != exec) {
            deps.dst[exec].wait_subqueue_mask |= BITFIELD_BIT(src);
         }
      }

      struct panvk_cs_crc_deps crc = deps.crc;
      memset(&deps.crc, 0, sizeof(deps.crc));
      emit_barrier_csf(cmdbuf, deps);

      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, exec);
      for (uint32_t i = 0; i < crc.count; i++) {
         panvk_per_arch(cmd_invalidate_crc)(b, crc.addrs[i]);
      }

      uint32_t other_dst = crc.dst_subqueue_mask & ~BITFIELD_BIT(exec);
      if (other_dst) {
         struct panvk_cs_deps post = {0};
         post.src[exec].wait_sb_mask = SB_MASK(LS);

         u_foreach_bit(dst, other_dst) {
            post.dst[dst].wait_subqueue_mask = BITFIELD_BIT(exec);
         }

         emit_barrier_csf(cmdbuf, post);
      }

      return;
   }

   emit_barrier_csf(cmdbuf, deps);
}

#if PAN_ARCH == 15
static bool
g2_barrier_touches_host(const VkDependencyInfo *d)
{
   const VkPipelineStageFlags2 host = VK_PIPELINE_STAGE_2_HOST_BIT;

   for (uint32_t i = 0; i < d->memoryBarrierCount; i++) {
      if ((d->pMemoryBarriers[i].srcStageMask | d->pMemoryBarriers[i].dstStageMask) & host)
         return true;
   }
   for (uint32_t i = 0; i < d->bufferMemoryBarrierCount; i++) {
      if ((d->pBufferMemoryBarriers[i].srcStageMask |
           d->pBufferMemoryBarriers[i].dstStageMask) & host)
         return true;
   }
   for (uint32_t i = 0; i < d->imageMemoryBarrierCount; i++) {
      if ((d->pImageMemoryBarriers[i].srcStageMask |
           d->pImageMemoryBarriers[i].dstStageMask) & host)
         return true;
   }
   return false;
}
#endif

#if PAN_ARCH == 15
static bool
g2_owed_compute_ok(struct panvk_cmd_buffer *cmdbuf)
{
   if (!(debug_get_option_g2_owed_compute() & 1) ||
       !(debug_get_option_g2_quiet_skip() & 2) ||
       debug_get_option_g2_lazy_waits() ||
       cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_PRIMARY)
      return false;

   return g2_cs_pos(&cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE].builder) ==
          cmdbuf->state.g2_lazy.compute_pos;
}

static void
g2_owe_compute(struct panvk_cmd_buffer *cmdbuf, struct panvk_cs_deps *deps)
{
   __typeof__(cmdbuf->state.g2_lazy) *lazy = &cmdbuf->state.g2_lazy;
   const uint32_t c = PANVK_SUBQUEUE_COMPUTE;
   const uint32_t frag = PANVK_SUBQUEUE_FRAGMENT;
   struct panvk_cache_flush_info *flush = &deps->src[c].cache_flush;

   panvk_g2_rec_stat(PANVK_G2_REC_OWED_DEFER);
   deps->dst[c].wait_subqueue_mask &= ~BITFIELD_BIT(frag);
   if (debug_get_option_g2_owed_compute() & 4)
      return;

   if (!(lazy->mask[c] & BITFIELD_BIT(frag)))
      lazy->sync_point[c][frag] = 0;
   lazy->mask[c] |= BITFIELD_BIT(frag);
   lazy->owed_frag = true;

   if ((debug_get_option_g2_owed_compute() & 2) &&
       flush->l2 == MALI_CS_FLUSH_MODE_NONE &&
       flush->lsc == MALI_CS_FLUSH_MODE_NONE) {
      lazy->flush[c].others |= flush->others;
      flush->others = MALI_CS_OTHER_FLUSH_MODE_NONE;
   }
}

/* PANVK_G2_IRD bit 1. The fragment subqueue may skip draining for a barrier
 * when nothing outside it waits on it, no L2/LSC maintenance is needed, and
 * everything it may still run is ordered by IRD: fragment jobs of this
 * command buffer that listed their outputs as IRD buffers, without fragment
 * shader stores. The next fragment job drains itself if it can't use IRD. */
static void
g2_ird_relax_barrier(struct panvk_cmd_buffer *cmdbuf,
                     const VkDependencyInfo *info, struct panvk_cs_deps *deps)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   __typeof__(cmdbuf->state.g2_ird) *ird = &cmdbuf->state.g2_ird;
   const uint32_t frag = PANVK_SUBQUEUE_FRAGMENT;
   const uint32_t iters = dev->csf.sb.all_iters_mask;
   const struct panvk_cache_flush_info *flush = &deps->src[frag].cache_flush;

   if (!(deps->src[frag].wait_sb_mask & iters))
      return;

   enum panvk_g2_rec_stat keep = PANVK_G2_REC_IRD_RELAX;
   if (ird->need_drain)
      keep = PANVK_G2_REC_IRD_KEEP_DRAIN;
   bool owe = false;
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (i == frag || !(deps->dst[i].wait_subqueue_mask & BITFIELD_BIT(frag)))
         continue;
      if (i == PANVK_SUBQUEUE_COMPUTE && g2_owed_compute_ok(cmdbuf))
         owe = true;
      else
         keep = PANVK_G2_REC_IRD_KEEP_WAITER;
   }
   if (cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_PRIMARY || deps->crc.count ||
       flush->l2 != MALI_CS_FLUSH_MODE_NONE ||
       flush->lsc != MALI_CS_FLUSH_MODE_NONE || g2_barrier_touches_host(info))
      keep = PANVK_G2_REC_IRD_KEEP_OTHER;

   /* Bit 4: other subqueues waiting on this one don't need the fragment
    * subqueue to drain either. Its signal for them waits for the fragment
    * iterators asynchronously, and IRD still orders the fragment jobs. */
   bool defer_signal = false;
   if (keep == PANVK_G2_REC_IRD_KEEP_WAITER && !ird->need_drain &&
       (panvk_per_arch(g2_ird_mode)() & 16)) {
      keep = PANVK_G2_REC_IRD_RELAX;
      defer_signal = true;
   }

   panvk_g2_rec_stat(keep);
   if (keep != PANVK_G2_REC_IRD_RELAX) {
      ird->need_drain = false;
      ird->owed = false;
      ird->set_any = false;
      ird->crc_any = false;
      ird->crc_n = 0;
      return;
   }

   if (defer_signal) {
      deps->g2_signal_defer_sb[frag] = deps->src[frag].wait_sb_mask & iters;
      if (panvk_per_arch(g2_ird_mode)() & 32)
         deps->g2_defer_others[frag] = deps->src[frag].cache_flush.others;
   }
   else if (owe)
      g2_owe_compute(cmdbuf, deps);
   deps->src[frag].wait_sb_mask &= ~iters;
   deps->src[frag].cache_flush.others = MALI_CS_OTHER_FLUSH_MODE_NONE;
   deps->dst[frag].wait_subqueue_mask &= ~BITFIELD_BIT(frag);
   ird->owed = true;
}

/* PANVK_G2_VT_ASYNC (debug.mesa.panvk.g2.vt.async). Every source subqueue of a barrier drains
 * before it signals, whether or not its own later work has to wait. Before a copy (everything ->
 * transfer, what emulators record between render passes) that stops the vertex/tiler subqueue
 * until all its jobs are done, though only the compute subqueue has to wait for them. Bit 0: with
 * nothing but compute stages in the second scope the vertex/tiler subqueue goes on, and its signal
 * waits for the jobs. Later vertex work can still follow through the compute subqueue, but has
 * nothing to wait for there unless a vertex shader writes memory: not before one has, nor in a
 * draw that does (g2_vt_async_draw()). The same goes for barriers with fragment stages in the
 * second scope, copies among them: the fragment subqueue, which otherwise relies on the
 * vertex/tiler one having drained, then waits for its signal, too. Bit 1, pricing only: whatever
 * vertex shaders write. Bit 2, with bit 0: a buffer copy does not wait for vertex/tiler work that
 * reads nothing of what it writes (g2_track_vertex()), as PANVK_G2_VT_TRACK bit 11 has it for
 * fragment work. Bit 3, with bit 0 and PANVK_G2_INV_LAZY bit 0: barriers with vertex stages in the
 * second scope (everything -> everything) as well. Later vertex work then waits for the other two
 * subqueues as before, and has nothing to wait for in its own as long as no vertex shader
 * writes. */
DEBUG_GET_ONCE_NUM_OPTION(g2_vt_async, "PANVK_G2_VT_ASYNC", 13)

unsigned
panvk_per_arch(g2_vt_async)(void)
{
   const unsigned v = debug_get_option_g2_vt_async();

   /* Draws list what they read as part of PANVK_G2_VT_TRACK. */
   return panvk_per_arch(g2_vt_track)() & 2 ? v : v & ~4u;
}

/* Copies skip a wait the compute subqueue defers on fragment or vertex/tiler work that touches other
 * memory (PANVK_G2_VT_TRACK bit 11, PANVK_G2_VT_ASYNC bit 2). When only one of the two is waited
 * for at a barrier, that stands for older work of the other as well: a pass comes after its own
 * vertex work, whether or not a barrier says so, and the vertex/tiler subqueue emits its waits on
 * fragment work before it signals. The ranges compared do not list that work, so such a wait is
 * not skipped. Called with the dependencies of a pipeline barrier just collected. */
static void
g2_track_stand_in(struct g2_track *t, const struct panvk_cs_deps *deps)
{
   const uint32_t wait = deps->dst[PANVK_SUBQUEUE_COMPUTE].wait_subqueue_mask;
   const bool vt = wait & BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER);
   const bool frag = wait & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT);

   if (vt) {
      t->vt_new = t->cf_for_vt = false;
   } else if (frag && t->vt_new) {
      t->cf_for_vt = true;
      t->vt_new = false;
   }
   if (frag)
      t->cv_for_frag = false;
   else if (vt)
      t->cv_for_frag = true;
}

/* f_follows: whatever the vertex/tiler subqueue may still have to wait for, the fragment subqueue
 * waits for at this barrier itself. */
static void
g2_vt_relax_barrier(struct panvk_cmd_buffer *cmdbuf, const VkDependencyInfo *info,
                    struct panvk_cs_deps *deps, bool f_follows)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const uint32_t vt = PANVK_SUBQUEUE_VERTEX_TILER, c = PANVK_SUBQUEUE_COMPUTE,
                  f = PANVK_SUBQUEUE_FRAGMENT;
   const uint32_t iters = dev->csf.sb.all_iters_mask;
   const unsigned mode = debug_get_option_g2_vt_async();

   if (!(mode & 1) || !(deps->src[vt].wait_sb_mask & iters) || !debug_get_option_g2_barrier_sb() ||
       cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_PRIMARY || cmdbuf->state.g2_lazy.in_render ||
       deps->crc.count || cmdbuf->state.uses_poly_heap ||
       (cmdbuf->state.g2_track.vt_wrote && !(mode & 2)))
      return;

   const uint32_t dst = vk_stages_to_subqueue_mask(vk_collect_dependency_info_dst_stages(info),
                                                   SYNC_SCOPE_SECOND);
   const bool frag = dst & BITFIELD_BIT(f);
   const bool into_vt = (dst & BITFIELD_BIT(vt)) ||
                        (deps->dst[vt].wait_subqueue_mask & ~BITFIELD_BIT(vt));
   if ((into_vt && (!(mode & 8) || deps->dst[vt].conditional)) ||
       !(frag || (deps->dst[c].wait_subqueue_mask & BITFIELD_BIT(vt))) ||
       deps->dst[c].conditional || deps->dst[f].conditional ||
       !panvk_cache_flush_is_nop(&deps->src[vt].cache_flush) || g2_barrier_touches_host(info))
      return;
   if (frag && !f_follows &&
       (cmdbuf->state.g2_lazy.mask[vt] || cmdbuf->state.g2_track.open))
      return;

   if (frag)
      deps->dst[f].wait_subqueue_mask |= BITFIELD_BIT(vt);
   deps->g2_signal_defer_sb[vt] = iters;
   deps->src[vt].wait_sb_mask &= ~iters;
   deps->dst[vt].wait_subqueue_mask &= ~BITFIELD_BIT(vt);
   cmdbuf->state.g2_track.vt_open = true;
   panvk_g2_rec_stat(PANVK_G2_REC_VT_ASYNC);
}

/* PANVK_G2_VT_TRACK bit 14 (g2_cc_dispatch()): the compute subqueue does not wait for its own work
 * at the barrier. Its signal for other subqueues does. */
static void
g2_cc_relax_barrier(struct panvk_cmd_buffer *cmdbuf, const VkDependencyInfo *info,
                    struct panvk_cs_deps *deps)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const uint32_t c = PANVK_SUBQUEUE_COMPUTE;
   const uint32_t iters = dev->csf.sb.all_iters_mask;
   struct g2_cc *cc = &cmdbuf->state.g2_cc;

   if (!g2_cc_on(cmdbuf) || (deps->src[c].wait_sb_mask & iters) != iters)
      return;

   const int64_t mode = panvk_g2_live(PANVK_G2_LIVE_CC, 2);
   if (!mode || !debug_get_option_g2_barrier_sb() || cmdbuf->state.g2_lazy.in_render ||
       deps->crc.count || cmdbuf->state.uses_poly_heap ||
       !panvk_cache_flush_is_nop(&deps->src[c].cache_flush) || g2_barrier_touches_host(info))
      return;

   bool waiter = false;
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (deps->dst[i].conditional)
         return;
      waiter |= i != c && (deps->dst[i].wait_subqueue_mask & BITFIELD_BIT(c));
   }
   if (waiter && mode == 1)
      return;

   if (waiter)
      deps->g2_signal_defer_sb[c] = iters;
   deps->src[c].wait_sb_mask &= ~iters;
   deps->dst[c].wait_subqueue_mask &= ~BITFIELD_BIT(c);
   g2_track_check_compute(cmdbuf);
   cc->pending = true;
   cc->global[0] |= cc->global[1];
   cc->global[1] = false;
   g2_ranges_merge(&cc->w[0], &cc->w[1]);
   g2_ranges_merge(&cc->a[0], &cc->a[1]);
   g2_ranges_merge(&cc->flushed_stores[0], &cc->flushed_stores[1]);
   g2_ranges_clear(&cc->flushed_stores[1]);
   g2_ranges_clear(&cc->w[1]);
   g2_ranges_clear(&cc->a[1]);
   panvk_g2_rec_stat(PANVK_G2_REC_CC_RELAX);
}
#endif

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdPipelineBarrier2)(VkCommandBuffer commandBuffer,
                                    const VkDependencyInfo *pDependencyInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_cs_deps deps = {0};

#if PAN_ARCH == 15
   if (!cmdbuf->state.g2_lazy.in_render)
      panvk_per_arch(g2_pending_clear_barrier)(cmdbuf, pDependencyInfo);
#endif

   if (panvk_g2_diagnostics) {
      const VkDependencyInfo *d = pDependencyInfo;
      char line[768];
      int n = snprintf(line, sizeof(line), "barrier m=%u b=%u i=%u rp=%d",
                       d->memoryBarrierCount, d->bufferMemoryBarrierCount,
                       d->imageMemoryBarrierCount,
                       cmdbuf->state.gfx.render.tiler != 0);
      for (uint32_t i = 0; i < d->memoryBarrierCount && n < 600; i++) {
         const VkMemoryBarrier2 *m = &d->pMemoryBarriers[i];
         n += snprintf(line + n, sizeof(line) - n, " M:%llx>%llx:%llx>%llx",
                       (unsigned long long)m->srcStageMask, (unsigned long long)m->dstStageMask,
                       (unsigned long long)m->srcAccessMask, (unsigned long long)m->dstAccessMask);
      }
      for (uint32_t i = 0; i < d->bufferMemoryBarrierCount && n < 600; i++) {
         const VkBufferMemoryBarrier2 *m = &d->pBufferMemoryBarriers[i];
         n += snprintf(line + n, sizeof(line) - n, " B:%llx>%llx:%llx>%llx",
                       (unsigned long long)m->srcStageMask, (unsigned long long)m->dstStageMask,
                       (unsigned long long)m->srcAccessMask, (unsigned long long)m->dstAccessMask);
      }
      for (uint32_t i = 0; i < d->imageMemoryBarrierCount && n < 600; i++) {
         const VkImageMemoryBarrier2 *m = &d->pImageMemoryBarriers[i];
         n += snprintf(line + n, sizeof(line) - n, " I:%llx>%llx:%llx>%llx:%d>%d:%x",
                       (unsigned long long)m->srcStageMask, (unsigned long long)m->dstStageMask,
                       (unsigned long long)m->srcAccessMask, (unsigned long long)m->dstAccessMask,
                       m->oldLayout, m->newLayout, m->subresourceRange.aspectMask);
      }
      panvk_g2_trace("%s", line);
   }

#if PAN_ARCH == 15
   panvk_per_arch(g2_vt_relay)(cmdbuf, pDependencyInfo);
#endif
   panvk_per_arch(add_cs_deps)(cmdbuf, pDependencyInfo, &deps, false);

#if PAN_ARCH == 15
   g2_vt_waits(cmdbuf, deps.dst[PANVK_SUBQUEUE_VERTEX_TILER].wait_subqueue_mask);
   g2_track_stand_in(&cmdbuf->state.g2_track, &deps);
   g2_inv_defer(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER,
                &deps.src[PANVK_SUBQUEUE_VERTEX_TILER].cache_flush);
   g2_inv_defer(cmdbuf, PANVK_SUBQUEUE_COMPUTE, &deps.src[PANVK_SUBQUEUE_COMPUTE].cache_flush);

   bool g2_covered = panvk_per_arch(g2_vt_track)() & 2;
   /* The fragment subqueue only follows the vertex/tiler one through the tiling of each pass. With
    * that no longer behind the compute work, it has to wait for it itself, or compute -> vertex ->
    * fragment is lost. */
   if (g2_covered && !cmdbuf->state.g2_lazy.in_render &&
       (deps.dst[PANVK_SUBQUEUE_VERTEX_TILER].wait_subqueue_mask &
        BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE)))
      deps.dst[PANVK_SUBQUEUE_FRAGMENT].wait_subqueue_mask |= BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
   const uint32_t g2_all_iters = to_panvk_device(cmdbuf->vk.base.device)->csf.sb.all_iters_mask;
   const bool g2_f_follows =
      (deps.dst[PANVK_SUBQUEUE_FRAGMENT].wait_subqueue_mask & BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE)) &&
      (deps.src[PANVK_SUBQUEUE_FRAGMENT].wait_sb_mask & g2_all_iters) == g2_all_iters;
   /* What an earlier command buffer left pending: for compute work the fragment subqueue waits
    * itself since that barrier (above). */
   bool g2_open_covered = g2_covered;
   if (g2_covered) {
      const uint32_t iters = to_panvk_device(cmdbuf->vk.base.device)->csf.sb.all_iters_mask;

      for (uint32_t k = PANVK_SUBQUEUE_FRAGMENT; k <= PANVK_SUBQUEUE_COMPUTE; k++) {
         const uint32_t wait = deps.dst[k].wait_subqueue_mask;
         const uint32_t other = k == PANVK_SUBQUEUE_FRAGMENT ? PANVK_SUBQUEUE_COMPUTE
                                                             : PANVK_SUBQUEUE_FRAGMENT;

         if (wait & BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER)) {
            const bool self = (deps.src[k].wait_sb_mask & iters) == iters;

            g2_covered &= (wait & BITFIELD_BIT(other)) && self;
            g2_open_covered &=
               (k == PANVK_SUBQUEUE_FRAGMENT || (wait & BITFIELD_BIT(other))) && self;
         }
      }
   }
#endif

   if (deps.needs_fb_barrier)
      panvk_per_arch(cmd_fb_barrier)(cmdbuf);

   uint32_t max_crc_count = pDependencyInfo->imageMemoryBarrierCount;
   STACK_ARRAY(uint64_t, crc_addrs, max_crc_count);

   if (!crc_addrs) {
      vk_command_buffer_set_error(&cmdbuf->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }

   panvk_per_arch(collect_crc_invalidation_deps)(pDependencyInfo, &deps,
                                                 crc_addrs);

#if PAN_ARCH == 15
   /* Before anything below looks at what the fragment subqueue has recorded. */
   if (cmdbuf->state.g2_pm.hold) {
      if (g2_pm_barrier_ok(cmdbuf, pDependencyInfo, &deps))
         cmdbuf->state.g2_pm.barrier_ok = true;
      else
         panvk_per_arch(g2_pm_close)(cmdbuf, PANVK_G2_PM_BARRIER);
   } else if (cmdbuf->state.g2_pm.cont) {
      /* Signals emit the waits left pending, too late to begin the rest of the pass anew. */
      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
         if (i != PANVK_SUBQUEUE_FRAGMENT &&
             (cmdbuf->state.g2_lazy.mask[i] & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT)))
            g2_pm_before_wait(cmdbuf, i);
      }
   }
   if (panvk_per_arch(g2_ird_mode)() & 2)
      g2_ird_relax_barrier(cmdbuf, pDependencyInfo, &deps);
   g2_vt_relax_barrier(cmdbuf, pDependencyInfo, &deps, g2_f_follows);
   g2_cc_relax_barrier(cmdbuf, pDependencyInfo, &deps);
   if (cmdbuf->state.g2_pm.barrier_ok) {
      /* Whoever waits here waits for the held job, and that invalidates them once it is done. */
      cmdbuf->state.g2_pm.others |= deps.g2_defer_others[PANVK_SUBQUEUE_FRAGMENT];
      deps.g2_defer_others[PANVK_SUBQUEUE_FRAGMENT] = MALI_CS_OTHER_FLUSH_MODE_NONE;
   }

   const unsigned skip = debug_get_option_g2_barrier_skip();
   unsigned skip_pairs =
      panvk_g2_live(PANVK_G2_LIVE_SKIP_PAIRS, debug_get_option_g2_barrier_skip_pairs());
   const unsigned skip_ng = debug_get_option_g2_skip_noglobal();
   if ((skip_ng & 1) && !cmdbuf->state.g2_lazy.fs_global_after)
      skip_pairs |= BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER * 3 + PANVK_SUBQUEUE_FRAGMENT);
   if ((skip_ng & 2) && !cmdbuf->state.g2_lazy.cfs_g_after)
      skip_pairs |= BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE * 3 + PANVK_SUBQUEUE_FRAGMENT);
   if ((skip || skip_pairs) && !deps.crc.count &&
       !g2_barrier_touches_host(pDependencyInfo)) {
      struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
         bool self = i == PANVK_SUBQUEUE_FRAGMENT ? (skip & 2) : (skip & 4);

         if (skip & 1)
            deps.dst[i].wait_subqueue_mask = 0;
         for (uint32_t j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
            if (skip_pairs & BITFIELD_BIT(i * 3 + j))
               deps.dst[i].wait_subqueue_mask &= ~BITFIELD_BIT(j);
         }
         if (self)
            deps.src[i].wait_sb_mask &= ~dev->csf.sb.all_iters_mask;
         if (skip & 8)
            deps.src[i].cache_flush = (struct panvk_cache_flush_info){0};
      }

      /* A subqueue someone still waits on has to drain before signalling. */
      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
         u_foreach_bit(j, deps.dst[i].wait_subqueue_mask) {
            if (!((deps.src[j].wait_sb_mask | deps.g2_signal_defer_sb[j]) &
                  dev->csf.sb.all_iters_mask))
               deps.dst[i].wait_subqueue_mask &= ~BITFIELD_BIT(j);
         }
      }
   }
#endif

#if PAN_ARCH == 15
   /* Only plain pipeline barriers defer waits; the CRC path and other callers
    * of emit_barrier record work right after it on cached builders. */
   cmdbuf->state.g2_lazy.allow = !deps.crc.count;
   cmdbuf->state.g2_lazy.vt_signal_covered = g2_covered && !deps.crc.count;
   cmdbuf->state.g2_lazy.vt_open_covered = g2_open_covered && !deps.crc.count;
#endif
   panvk_per_arch(emit_barrier)(cmdbuf, deps);
#if PAN_ARCH == 15
   cmdbuf->state.g2_lazy.vt_signal_covered = cmdbuf->state.g2_lazy.vt_open_covered = false;
   cmdbuf->state.g2_lazy.allow = false;
   cmdbuf->state.g2_pm.barrier_ok = false;
#endif

   STACK_ARRAY_FINISH(crc_addrs);
}

VkResult
panvk_per_arch(cmd_init_poly_heap)(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

   /* The first time poly_heap is used in a primary command buffer, we need to
    * reset the heap bottom position.
    *
    * For secondary command buffers, the heap may already have been
    * initialized in the primary, so we don't want to reset it again. If not,
    * it will be initialized in the primary before executing the secondary. */
   if (cmdbuf->state.uses_poly_heap)
      return VK_SUCCESS;
#if PAN_ARCH == 15
   G2_CUNK_TAG(cmdbuf, 2);
#endif

   VkResult result = panvk_per_arch(device_init_poly_heap)(dev);
   if (result != VK_SUCCESS)
      return result;

   if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY) {
      cmdbuf->state.uses_poly_heap = true;
      return VK_SUCCESS;
   }

   /* Draws of earlier command buffers may still read what is in there, the fragment subqueue
    * among them when it shades varyings. */
   const struct panvk_cs_deps deps = {
      .src[PANVK_SUBQUEUE_VERTEX_TILER].wait_sb_mask = dev->csf.sb.all_iters_mask,
      .src[PANVK_SUBQUEUE_FRAGMENT].wait_sb_mask = dev->csf.sb.all_iters_mask,
      .src[PANVK_SUBQUEUE_COMPUTE].wait_sb_mask = dev->csf.sb.all_iters_mask,
      .dst[PANVK_SUBQUEUE_COMPUTE].wait_subqueue_mask =
         BITFIELD_BIT(PANVK_SUBQUEUE_VERTEX_TILER) | BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT),
   };
   panvk_per_arch(emit_barrier)(cmdbuf, deps);

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   struct cs_index addr = cs_scratch_reg64(b, 0);
   struct cs_index zero = cs_scratch_reg32(b, 2);

   cs_move64_to(b, addr, panvk_priv_mem_dev_addr(dev->poly_heap.state));
   cs_move32_to(b, zero, 0);
   cs_store32(b, zero, addr, offsetof(struct poly_heap, bottom));
   cs_flush_stores(b);

   cmdbuf->state.uses_poly_heap = true;

   return VK_SUCCESS;
}

static struct cs_buffer
alloc_cs_buffer(void *cookie)
{
   struct panvk_cmd_buffer *cmdbuf = cookie;
   const unsigned capacity = 64 * 1024 / sizeof(uint64_t);

   struct pan_ptr ptr = panvk_cmd_alloc_dev_mem(cmdbuf, cs, capacity * 8, 64);

   return (struct cs_buffer){
      .cpu = ptr.cpu,
      .gpu = ptr.gpu,
      .capacity = capacity,
   };
}

static enum cs_reg_perm
cs_reg_perm(struct cs_builder *b, unsigned reg)
{
   struct panvk_cs_state *cs_state =
      container_of(b, struct panvk_cs_state, builder);
   struct panvk_cs_reg_upd_context *upd_ctx;

   for (upd_ctx = cs_state->reg_access.upd_ctx_stack; upd_ctx;
        upd_ctx = upd_ctx->next) {
      if (upd_ctx->reg_perm(b, reg) == CS_REG_RW)
         return CS_REG_RW;
   }

   return cs_state->reg_access.base_perm(b, reg);
}

static void
init_cs_builders(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(cmdbuf->vk.base.device->physical);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const reg_perm_cb_t base_reg_perms[PANVK_SUBQUEUE_COUNT] = {
      [PANVK_SUBQUEUE_VERTEX_TILER] = panvk_cs_vt_reg_perm,
      [PANVK_SUBQUEUE_FRAGMENT] = panvk_cs_frag_reg_perm,
      [PANVK_SUBQUEUE_COMPUTE] = panvk_cs_compute_reg_perm,
   };

   const struct drm_panthor_csif_info *csif_info =
      panthor_kmod_get_csif_props(dev->kmod.dev);

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++) {
      struct cs_builder *b = &cmdbuf->state.cs[i].builder;
      /* Lazy allocation of the root CS. */
      struct cs_buffer root_cs = {0};

      struct cs_builder_conf conf = {
         .nr_registers = csif_info->cs_reg_count,
         .nr_kernel_registers = MAX2(csif_info->unpreserved_cs_reg_count, 4),
         .compute_ep_limit =
            PAN_ARCH >= 12 ? phys_dev->kmod.dev->props.max_tasks_per_core : 0,
         .alloc_buffer = alloc_cs_buffer,
         .cookie = cmdbuf,
         .ls_sb_slot = SB_ID(LS),
      };
#if PAN_ARCH == 15
      conf.idvs_stage = debug_get_option_g2_idvs_stage();
#endif

      if (PANVK_DEBUG(CS)) {
         cmdbuf->state.cs[i].reg_access.upd_ctx_stack = NULL;
         cmdbuf->state.cs[i].reg_access.base_perm = base_reg_perms[i];
         conf.reg_perm = cs_reg_perm;
      }

      cs_builder_init(b, &conf, root_cs);

      if (PANVK_DEBUG(TRACE)) {
         cmdbuf->state.cs[i].tracing = (struct cs_tracing_ctx){
            .enabled = true,
            .ctx_reg = cs_subqueue_ctx_reg(b),
            .tracebuf_addr_offset =
               offsetof(struct panvk_cs_subqueue_context, debug.tracebuf.cs),
         };
      }
   }
}

#if PAN_ARCH == 15
static void
g2_queue_reset_stat(int mode, bool release, int64_t ns)
{
   static thread_local struct {
      int mode;
      unsigned count[2];
      int64_t ns[2];
   } stat;

   if (stat.mode != mode) {
      memset(&stat, 0, sizeof(stat));
      stat.mode = mode;
   }
   stat.count[release]++;
   stat.ns[release] += ns;
   if (stat.count[0] + stat.count[1] == 512) {
      mesa_log(MESA_LOG_INFO, "PanVKQueue",
               "queue reset mode=%d plain=%u/%" PRId64 " release=%u/%" PRId64,
               mode, stat.count[0], stat.ns[0], stat.count[1], stat.ns[1]);
      memset(&stat, 0, sizeof(stat));
   }
}
#endif

static void
panvk_reset_cmdbuf(struct vk_command_buffer *vk_cmdbuf,
                   VkCommandBufferResetFlags flags)
{
   struct panvk_cmd_buffer *cmdbuf =
      container_of(vk_cmdbuf, struct panvk_cmd_buffer, vk);
   struct panvk_cmd_pool *pool =
      container_of(vk_cmdbuf->pool, struct panvk_cmd_pool, vk);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

#if PAN_ARCH == 15
   const int mode = panvk_g2_live(PANVK_G2_LIVE_QUEUE_REUSE,
                                  dev->g2_queue_reuse);
   const bool reuse = flags == 0 && (mode == 1 || mode == 3);
   const bool measure = (mode == 2 || mode == 3) && vk_cmdbuf->cmd_queue.ctx &&
                        !vk_cmd_queue_is_empty(&vk_cmdbuf->cmd_queue);
   const int64_t start = measure ? os_time_get_nano() : 0;
   vk_command_buffer_reset_with_queue_reuse(vk_cmdbuf, reuse);
   if (measure)
      g2_queue_reset_stat(mode, flags & VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT,
                          os_time_get_nano() - start);
#else
   vk_command_buffer_reset(vk_cmdbuf);
#endif

   panvk_pool_reset(&cmdbuf->cs_pool);
   panvk_pool_reset(&cmdbuf->desc_pool);
   panvk_pool_reset(&cmdbuf->tls_pool);
   panvk_priv_bo_unref(cmdbuf->tls_bo);
   cmdbuf->tls_bo = NULL;
   cmdbuf->wls.count = 0;
   cmdbuf->wls.shared_busy = 0;
   cmdbuf->wls.active_bytes = 0;
   simple_mtx_lock(&pool->push_sets_lock);
   list_splicetail(&cmdbuf->push_sets, &pool->push_sets);
   simple_mtx_unlock(&pool->push_sets_lock);
   list_inithead(&cmdbuf->push_sets);

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->utrace.uts); i++) {
      struct u_trace *ut = &cmdbuf->utrace.uts[i];
      u_trace_fini(ut);
      u_trace_init(ut, &dev->utrace.utctx);
   }

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++)
      cs_builder_fini(&cmdbuf->state.cs[i].builder);

   memset(&cmdbuf->state, 0, sizeof(cmdbuf->state));
   init_cs_builders(cmdbuf);
}

static void
panvk_destroy_cmdbuf(struct vk_command_buffer *vk_cmdbuf)
{
   struct panvk_cmd_buffer *cmdbuf =
      container_of(vk_cmdbuf, struct panvk_cmd_buffer, vk);
   struct panvk_cmd_pool *pool =
      container_of(vk_cmdbuf->pool, struct panvk_cmd_pool, vk);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->utrace.uts); i++)
      u_trace_fini(&cmdbuf->utrace.uts[i]);

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->state.cs); i++)
      cs_builder_fini(&cmdbuf->state.cs[i].builder);

   panvk_pool_cleanup(&cmdbuf->cs_pool);
   panvk_pool_cleanup(&cmdbuf->desc_pool);
   panvk_pool_cleanup(&cmdbuf->tls_pool);
   panvk_priv_bo_unref(cmdbuf->tls_bo);
   simple_mtx_lock(&pool->push_sets_lock);
   list_splicetail(&cmdbuf->push_sets, &pool->push_sets);
   simple_mtx_unlock(&pool->push_sets_lock);
   vk_command_buffer_finish(&cmdbuf->vk);
   vk_free(&dev->vk.alloc, cmdbuf);
}

static VkResult
panvk_create_cmdbuf(struct vk_command_pool *vk_pool, VkCommandBufferLevel level,
                    struct vk_command_buffer **cmdbuf_out)
{
   struct panvk_device *device =
      container_of(vk_pool->base.device, struct panvk_device, vk);
   struct panvk_cmd_pool *pool =
      container_of(vk_pool, struct panvk_cmd_pool, vk);
   struct panvk_cmd_buffer *cmdbuf;

   cmdbuf = vk_zalloc(&device->vk.alloc, sizeof(*cmdbuf), 8,
                      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!cmdbuf)
      return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   VkResult result = vk_command_buffer_init_with_params(
      &cmdbuf->vk, &(struct vk_command_buffer_init_params){
                      .pool = &pool->vk,
                      .ops = &panvk_per_arch(cmd_buffer_ops),
                      .level = level,
                      .needs_cmd_queue = level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&
                                         panvk_g2_rec_enabled(device),
                   });
   if (result != VK_SUCCESS) {
      vk_free(&device->vk.alloc, cmdbuf);
      return result;
   }

   list_inithead(&cmdbuf->push_sets);
   cmdbuf->vk.dynamic_graphics_state.vi = &cmdbuf->state.gfx.dynamic.vi;
   cmdbuf->vk.dynamic_graphics_state.ms.sample_locations =
      &cmdbuf->state.gfx.dynamic.sl;

   struct panvk_pool_properties cs_pool_props = {
      .create_flags =
         panvk_device_adjust_bo_flags(device, PAN_KMOD_BO_FLAG_WB_MMAP),
      .slab_size = 64 * 1024,
      .label = "Command buffer CS pool",
      .use = PANVK_G2_LEDGER_CMD_CS,
      .prealloc = false,
      .owns_bos = true,
      .needs_locking = false,
   };
   panvk_pool_init(&cmdbuf->cs_pool, device, &pool->cs_bo_pool, NULL, &cs_pool_props);

   struct panvk_pool_properties desc_pool_props = {
      .create_flags =
         panvk_device_adjust_bo_flags(device, PAN_KMOD_BO_FLAG_WB_MMAP),
      .slab_size = 64 * 1024,
      .label = "Command buffer descriptor pool",
      .use = PANVK_G2_LEDGER_CMD_DESC,
      .prealloc = false,
      .owns_bos = true,
      .needs_locking = false,
   };
   panvk_pool_init(&cmdbuf->desc_pool, device, &pool->desc_bo_pool, NULL,
                   &desc_pool_props);

   struct panvk_pool_properties tls_pool_props = {
      .create_flags =
         panvk_device_adjust_bo_flags(device, PAN_KMOD_BO_FLAG_NO_MMAP),
      .slab_size = 64 * 1024,
      .label = "TLS pool",
      .use = PANVK_G2_LEDGER_CMD_TLS,
      .prealloc = false,
      .owns_bos = true,
      .needs_locking = false,
   };
   panvk_pool_init(&cmdbuf->tls_pool, device, &pool->tls_bo_pool, &pool->tls_big_bo_pool,
                   &tls_pool_props);

   for (uint32_t i = 0; i < ARRAY_SIZE(cmdbuf->utrace.uts); i++)
      u_trace_init(&cmdbuf->utrace.uts[i], &device->utrace.utctx);

   init_cs_builders(cmdbuf);
   *cmdbuf_out = &cmdbuf->vk;
   return VK_SUCCESS;
}

const struct vk_command_buffer_ops panvk_per_arch(cmd_buffer_ops) = {
   .create = panvk_create_cmdbuf,
   .reset = panvk_reset_cmdbuf,
   .destroy = panvk_destroy_cmdbuf,
};

VKAPI_ATTR VkResult VKAPI_CALL
panvk_per_arch(BeginCommandBuffer)(VkCommandBuffer commandBuffer,
                                   const VkCommandBufferBeginInfo *pBeginInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   vk_command_buffer_begin(&cmdbuf->vk, pBeginInfo);
   cmdbuf->flags = pBeginInfo->flags;
#if PAN_ARCH == 15
   /* Barriers also cover fragment work of earlier command buffers, which
    * may have stored to memory. */
   cmdbuf->state.g2_lazy.fs_storage_after = true;
   cmdbuf->state.g2_lazy.fs_global_after = true;
   cmdbuf->state.g2_lazy.cfs_w_after = cmdbuf->state.g2_lazy.cfs_g_after = true;
   cmdbuf->state.g2_ird.need_drain = true;
   const bool g2_carry =
      (panvk_per_arch(g2_vt_track)() & (2 | 64)) == (2 | 64) && debug_get_option_g2_barrier_sb() &&
      cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&
      pan_kmod_kbase_is_csf(to_panvk_device(cmdbuf->vk.base.device)->kmod.dev);
   const bool g2_sec =
      (debug_get_option_g2_sec_track() & 1) &&
      (panvk_per_arch(g2_vt_track)() & (2 | 64)) == (2 | 64) && debug_get_option_g2_barrier_sb() &&
      cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY &&
      (cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) &&
      pan_kmod_kbase_is_csf(to_panvk_device(cmdbuf->vk.base.device)->kmod.dev);
   if (!(panvk_per_arch(g2_vt_track)() & 4) && !g2_carry && !g2_sec) {
      g2_track_unknown(&cmdbuf->state.g2_track, PANVK_SUBQUEUE_FRAGMENT);
      g2_track_unknown(&cmdbuf->state.g2_track, PANVK_SUBQUEUE_COMPUTE);
   }
   /* Bit 11: barriers make the compute subqueue wait for fragment work of earlier command buffers
    * too, whatever bit 6 does for the vertex/tiler subqueue. */
   cmdbuf->state.g2_track.cw[1].all = cmdbuf->state.g2_track.ca[1].all =
      !(panvk_per_arch(g2_vt_track)() & 4) && !g2_sec;
   cmdbuf->state.g2_track.vt_wrote = !g2_sec;
   cmdbuf->state.g2_track.vt_open = true;
   cmdbuf->state.g2_track.vr[1].all = !g2_sec;
   cmdbuf->state.g2_track.sec = g2_sec;
   /* All of it is in a render pass of the primary. */
   cmdbuf->state.g2_lazy.in_render = g2_sec;
   g2_cc_unknown(cmdbuf);
   /* Earlier command buffers may have left it to this one. */
   cmdbuf->state.g2_inv_owed = g2_inv_lazy_mask();
   cmdbuf->state.g2_idvs_early = g2_early_begin(to_panvk_device(cmdbuf->vk.base.device));
   const unsigned idvs_mode = panvk_per_arch(g2_idvs_early)();
   cmdbuf->state.g2_idvs_early_hw =
      idvs_mode == 0 ? panvk_g2_live(PANVK_G2_LIVE_IDVS_EARLY, 0) == 1
                     : cmdbuf->state.g2_idvs_early && !(idvs_mode & 4);
   cmdbuf->state.g2_small_tile = panvk_per_arch(g2_small_tile)();
   cmdbuf->g2_view_cache.memo =
      panvk_g2_rec_opt() & PANVK_G2_REC_OPT_VIEW_MEMO
         ? to_panvk_device(cmdbuf->vk.base.device)->g2_views.memo : NULL;
   cmdbuf->state.g2_fs_warp_level = panvk_per_arch(g2_fs_warp_level)();
#endif

   if (PANVK_DEBUG(FORCE_SIMULTANEOUS)) {
      cmdbuf->flags |= VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
      cmdbuf->flags &= ~VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
   }

   panvk_per_arch(cmd_inherit_render_state)(cmdbuf, pBeginInfo);

   if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY) {
      const VkCommandBufferInheritanceConditionalRenderingInfoEXT *cond_info =
         vk_find_struct_const(
            pBeginInfo->pInheritanceInfo->pNext,
            COMMAND_BUFFER_INHERITANCE_CONDITIONAL_RENDERING_INFO_EXT);

      if (cond_info && cond_info->conditionalRenderingEnable)
         cmdbuf->state.cond_render.inherited = true;
   }

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      panvk_per_arch(panvk_instr_begin_work)(i, cmdbuf,
                                             PANVK_INSTR_WORK_TYPE_CMDBUF);

#if PAN_ARCH == 15
   /* What begins the command buffer is not work of the compute subqueue. */
   cmdbuf->state.g2_track.compute_pos = panvk_per_arch(g2_compute_pos)(cmdbuf);
   cmdbuf->state.g2_track.carry = g2_carry;
   cmdbuf->state.g2_track.open =
      g2_carry || g2_sec
         ? BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT) | BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE) : 0;
#endif

   return VK_SUCCESS;
}

static void
panvk_cmd_invalidate_state(struct panvk_cmd_buffer *cmdbuf)
{
   /* From the Vulkan 1.3.275 spec:
    *
    *    "...There is one exception to this rule - if the primary command
    *    buffer is inside a render pass instance, then the render pass and
    *    subpass state is not disturbed by executing secondary command
    *    buffers."
    *
    * We need to reset everything EXCEPT the render pass state.
    */
   struct panvk_rendering_state render_save = cmdbuf->state.gfx.render;
   memset(&cmdbuf->state.gfx, 0, sizeof(cmdbuf->state.gfx));
   cmdbuf->state.gfx.render = render_save;

   vk_dynamic_graphics_state_dirty_all(&cmdbuf->vk.dynamic_graphics_state);
   gfx_state_set_all_dirty(cmdbuf);

   /* The registers of the compute subqueue have what the last dispatch of the secondary needed,
    * even if the same pipeline and sets are bound again. */
   compute_state_set_dirty(cmdbuf, CS);
   compute_state_set_dirty(cmdbuf, DESC_STATE);
   compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);
#if PAN_ARCH == 15
   cmdbuf->state.g2_grid.valid = false;
#endif
}

#if PAN_ARCH == 15
/* PANVK_G2_SEC_TRACK: whether waits of the primary may stay pending across these secondaries.
 * Emits the one of the vertex/tiler subqueue if one of them needs it. *compute: some use the
 * compute subqueue. */
static bool
g2_sec_execute(struct panvk_cmd_buffer *primary, uint32_t count, const VkCommandBuffer *cmds,
               bool *compute)
{
   struct panvk_device *dev = to_panvk_device(primary->vk.base.device);
   struct g2_track *t = &primary->state.g2_track;
   __typeof__(primary->state.g2_lazy) *lazy = &primary->state.g2_lazy;
   const uint32_t vt = PANVK_SUBQUEUE_VERTEX_TILER;
   const unsigned opts = panvk_per_arch(g2_vt_track)();
   const int64_t mode = panvk_g2_live(PANVK_G2_LIVE_SEC_TRACK, debug_get_option_g2_sec_track());
   uint32_t need = 0;

   *compute = true;
   if (!(mode & 1) || !lazy->in_render)
      return false;
   bool no_compute = true;
   for (uint32_t i = 0; i < count; i++) {
      VK_FROM_HANDLE(panvk_cmd_buffer, secondary, cmds[i]);

      if (!secondary->state.g2_track.sec_ok) {
         panvk_g2_trace("sectrack no early=%#x compute=%d",
                        secondary->state.g2_track.early_all,
                        !secondary->state.g2_track.sec_no_compute);
         return false;
      }
      no_compute &= secondary->state.g2_track.sec_no_compute;
   }
   *compute = !no_compute;

   const uint32_t n_x = (t->pend | lazy->mask[vt]) ? PANVK_SUBQUEUE_COUNT : 0;
   for (uint32_t i = 0; i < count * n_x && need != ~0u; i++) {
      VK_FROM_HANDLE(panvk_cmd_buffer, secondary, cmds[i / n_x]);
      const uint32_t x = i % n_x;
      const enum panvk_g2_track_why why =
         g2_track_sec_needs(dev, t, &secondary->state.g2_track, x, opts);

      if (panvk_g2_diagnostics && (why != PANVK_G2_TRACK_NONE || x == n_x - 1))
         panvk_g2_trace("sectrack why=%d x=%u pend=%#x frag=%d/%d comp=%d/%d reads=%d/%d", why, x,
                        t->pend, t->w[1][0].all, t->w[0][0].count + t->w[1][0].count,
                        t->w[2][0].all, t->w[2][0].count, secondary->state.g2_track.early_r.all,
                        secondary->state.g2_track.early_r.count);
      panvk_g2_rec_stat(why == PANVK_G2_TRACK_NONE ? PANVK_G2_REC_TRACK_PASS
                        : (x == PANVK_SUBQUEUE_COMPUTE ? PANVK_G2_REC_TRACK_C
                                                       : PANVK_G2_REC_TRACK_F) + why);
      if (why != PANVK_G2_TRACK_NONE && !(mode & 4))
         need |= x == PANVK_SUBQUEUE_COMPUTE ? BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE) : ~0u;
   }
   if (need) {
      /* As for a draw: when only what dispatches wrote is in the way, the wait on the fragment
       * subqueue stays pending. */
      if (need == BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE) && (opts & 2048) && !t->c_through) {
         g2_track_settle_some(t, need);
         panvk_g2_rec_stat(PANVK_G2_REC_CF_VT_COMPUTE);
      } else {
         need = ~0u;
         g2_track_settle(t);
      }
      /* Vertex shaders may sample what the fragment work wrote. */
      lazy->keep_clean = true;
      panvk_per_arch(g2_flush_lazy_waits_ex)(primary, vt, ~need, PANVK_G2_LAZY_SITE_DRAW);
      lazy->keep_clean = false;
   }
   if (t->open) {
      for (uint32_t i = 0; i < count; i++) {
         VK_FROM_HANDLE(panvk_cmd_buffer, secondary, cmds[i]);
         g2_track_sec_early(t, &secondary->state.g2_track, opts);
      }
   }
   return true;
}
#endif

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdExecuteCommands)(VkCommandBuffer commandBuffer,
                                   uint32_t commandBufferCount,
                                   const VkCommandBuffer *pCommandBuffers)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, primary, commandBuffer);

   if (commandBufferCount == 0)
      return;

#if PAN_ARCH == 15
   primary->state.g2_write_gen++;
   g2_merge_note(primary, PANVK_G2_MERGE_OTHER);
   g2_pm_break(primary, PANVK_G2_PM_CMD);
   if (primary->state.g2_pm.cont)
      panvk_per_arch(g2_pm_split)(primary, PANVK_G2_PM_CMD, true);
   primary->state.g2_pm.known = false;
   if (!primary->state.g2_lazy.in_render) {
      panvk_per_arch(g2_flush_pending_clear)(primary);
      /* They may copy the results. */
      panvk_per_arch(g2_oq_settle)(primary, false);
   }
#endif

#if PAN_ARCH == 15
   if (!primary->state.g2_lazy.in_render)
      panvk_per_arch(g2_vt_relay_settle)(primary);
#endif
   primary->state.g2_vt_synced = 0;
   primary->state.gfx.render.g2_zs_dirty = primary->state.gfx.render.g2_zs_read = true;
   primary->state.gfx.render.g2_zs_used = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   primary->state.gfx.render.g2_rt_dirty = primary->state.gfx.render.g2_rt_read = 0xff;

#if PAN_ARCH == 15
   bool g2_compute, g2_compute_known = true;
   const bool g2_sec =
      g2_sec_execute(primary, commandBufferCount, pCommandBuffers, &g2_compute);
   const bool g2_sec_lists =
      g2_sec && (debug_get_option_g2_sec_track() & 2);

   /* Secondaries don't know about waits the primary deferred. */
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      if (g2_sec && (i == PANVK_SUBQUEUE_VERTEX_TILER ||
                     (i == PANVK_SUBQUEUE_COMPUTE && !g2_compute)))
         continue;
      panvk_per_arch(g2_flush_lazy_waits)(primary, i);
   }
   if (g2_compute)
      panvk_per_arch(g2_cc_settle)(primary);
   for (uint32_t i = 0; i < commandBufferCount; i++) {
      VK_FROM_HANDLE(panvk_cmd_buffer, secondary, pCommandBuffers[i]);
      const struct g2_track *st = &secondary->state.g2_track;

      g2_compute_known &= g2_ranges_empty(&st->w[PANVK_SUBQUEUE_COMPUTE][1]) &&
                          g2_ranges_empty(&st->a[PANVK_SUBQUEUE_COMPUTE][1]);
   }
   g2_compute_known &= g2_sec;
   if (g2_compute && g2_compute_known)
      panvk_per_arch(g2_track_own_compute)(primary, true);

   /* Nor about fragment self-waits barriers left to IRD. */
   if (primary->state.g2_ird.owed) {
      struct panvk_device *dev = to_panvk_device(primary->vk.base.device);

      cs_wait_slots(panvk_get_cs_builder(primary, PANVK_SUBQUEUE_FRAGMENT),
                    dev->csf.sb.all_iters_mask);
      primary->state.g2_ird.owed = false;
      primary->state.g2_ird.set_any = false;
      primary->state.g2_ird.crc_any = false;
      primary->state.g2_ird.crc_n = 0;
   }
   if (!g2_sec_lists) {
      primary->state.g2_track.vt_wrote = true;
      primary->state.g2_track.vr[1].all = true;
   }
   primary->state.g2_track.vt_open = true;
   primary->state.g2_track.vt_new = true;
   primary->state.g2_inv_owed = g2_inv_lazy_mask();
   /* Nor is it known what they do ahead of waits left to the submission. */
   if (primary->state.g2_track.open && !g2_sec)
      primary->state.g2_track.early_all |= G2_EARLY_SECONDARY;
#endif

   /* This signals, so before the sync points are written out. */
   for (uint32_t i = 0; i < commandBufferCount; i++) {
      VK_FROM_HANDLE(panvk_cmd_buffer, secondary, pCommandBuffers[i]);

      if (secondary->state.uses_poly_heap) {
         VkResult result = panvk_per_arch(cmd_init_poly_heap)(primary);
         if (result != VK_SUCCESS) {
            vk_command_buffer_set_error(&primary->vk, result);
            return;
         }
      }
   }

   /* Write out any pending seqno changes to registers before calling
    * secondary command buffers. */
#if PAN_ARCH == 15
   /* Unless they use none. */
   if (!g2_sec)
#endif
      flush_sync_points(primary);

   for (uint32_t i = 0; i < commandBufferCount; i++) {
      VK_FROM_HANDLE(panvk_cmd_buffer, secondary, pCommandBuffers[i]);

      /* make sure the CS context is setup properly
       * to inherit the primary command buffer state
       */
      primary->state.tls.info.tls.size =
         MAX2(primary->state.tls.info.tls.size,
              secondary->state.tls.info.tls.size);
      primary->state.contains_timestamp_queries |=
         secondary->state.contains_timestamp_queries;
      primary->state.deferred_timestamps |=
         secondary->state.deferred_timestamps;
      panvk_per_arch(cmd_prepare_exec_cmd_for_draws)(primary, secondary);

      /* Write the conditional rendering flag into the subqueue context
       * for inherited secondaries. The secondary's draws load from this
       * field and skip when it is zero.
       */
      if (secondary->state.cond_render.inherited) {
         for (uint32_t j = 0; j < ARRAY_SIZE(primary->state.cs); j++) {
            struct cs_builder *sec_b = panvk_get_cs_builder(secondary, j);
            if (cs_is_empty(sec_b))
               continue;

            struct cs_builder *prim_b = panvk_get_cs_builder(primary, j);
            struct cs_index flag_val = cs_scratch_reg32(prim_b, 0);

            /* When the caller itself inherited, the flag is already
             * in the subqueue context from our caller.
             */
            if (primary->state.cond_render.inherited)
               continue;

            if (primary->state.cond_render.enabled) {
               /* Primary has direct conditional rendering, evaluate
                * the predicate and normalize to a 0/non-zero flag.
                */
               struct cs_index pred_addr = cs_scratch_reg64(prim_b, 2);

               cs_move64_to(prim_b, pred_addr,
                            primary->state.cond_render.addr);
               cs_load32_to(prim_b, flag_val, pred_addr, 0);

               if (primary->state.cond_render.exec_cond ==
                   MALI_CS_CONDITION_EQUAL) {
                  /* Inverted: render when pred == 0, so flip. */
                  cs_if(prim_b, MALI_CS_CONDITION_NEQUAL, flag_val)
                     cs_move32_to(prim_b, flag_val, 0);
                  cs_else(prim_b)
                     cs_move32_to(prim_b, flag_val, 1);
               }
            } else {
               /* No conditional rendering active, always render. */
               cs_move32_to(prim_b, flag_val, 1);
            }

            cs_store32(prim_b, flag_val, cs_subqueue_ctx_reg(prim_b),
                       offsetof(struct panvk_cs_subqueue_context,
                                cond_render_flag));
            cs_flush_stores(prim_b);
         }
      }

      for (uint32_t j = 0; j < ARRAY_SIZE(primary->state.cs); j++) {
         struct cs_builder *sec_b = panvk_get_cs_builder(secondary, j);
         assert(cs_is_valid(sec_b));
#if PAN_ARCH == 15
         /* All there is on it is the end of the command buffer. */
         if (g2_sec && !g2_compute && j == PANVK_SUBQUEUE_COMPUTE)
            continue;
#endif
         if (!cs_is_empty(sec_b)) {
            struct cs_builder *prim_b = panvk_get_cs_builder(primary, j);
            struct cs_index addr = cs_scratch_reg64(prim_b, 0);
            struct cs_index size = cs_scratch_reg32(prim_b, 2);
            cs_move64_to(prim_b, addr, cs_root_chunk_gpu_addr(sec_b));
            cs_move32_to(prim_b, size, cs_root_chunk_size(sec_b));
            cs_call(prim_b, addr, size);
            prim_b->req_resource_mask |= sec_b->req_resource_mask;

            struct u_trace *prim_ut = &primary->utrace.uts[j];
            struct u_trace *sec_ut = &secondary->utrace.uts[j];
            u_trace_clone_append(u_trace_begin_iterator(sec_ut),
                                 u_trace_end_iterator(sec_ut), prim_ut, prim_b,
                                 panvk_per_arch(utrace_copy_buffer));
         }
      }

      /* We need to propagate the suspending state of the secondary command
       * buffer if we want to avoid poisoning the reg file when the secondary
       * command buffer suspended the render pass. */
      primary->state.gfx.render.suspended =
         secondary->state.gfx.render.suspended;

      /* Inherit the occlusion query state so that if the secondary contains
       * begin/end, but the renderpass ends in the primary, the primary can
       * correctly detect that an oq has ended in EndRendering. */
      primary->state.gfx.render.oq = secondary->state.gfx.render.oq;

      /* If the render context we passed to the secondary command buffer got
       * invalidated, reset the FB/tiler descs and treat things as if we
       * suspended the render pass, since those descriptors have been
       * re-emitted by the secondary command buffer already. */
      if (secondary->state.gfx.render.invalidate_inherited_ctx) {
         memset(&primary->state.gfx.render.fbds, 0,
                sizeof(primary->state.gfx.render.fbds));
         primary->state.gfx.render.tiler = 0;
         primary->state.gfx.render.flags |= VK_RENDERING_RESUMING_BIT;
      }
   }

   /* From the Vulkan 1.3.275 spec:
    *
    *    "When secondary command buffer(s) are recorded to execute on a
    *    primary command buffer, the secondary command buffer inherits no
    *    state from the primary command buffer, and all state of the primary
    *    command buffer is undefined after an execute secondary command buffer
    *    command is recorded. There is one exception to this rule - if the
    *    primary command buffer is inside a render pass instance, then the
    *    render pass and subpass state is not disturbed by executing secondary
    *    command buffers. For state dependent commands (such as draws and
    *    dispatches), any state consumed by those commands must not be
    *    undefined."
    *
    * Therefore, it's the client's job to reset all the state in the primary
    * after the secondary executes.  However, if we're doing any internal
    * dirty tracking, we may miss the fact that a secondary has messed with
    * GPU state if we don't invalidate all our internal tracking.
    */
   panvk_cmd_invalidate_state(primary);
#if PAN_ARCH == 15
   primary->state.g2_lazy.fs_storage_after = true;
   primary->state.g2_lazy.fs_global_after = true;
   primary->state.g2_lazy.cfs_w_after = primary->state.g2_lazy.cfs_g_after = true;
   primary->state.g2_ird.need_drain = true;
   if (g2_sec) {
      for (uint32_t i = 0; i < commandBufferCount; i++) {
         VK_FROM_HANDLE(panvk_cmd_buffer, secondary, pCommandBuffers[i]);

         g2_track_sec_merge(&primary->state.g2_track, &secondary->state.g2_track, g2_sec_lists);
         primary->state.g2_track.vt_wrote |= secondary->state.g2_track.vt_wrote;
      }
   } else {
      g2_track_unknown(&primary->state.g2_track, PANVK_SUBQUEUE_FRAGMENT);
   }
   if (g2_compute && g2_compute_known) {
      panvk_per_arch(g2_track_own_compute)(primary, false);
   } else if (g2_compute) {
      primary->state.g2_lazy.cs_wbuf = true;
      g2_track_unknown(&primary->state.g2_track, PANVK_SUBQUEUE_COMPUTE);
      g2_cc_unknown(primary);
   }
#endif
}

static bool
image_barrier_invalidates_crc(const VkImageMemoryBarrier2 *barrier,
                              const struct panvk_image *image)
{
   if (barrier->oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED)
      return true;

   const bool external_acquire =
      barrier->srcQueueFamilyIndex != barrier->dstQueueFamilyIndex &&
      (barrier->srcQueueFamilyIndex == VK_QUEUE_FAMILY_EXTERNAL ||
       barrier->srcQueueFamilyIndex == VK_QUEUE_FAMILY_FOREIGN_EXT);

   if (!external_acquire)
      return false;

   if (image->crc_safe_external)
      return false;

   const VkExternalMemoryAcquireUnmodifiedEXT *unmodified =
      vk_find_struct_const(barrier->pNext,
                           EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXT);

   return !unmodified || !unmodified->acquireUnmodifiedMemory;
}

static uint64_t
panvk_per_arch(image_barrier_crc_header_addr)(
   const VkImageMemoryBarrier2 *barrier)
{
   const VkImageSubresourceRange *range = &barrier->subresourceRange;
   if (range->baseMipLevel != 0)
      return 0;

   if (!(range->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT))
      return 0;

   VK_FROM_HANDLE(panvk_image, image, barrier->image);

   if (!image_barrier_invalidates_crc(barrier, image))
      return 0;

   return panvk_image_plane_crc_header_addr(image);
}

void
panvk_per_arch(collect_crc_invalidation_deps)(const VkDependencyInfo *info,
                                              struct panvk_cs_deps *deps,
                                              uint64_t *crc_addrs)
{
   assert(!deps->crc.addrs);
   assert(!deps->crc.count);

   deps->crc.addrs = crc_addrs;

   for (uint32_t i = 0; i < info->imageMemoryBarrierCount; i++) {
      const VkImageMemoryBarrier2 *barrier = &info->pImageMemoryBarriers[i];
      uint64_t addr = panvk_per_arch(image_barrier_crc_header_addr)(barrier);

      if (!addr)
         continue;

      bool duplicate = false;
      for (uint32_t j = 0; j < deps->crc.count; j++) {
         duplicate |= crc_addrs[j] == addr;
      }

      if (!duplicate) {
         crc_addrs[deps->crc.count++] = addr;
      }

      struct panvk_sync_scope src = {
         barrier->srcStageMask,
         barrier->srcAccessMask,
      };
      struct panvk_sync_scope dst = {
         barrier->dstStageMask,
         barrier->dstAccessMask,
      };

      normalize_dependency(&src, &dst, barrier->srcQueueFamilyIndex,
                           barrier->dstQueueFamilyIndex);

      deps->crc.src_subqueue_mask |=
         vk_stages_to_subqueue_mask(src.stages, SYNC_SCOPE_FIRST);
      deps->crc.dst_subqueue_mask |=
         vk_stages_to_subqueue_mask(dst.stages, SYNC_SCOPE_SECOND);
   }
}

void
panvk_per_arch(cmd_invalidate_crc)(struct cs_builder *b,
                                   uint64_t crc_header_addr)
{
   if (!crc_header_addr)
      return;

#if PAN_ARCH == 10
   struct cs_index addr = cs_scratch_reg64(b, 0);
   struct cs_index valid = cs_scratch_reg32(b, 2);

   cs_move64_to(b, addr, crc_header_addr);
   cs_move32_to(b, valid, 0);

   cs_store32(b, valid, addr, PAN_CRC_VALID_OFFSET);
#elif PAN_ARCH >= 11
   struct cs_index addr = cs_scratch_reg64(b, 0);
   struct cs_index init = cs_scratch_reg32(b, 2);
   struct cs_index mask = cs_scratch_reg32(b, 3);

   cs_move64_to(b, addr, crc_header_addr);
   cs_load32_to(b, init, addr, PAN_CRC_INIT_OFFSET);

   cs_add_imm32(b, init, init, 1);

   cs_move32_to(b, mask, PAN_CRC_INIT_MASK);
   cs_and32(b, init, init, mask);

   cs_store32(b, init, addr, PAN_CRC_INIT_OFFSET);
#endif

   cs_flush_stores(b);
}
