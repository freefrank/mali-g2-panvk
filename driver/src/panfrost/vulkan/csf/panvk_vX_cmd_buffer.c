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

#include "pan_desc.h"
#include "pan_encoder.h"
#include "pan_props.h"
#include "pan_samples.h"

#include "util/bitscan.h"
#include "poly/geometry.h"
#include "vk_descriptor_update_template.h"
#include "vk_format.h"
#include "vk_synchronization.h"
#include "compiler/pan_compiler.h"

static void
emit_tls(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   unsigned core_id_range = pan_query_core_id_range(&phys_dev->kmod.dev->props);

   if (cmdbuf->state.tls.info.tls.size) {
      unsigned thread_tls_alloc =
         pan_query_thread_tls_alloc(&phys_dev->kmod.dev->props);
      unsigned size = pan_get_total_stack_size(cmdbuf->state.tls.info.tls.size,
                                               thread_tls_alloc, core_id_range);
      unsigned shift = pan_get_stack_shift(cmdbuf->state.tls.info.tls.size);
      uint64_t gpu = 0;

      /* One block per stack shift for the whole device (panvk_device::wls).
       * Per command buffer, a game recording many command buffers that spill
       * kept 54 MiB in each. */
      if (shift < ARRAY_SIZE(dev->wls.tls)) {
         simple_mtx_lock(&dev->wls.lock);
         if (!dev->wls.tls[shift]) {
            struct panvk_priv_bo *bo;
            if (panvk_priv_bo_create(
                   dev, size,
                   panvk_device_adjust_bo_flags(dev, PAN_KMOD_BO_FLAG_NO_MMAP),
                   VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &bo) == VK_SUCCESS)
               dev->wls.tls[shift] = bo;
         }
         if (dev->wls.tls[shift])
            gpu = dev->wls.tls[shift]->addr.dev;
         simple_mtx_unlock(&dev->wls.lock);
      }

      if (!gpu)
         gpu = panvk_cmd_alloc_dev_mem(cmdbuf, tls, size, 4096).gpu;
      cmdbuf->state.tls.info.tls.ptr = gpu;
   }

   assert(!cmdbuf->state.tls.info.wls.size);

   if (cmdbuf->state.tls.desc.cpu) {
      GENX(pan_emit_tls)(&cmdbuf->state.tls.info, cmdbuf->state.tls.desc.cpu);
   }
}

#if PAN_ARCH == 15
static void g2_sbw_drain(struct panvk_cmd_buffer *cmdbuf);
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
   panvk_per_arch(emit_barrier)(cmdbuf, deps);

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

VKAPI_ATTR VkResult VKAPI_CALL
panvk_per_arch(EndCommandBuffer)(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   /* Finishing queries requires a barrier. We don't want to do that more
    * often than necessary. At the end of a primary is usually enough.
    * Additionally, simultaneous use secondaries also need to flush if they
    * contain timestamp query writes to avoid adding the same node more than
    * once into panvk_cs_subqueue_context::render.ts_chain. */
   const bool sim_use_sec_with_ts =
      cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY &&
      (cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) &&
      cmdbuf->state.contains_timestamp_queries;
   if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
       unlikely(sim_use_sec_with_ts))
      finish_queries(cmdbuf);

   emit_tls(cmdbuf);
#if PAN_ARCH == 15
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      panvk_per_arch(g2_flush_lazy_waits)(cmdbuf, i);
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

   panvk_pool_flush_maps(&cmdbuf->cs_pool);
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
/* MEMORY_READ/MEMORY_WRITE only cover host accesses when the barrier's stage masks include
 * HOST. Expanding them with the host stage regardless turns every global ALL_COMMANDS barrier
 * into an L2 clean+invalidate on each subqueue. Host writes made before a submission are
 * covered by the clean+invalidate that ends the previous one. */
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
/* Measurement only, unsafe: drop parts of pipeline barriers that don't involve
 * the host. Bit 0 cross-subqueue waits, bit 1 fragment self-waits, bit 2
 * vertex/tiler and compute self-waits, bit 3 cache flushes. */
DEBUG_GET_ONCE_NUM_OPTION(g2_barrier_skip, "PANVK_G2_BARRIER_SKIP", 0)
/* Measurement only, unsafe: bit (i * 3 + j) drops subqueue i waiting on
 * subqueue j (0 vertex/tiler, 1 fragment, 2 compute). */
DEBUG_GET_ONCE_NUM_OPTION(g2_barrier_skip_pairs, "PANVK_G2_BARRIER_SKIP_PAIRS", 0)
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
 * SHARED_SB_INC with an empty mask is FATAL_CS_INVALID_INSTRUCTION on this firmware (exp125,
 * sbprobe.sh; any non-zero mask is accepted, the vendor driver always passes 0xfffc), so a token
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
 * iterators instead of draining first. On by default since the signal became a
 * shared scoreboard token (PANVK_G2_BARRIER_SB): with a deferred SYNC_ADD it cost
 * as much firmware time as the drain it saved. */
DEBUG_GET_ONCE_NUM_OPTION(g2_ird, "PANVK_G2_IRD", 27)

unsigned
panvk_per_arch(g2_ird_mode)(void)
{
   unsigned mode = debug_get_option_g2_ird();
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
      vk_filter_src_access_flags2(subqueue_stages | src_host, src.access);
   VkPipelineStageFlags2 dst_stages = subqueue_stages;
#if PAN_ARCH == 15
   if (debug_get_option_g2_inv_by_stage())
      dst_stages &= dst.stages;
#endif
   VkAccessFlags2 dst_access =
      vk_filter_dst_access_flags2(dst_stages | dst_host, dst.access);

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

static void
collect_cs_deps(struct panvk_cmd_buffer *cmdbuf, const VkDependencyInfo *info,
                struct panvk_sync_scope src, struct panvk_sync_scope dst,
                struct panvk_cs_deps *deps)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   uint32_t wait_masks[PANVK_SUBQUEUE_COUNT] = {0};
   add_execution_dependency(wait_masks, src.stages, dst.stages);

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

      collect_cache_flush_info(i, &deps->src[i].cache_flush, src, dst);

      deps->dst[i].wait_subqueue_mask |= wait_masks[i];
   }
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
   src->access = vk_filter_src_access_flags2(src->stages, src->access);
   dst->stages = vk_expand_dst_stage_flags2(dst->stages);
   dst->access = vk_filter_dst_access_flags2(dst->stages, dst->access);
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
/* PANVK_G2_BDA_WIDEN_TRACK (debug.mesa.panvk.g2.bda.widen.track, default 0, experiment): a
 * barrier is only widened when one of its source subqueues has had buffer-writing work
 * recorded since the vertex/tiler subqueue last waited for it (state.g2_vt_synced). */
DEBUG_GET_ONCE_BOOL_OPTION(g2_bda_widen_track, "PANVK_G2_BDA_WIDEN_TRACK", false)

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
   if (!(src->access &
         (VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
          VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT |
          VK_ACCESS_2_TRANSFORM_FEEDBACK_WRITE_BIT_EXT |
          VK_ACCESS_2_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT)))
      return;
   if (!(dst->stages & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) ||
       !(dst->access &
         (VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
          VK_ACCESS_2_SHADER_READ_BIT)))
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
   /* The vertex/tiler subqueue now waits for every source subqueue at this barrier, unless
    * a switch takes the wait away or leaves it pending. */
   if (!debug_get_option_g2_lazy_waits() && !debug_get_option_g2_vt_no_frag_wait())
      cmdbuf->state.g2_vt_synced |= src_subqueues;
#endif
}

void
panvk_per_arch(add_cs_deps)(struct panvk_cmd_buffer *cmdbuf,
                            const VkDependencyInfo *in,
                            struct panvk_cs_deps *out,
                            bool is_set_event)
{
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

      collect_cs_deps(cmdbuf, in, src, dst, out);
   }

   for (uint32_t i = 0; i < in->bufferMemoryBarrierCount; i++) {
      const VkBufferMemoryBarrier2 *barrier = &in->pBufferMemoryBarriers[i];
      struct panvk_sync_scope src = {barrier->srcStageMask, barrier->srcAccessMask};
      struct panvk_sync_scope dst = {barrier->dstStageMask, barrier->dstAccessMask};
      normalize_dependency(&src, &dst, barrier->srcQueueFamilyIndex,
                           barrier->dstQueueFamilyIndex);
      g2_bda_push_widen_dst(cmdbuf, &src, &dst);

      collect_cs_deps(cmdbuf, in, src, dst, out);
   }

   for (uint32_t i = 0; i < in->imageMemoryBarrierCount; i++) {
      const VkImageMemoryBarrier2 *barrier = &in->pImageMemoryBarriers[i];
      struct panvk_sync_scope src = {barrier->srcStageMask, barrier->srcAccessMask};
      struct panvk_sync_scope dst = {barrier->dstStageMask, barrier->dstAccessMask};
      normalize_dependency(&src, &dst, barrier->srcQueueFamilyIndex,
                           barrier->dstQueueFamilyIndex);

      collect_cs_deps(cmdbuf, in, src, dst, out);
   }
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

/* PANVK_G2_BARRIER_SB: the shared scoreboard entry of the ordered pair (source, waiter). Entry 1
 * is the tiling one (panvk_vX_cmd_draw.c). */
static uint32_t
g2_sbw_entry(uint32_t src, uint32_t dst)
{
   const uint32_t e = 2 + src * (PANVK_SUBQUEUE_COUNT - 1) + (dst > src ? dst - 1 : dst);

   return e == 7 ? debug_get_option_g2_barrier_sb_e7() : e;
}

/* dst takes every token src has put there for it. */
static void
g2_sbw_take(struct panvk_cmd_buffer *cmdbuf, uint32_t dst, uint32_t src)
{
   __typeof__(cmdbuf->state.g2_sbw) *sbw = &cmdbuf->state.g2_sbw;
   struct cs_builder *b = &cmdbuf->state.cs[dst].builder;

   if (sbw->out[src][dst] && cs_cur_block(b) != NULL)
      panvk_g2_rec_stat(PANVK_G2_REC_SBW_BLOCK);
   for (uint32_t n = 0; n < sbw->out[src][dst]; n++) {
      cs_emit(b, SHARED_SB_DEC, I)
         I.shared_entry = g2_sbw_entry(src, dst);
      panvk_g2_rec_stat(PANVK_G2_REC_SBW_DEC);
   }
   sbw->out[src][dst] = 0;
   sbw->covered[dst][src] = MAX2(sbw->covered[dst][src], sbw->tok_point[src][dst]);
}

/* src puts a token there for dst, once its scoreboard slots in defer_mask are idle. The token
 * stands for the current relative sync point of src. */
static void
g2_sbw_give(struct panvk_cmd_buffer *cmdbuf, uint32_t src, uint32_t dst, uint16_t defer_mask)
{
   __typeof__(cmdbuf->state.g2_sbw) *sbw = &cmdbuf->state.g2_sbw;
   struct cs_builder *b = &cmdbuf->state.cs[src].builder;

   if (sbw->out[src][dst] >= debug_get_option_g2_barrier_sb()) {
      /* dst left its waits for later: it waits for the older ones now. */
      if (cs_cur_block(&cmdbuf->state.cs[dst].builder) == NULL &&
          (dst != PANVK_SUBQUEUE_VERTEX_TILER || !cmdbuf->state.g2_lazy.in_render)) {
         g2_sbw_take(cmdbuf, dst, src);
         panvk_g2_rec_stat(PANVK_G2_REC_SBW_CAP);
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
   }
   sbw->out[src][dst]++;
   sbw->tok_point[src][dst] = cmdbuf->state.cs[src].relative_sync_point;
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

   if (sbw->tok_point[src][dst] < point) {
      /* src signalled that point for somebody else. A token put where src stands now, once
       * its jobs are done, says at least as much. */
      struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

      g2_sbw_give(cmdbuf, src, dst, dev->csf.sb.all_iters_mask);
      panvk_g2_rec_stat(PANVK_G2_REC_SBW_ONDEMAND);
   }
   g2_sbw_take(cmdbuf, dst, src);
   return true;
}

/* Every command buffer leaves the entries empty: one recorded on its own, a secondary, or the
 * same one executed again starts from nothing. Deferred waits are flushed before this, so
 * usually nothing is left. */
static void
g2_sbw_drain(struct panvk_cmd_buffer *cmdbuf)
{
   __typeof__(cmdbuf->state.g2_sbw) *sbw = &cmdbuf->state.g2_sbw;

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
void
panvk_per_arch(g2_flush_lazy_waits)(struct panvk_cmd_buffer *cmdbuf,
                                    uint32_t i)
{
   __typeof__(cmdbuf->state.g2_lazy) *lazy = &cmdbuf->state.g2_lazy;
   uint32_t mask = lazy->mask[i];

   if (!mask)
      return;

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
         g2_sbw_give(cmdbuf, frag, i, dev->csf.sb.all_iters_mask);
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

   lazy->mask[i] = 0;
   if (i == PANVK_SUBQUEUE_VERTEX_TILER)
      lazy->vt_any = false;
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
   if (!panvk_cache_flush_is_nop(&cache_flush)) {
      struct cs_index flush_id = cs_scratch_reg32(b, 0);

      cs_move32_to(b, flush_id, 0);
      cs_flush_caches(b, cache_flush.l2, cache_flush.lsc, cache_flush.others,
                      flush_id, cs_defer(SB_IMM_MASK, SB_ID(IMM_FLUSH)));
      cs_wait_slot(b, SB_ID(IMM_FLUSH));
   }
   lazy->flush[i] = (struct panvk_cache_flush_info){0};

   if (i == PANVK_SUBQUEUE_VERTEX_TILER)
      lazy->fs_storage_before = false;

   lazy->suppress = suppress;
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
   /* It signals now and i waits for that newer point anyway. */
   if (deps->dst[i].wait_subqueue_mask & BITFIELD_BIT(x))
      return;
   plan->extra[i][x] = MAX2(plan->extra[i][x], point);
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

   plan->on = true;
   plan->defer = debug_get_option_g2_quiet_skip() & 2;
   uint32_t waited_on = 0;
   if (panvk_g2_diagnostics) {
      for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
         waited_on |= deps->dst[i].wait_subqueue_mask;
   }
   for (uint32_t j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
      plan->start[j] = g2_cs_pos(&cmdbuf->state.cs[j].builder);
      if (q->pos[j] && plan->start[j] == q->pos[j] &&
          q->point[j] == cmdbuf->state.cs[j].relative_sync_point &&
          !(deps->src[j].wait_sb_mask & ~q->sb[j]) &&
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
      /* A wait on the fragment subqueue alone follows the PANVK_G2_LAZY_WAITS
       * rules: the draw path emits it before vertex work that could see
       * fragment output. Anything else is emitted before a pass starts. */
      if (i == PANVK_SUBQUEUE_VERTEX_TILER) {
         if (x == PANVK_SUBQUEUE_FRAGMENT) {
            lazy->fs_storage_before |= lazy->fs_storage_after;
            lazy->fs_storage_after = false;
         } else {
            lazy->vt_any = true;
         }
      }
   }

   return true;
}

static void
g2_quiet_record(struct panvk_cmd_buffer *cmdbuf,
                const struct panvk_cs_deps *deps,
                const struct g2_quiet_plan *plan, uint32_t signaled)
{
   __typeof__(cmdbuf->state.g2_quiet) *q = &cmdbuf->state.g2_quiet;

   if (!plan->on)
      return;

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      u_foreach_bit(x, deps->dst[i].wait_subqueue_mask)
         q->waited[i][x] = cmdbuf->state.cs[x].relative_sync_point;
      for (uint32_t x = 0; x < PANVK_SUBQUEUE_COUNT; x++)
         q->waited[i][x] = MAX2(q->waited[i][x], plan->extra[i][x]);
   }

   for (uint32_t j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
      bool keep = false;

      if (signaled & BITFIELD_BIT(j)) {
         q->point[j] = cmdbuf->state.cs[j].relative_sync_point;
         q->sb[j] = deps->src[j].wait_sb_mask | deps->g2_signal_defer_sb[j];
         q->flush[j] = deps->src[j].cache_flush;
         keep = true;
      } else if (plan->start[j] && plan->start[j] == q->pos[j]) {
         /* Only barrier work since the last record. */
         keep = true;
      }

      q->pos[j] = keep ? g2_cs_pos(&cmdbuf->state.cs[j].builder) : 0;
   }
}
#endif

static void
emit_barrier_csf(struct panvk_cmd_buffer *cmdbuf, struct panvk_cs_deps deps)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   uint32_t wait_subqueue_mask = 0;
   uint32_t utrace_subqueue_mask = 0;
#if PAN_ARCH == 15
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
   struct g2_quiet_plan g2_plan;
   uint32_t g2_signaled = 0;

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
         for (uint32_t w = 0; w < cmdbuf->wls.count; w++)
            cmdbuf->wls.blocks[w].busy = false;
         cmdbuf->wls.shared_busy = 0;
      }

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
             cmdbuf->state.g2_lazy.mask[i])
            panvk_per_arch(g2_flush_lazy_waits)(cmdbuf, i);

         if (debug_get_option_g2_barrier_sb()) {
            /* One token for every subqueue this barrier makes wait for i, whether it waits
             * now or leaves the wait for later. */
            ++cs_state->relative_sync_point;
            for (uint32_t k = 0; k < PANVK_SUBQUEUE_COUNT; k++) {
               if (k != i && (deps.dst[k].wait_subqueue_mask & BITFIELD_BIT(i)))
                  g2_sbw_give(cmdbuf, i, k, deps.g2_signal_defer_sb[i]);
            }
            g2_signaled |= BITFIELD_BIT(i);
            continue;
         }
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
   g2_quiet_record(cmdbuf, &deps, &g2_plan, g2_signaled);
   cmdbuf->state.g2_lazy.compute_pos =
      g2_cs_pos(&cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE].builder);
   cmdbuf->state.g2_lazy.suppress = g2_suppress;
   cmdbuf->state.g2_sbw.in_barrier--;
#endif
}

void
panvk_per_arch(emit_barrier)(struct panvk_cmd_buffer *cmdbuf,
                             struct panvk_cs_deps deps)
{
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
      return;
   }

   if (defer_signal)
      deps->g2_signal_defer_sb[frag] = deps->src[frag].wait_sb_mask & iters;
   else if (owe)
      g2_owe_compute(cmdbuf, deps);
   deps->src[frag].wait_sb_mask &= ~iters;
   deps->src[frag].cache_flush.others = MALI_CS_OTHER_FLUSH_MODE_NONE;
   deps->dst[frag].wait_subqueue_mask &= ~BITFIELD_BIT(frag);
   ird->owed = true;
}
#endif

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdPipelineBarrier2)(VkCommandBuffer commandBuffer,
                                    const VkDependencyInfo *pDependencyInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_cs_deps deps = {0};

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

   panvk_per_arch(add_cs_deps)(cmdbuf, pDependencyInfo, &deps, false);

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
   if (panvk_per_arch(g2_ird_mode)() & 2)
      g2_ird_relax_barrier(cmdbuf, pDependencyInfo, &deps);

   const unsigned skip = debug_get_option_g2_barrier_skip();
   const unsigned skip_pairs = debug_get_option_g2_barrier_skip_pairs();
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
            if (!(deps.src[j].wait_sb_mask & dev->csf.sb.all_iters_mask))
               deps.dst[i].wait_subqueue_mask &= ~BITFIELD_BIT(j);
         }
      }
   }
#endif

#if PAN_ARCH == 15
   /* Only plain pipeline barriers defer waits; the CRC path and other callers
    * of emit_barrier record work right after it on cached builders. */
   cmdbuf->state.g2_lazy.allow = !deps.crc.count;
#endif
   panvk_per_arch(emit_barrier)(cmdbuf, deps);
#if PAN_ARCH == 15
   cmdbuf->state.g2_lazy.allow = false;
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

   if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY) {
      cmdbuf->state.uses_poly_heap = true;
      return VK_SUCCESS;
   }

   VkResult result = panvk_per_arch(device_init_poly_heap)(dev);
   if (result != VK_SUCCESS)
      return result;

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

static void
panvk_reset_cmdbuf(struct vk_command_buffer *vk_cmdbuf,
                   VkCommandBufferResetFlags flags)
{
   struct panvk_cmd_buffer *cmdbuf =
      container_of(vk_cmdbuf, struct panvk_cmd_buffer, vk);
   struct panvk_cmd_pool *pool =
      container_of(vk_cmdbuf->pool, struct panvk_cmd_pool, vk);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

   vk_command_buffer_reset(&cmdbuf->vk);


   panvk_pool_reset(&cmdbuf->cs_pool);
   panvk_pool_reset(&cmdbuf->desc_pool);
   panvk_pool_reset(&cmdbuf->tls_pool);
   cmdbuf->wls.count = 0;
   cmdbuf->wls.shared_busy = 0;
   list_splicetail(&cmdbuf->push_sets, &pool->push_sets);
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
   list_splicetail(&cmdbuf->push_sets, &pool->push_sets);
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

   VkResult result = vk_command_buffer_init(
      &pool->vk, &cmdbuf->vk, &panvk_per_arch(cmd_buffer_ops), level);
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
   cmdbuf->state.g2_ird.need_drain = true;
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
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdExecuteCommands)(VkCommandBuffer commandBuffer,
                                   uint32_t commandBufferCount,
                                   const VkCommandBuffer *pCommandBuffers)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, primary, commandBuffer);

   if (commandBufferCount == 0)
      return;

   primary->state.g2_vt_synced = 0;

#if PAN_ARCH == 15
   /* Secondaries don't know about waits the primary deferred. */
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      panvk_per_arch(g2_flush_lazy_waits)(primary, i);

   /* Nor about fragment self-waits barriers left to IRD. */
   if (primary->state.g2_ird.owed) {
      struct panvk_device *dev = to_panvk_device(primary->vk.base.device);

      cs_wait_slots(panvk_get_cs_builder(primary, PANVK_SUBQUEUE_FRAGMENT),
                    dev->csf.sb.all_iters_mask);
      primary->state.g2_ird.owed = false;
      primary->state.g2_ird.set_any = false;
   }
#endif

   /* Write out any pending seqno changes to registers before calling
    * secondary command buffers. */
   flush_sync_points(primary);

   for (uint32_t i = 0; i < commandBufferCount; i++) {
      VK_FROM_HANDLE(panvk_cmd_buffer, secondary, pCommandBuffers[i]);

      if (secondary->state.uses_poly_heap) {
         VkResult result = panvk_per_arch(cmd_init_poly_heap)(primary);
         if (result != VK_SUCCESS) {
            vk_command_buffer_set_error(&primary->vk, result);
            break;
         }
      }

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
   primary->state.g2_ird.need_drain = true;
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
