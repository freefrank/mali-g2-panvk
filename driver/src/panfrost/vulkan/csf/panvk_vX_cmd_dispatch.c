/*
 * Copyright © 2024 Collabora Ltd.
 * Copyright © 2024 Arm Ltd.
 *
 * Derived from tu_cmd_buffer.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include "genxml/gen_macros.h"

#include "panvk_g2_trace.h"
#include "util/hash_table.h"
#include "panvk_buffer.h"
#include "panvk_cmd_alloc.h"
#include "panvk_cmd_buffer.h"
#include "panvk_cmd_desc_state.h"
#include "panvk_cmd_meta.h"
#include "panvk_cmd_push_constant.h"
#include "panvk_device.h"
#include "panvk_entrypoints.h"
#include "panvk_instr.h"
#include "panvk_macros.h"
#include "panvk_meta.h"
#include "panvk_physical_device.h"
#include "panvk_tracepoints.h"

#include "pan_desc.h"
#include "pan_encoder.h"
#include "pan_props.h"
#include "pan_shader.h"

#include <vulkan/vulkan_core.h>

void panvk_per_arch(cmd_signal_barrier)(
   struct panvk_cmd_buffer *cmdbuf, enum panvk_csf_barrier barrier)
{
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   switch (barrier) {
   case PANVK_CSF_BARRIER_SYNC : {
#if PAN_ARCH >= 11
      struct cs_index sync_addr = cs_scratch_reg64(b, 0);
      struct cs_index add_val = cs_scratch_reg64(b, 2);

      cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, syncobjs));

      cs_add_imm64(b, sync_addr, sync_addr,
               PANVK_SUBQUEUE_COMPUTE * sizeof(struct panvk_cs_sync64));
      cs_move64_to(b, add_val, 1);
      panvk_instr_sync64_add(cmdbuf, PANVK_SUBQUEUE_COMPUTE, true,
                             MALI_CS_SYNC_SCOPE_CSG, add_val, sync_addr,
                             cs_defer_indirect());
#else
      struct cs_index sync_addr = cs_scratch_reg64(b, 0);
      struct cs_index iter_sb = cs_scratch_reg32(b, 2);
      struct cs_index cmp_scratch = cs_scratch_reg32(b, 3);
      struct cs_index add_val = cs_scratch_reg64(b, 4);

      cs_load_to(b, cs_scratch_reg_tuple(b, 0, 3), cs_subqueue_ctx_reg(b),
                 BITFIELD_MASK(3),
                 offsetof(struct panvk_cs_subqueue_context, syncobjs));

      cs_add_imm64(b, sync_addr, sync_addr,
               PANVK_SUBQUEUE_COMPUTE * sizeof(struct panvk_cs_sync64));
      cs_move64_to(b, add_val, 1);

      cs_match_iter_sb(b, x, iter_sb, cmp_scratch) {
         panvk_instr_sync64_add(cmdbuf, PANVK_SUBQUEUE_COMPUTE, true,
                                MALI_CS_SYNC_SCOPE_CSG, add_val, sync_addr,
                                cs_defer(SB_WAIT_ITER(x), SB_ID(DEFERRED_SYNC)));
      }
#endif

      ++cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE].relative_sync_point;

      break;
   }

   case PANVK_CSF_BARRIER_WAIT: {
#if PAN_ARCH >= 11
      cs_wait_indirect(b);
#else
      struct cs_index iter_sb = cs_scratch_reg32(b, 0);
      struct cs_index cmp_scratch = cs_scratch_reg32(b, 1);

      cs_load32_to(b, iter_sb, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, iter_sb));

      cs_match_iter_sb(b, x, iter_sb, cmp_scratch)
         cs_wait_slot(b, SB_ITER(x));
#endif

      break;
   }

   default:
      UNREACHABLE("invalid CSF barrier type");
   }
}

#if PAN_ARCH == 15
/* Application dispatches don't bump the compute sync object.
 * Barriers waiting on compute drain it and signal themselves. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_dispatch_nosig, "PANVK_G2_DISPATCH_NOSIG", true)
#endif

static enum panvk_csf_barrier
g2_dispatch_barrier(void)
{
#if PAN_ARCH == 15
   if (debug_get_option_g2_dispatch_nosig())
      return PANVK_CSF_BARRIER_NONE;
#endif
   return PANVK_CSF_BARRIER_SYNC;
}

static VkResult
prepare_driver_set(struct panvk_cmd_buffer *cmdbuf)
{
   if (!compute_state_dirty(cmdbuf, CS) &&
       !compute_state_dirty(cmdbuf, DESC_STATE))
      return VK_SUCCESS;

   const struct panvk_shader_desc_info *cs_desc_info =
      &cmdbuf->state.compute.shader->desc_info;
   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.compute.desc_state;
   struct panvk_shader_desc_state *cs_desc_state =
      &cmdbuf->state.compute.cs.desc;
   uint32_t desc_count = cs_desc_info->dyn_bufs.count + 1;
   struct pan_ptr driver_set = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, desc_count * PANVK_DESCRIPTOR_SIZE, PANVK_DESCRIPTOR_SIZE);
   struct panvk_opaque_desc *descs = driver_set.cpu;

   if (!driver_set.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   /* Dummy sampler always comes first. */
   pan_cast_and_pack(&descs[0], SAMPLER, cfg) {
      cfg.clamp_integer_array_indices = false;
   }

   panvk_per_arch(cmd_fill_dyn_bufs)(desc_state, cs_desc_info,
                                     (struct mali_buffer_packed *)(&descs[1]));

   cs_desc_state->driver_set.dev_addr = driver_set.gpu;
   cs_desc_state->driver_set.size = desc_count * PANVK_DESCRIPTOR_SIZE;
   compute_state_set_dirty(cmdbuf, DESC_STATE);
   return VK_SUCCESS;
}

/* Slot n of the device WLS (see panvk_device::wls), grown to size if needed. */
static uint64_t
get_shared_wls(struct panvk_device *dev, uint32_t n, uint32_t size)
{
   uint64_t gpu = 0;

   simple_mtx_lock(&dev->wls.lock);
   struct panvk_priv_bo *bo = dev->wls.slot[n];
   if (!bo || pan_kmod_bo_size(bo->bo) < size) {
      struct panvk_priv_bo *new_bo;
      VkResult result = panvk_priv_bo_create(
         dev, size, panvk_device_adjust_bo_flags(dev, PAN_KMOD_BO_FLAG_NO_MMAP),
         VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &new_bo);
      if (result == VK_SUCCESS) {
         if (bo)
            list_addtail(&bo->node, &dev->wls.retired);
         dev->wls.slot[n] = bo = new_bo;
      } else {
         bo = NULL;
      }
   }
   if (bo)
      gpu = bo->addr.dev;
   simple_mtx_unlock(&dev->wls.lock);

   return gpu;
}

/* WLS for one dispatch. Primaries on a single-queue device take the next
 * device slot; otherwise the command buffer takes the smallest idle block of
 * its own that fits, or allocates one. Both become free again when a barrier
 * waits on all compute iterators (emit_barrier_csf()). */
static uint64_t
alloc_wls(struct panvk_cmd_buffer *cmdbuf, uint32_t size)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_wls_cache *cache = &cmdbuf->wls;
   struct panvk_wls_block *best = NULL;

   if (cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&
       list_is_singular(&dev->vk.queues) &&
       cache->shared_busy < ARRAY_SIZE(dev->wls.slot)) {
      uint64_t gpu = get_shared_wls(dev, cache->shared_busy, size);
      if (gpu) {
         cache->shared_busy++;
         return gpu;
      }
   }

   for (uint32_t i = 0; i < cache->count; i++) {
      struct panvk_wls_block *blk = &cache->blocks[i];

      if (!blk->busy && blk->size >= size && (!best || blk->size < best->size))
         best = blk;
   }

   if (best) {
      best->busy = true;
      return best->gpu;
   }

   uint64_t gpu = panvk_cmd_alloc_dev_mem(cmdbuf, tls, size, 4096).gpu;
   if (gpu && cache->count < PANVK_WLS_CACHE_SIZE) {
      cache->blocks[cache->count++] = (struct panvk_wls_block){
         .gpu = gpu,
         .size = size,
         .busy = true,
      };
   }

   return gpu;
}

uint64_t
panvk_per_arch(cmd_dispatch_prepare_tls)(
   struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader_variant *cs,
   const struct pan_compute_dim *dim, bool indirect)
{
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(cmdbuf->vk.base.device->physical);

   struct pan_ptr tsd = panvk_cmd_alloc_desc(cmdbuf, LOCAL_STORAGE);
   if (!tsd.gpu)
      return tsd.gpu;

   struct pan_tls_info tlsinfo = {
      .tls.size = cs->info.tls_size,
      .wls.size = cs->info.wls_size,
   };

   if (tlsinfo.wls.size) {
      unsigned core_id_range =
         pan_query_core_id_range(&phys_dev->kmod.dev->props);

      tlsinfo.wls.instances = pan_calc_wls_instances(
         &cs->cs.local_size, &phys_dev->kmod.dev->props, indirect ? NULL : dim);

      /* At most 1 MiB of WLS per core: past that, the hardware holds
       * workgroups back until an instance is free. Uncapped, a small
       * workgroup with 32 KiB of shared memory asked for 8 MiB per core,
       * 216 MiB per dispatch on the 27 core IDs of XRing O3. */
      unsigned max_instances = MAX2((1u << 20) / pan_wls_adjust_size(tlsinfo.wls.size), 1);
      tlsinfo.wls.instances = MIN2(tlsinfo.wls.instances, max_instances);

      unsigned wls_total_size = pan_calc_total_wls_size(
         tlsinfo.wls.size, tlsinfo.wls.instances, core_id_range);

      tlsinfo.wls.ptr = alloc_wls(cmdbuf, wls_total_size);
      if (!tlsinfo.wls.ptr)
         return 0;
   }

   cmdbuf->state.tls.info.tls.size =
      MAX2(cs->info.tls_size, cmdbuf->state.tls.info.tls.size);

   if (!cmdbuf->state.tls.desc.gpu) {
      cmdbuf->state.tls.desc = panvk_cmd_alloc_desc(cmdbuf, LOCAL_STORAGE);
      if (!cmdbuf->state.tls.desc.gpu)
         return 0;
   }

   GENX(pan_emit_tls)(&tlsinfo, tsd.cpu);

   return tsd.gpu;
}

void
panvk_per_arch(cmd_dispatch_shader)(
   struct panvk_cmd_buffer *cmdbuf,
   const struct panvk_shader_variant *cs,
   const struct panvk_shader_desc_state *cs_desc_state,
   uint64_t push_uniforms, uint64_t tsd,
   const struct panvk_dispatch_info *info)
{
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(cmdbuf->vk.base.device->physical);
   const struct cs_tracing_ctx *tracing_ctx =
      &cmdbuf->state.cs[PANVK_SUBQUEUE_COMPUTE].tracing;

   struct pan_compute_dim dim = {
      info->direct.wg_count.x,
      info->direct.wg_count.y,
      info->direct.wg_count.z,
   };
   bool indirect = info->indirect.buffer_dev_addr != 0;

   /* Only used for indirect dispatch */
   unsigned wg_per_task = 0;
   if (indirect)
      wg_per_task = pan_calc_workgroups_per_task(&cs->cs.local_size,
                                                 &phys_dev->kmod.dev->props);

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   cs_update_compute_ctx(b) {
      if (compute_state_dirty(cmdbuf, CS) ||
          compute_state_dirty(cmdbuf, DESC_STATE))
         cs_move64_to(b, cs_reg64(b, PANVK_COMPUTE_SRT),
                      cs_desc_state->res_table);

      if (compute_state_dirty(cmdbuf, PUSH_UNIFORMS)) {
         uint64_t fau_ptr = push_uniforms |
                            ((uint64_t)cs->fau.total_count << 56);
         cs_move64_to(b, cs_reg64(b, PANVK_COMPUTE_FAU), fau_ptr);
      }

      if (compute_state_dirty(cmdbuf, CS)) {
         uint64_t spd_addr =
	    pan_shader_get_spd_addr(&cs->info,
	                            panvk_priv_mem_dev_addr(cs->spd));
         cs_move64_to(b, cs_reg64(b, PANVK_COMPUTE_SPD), spd_addr);
      }

      cs_move64_to(b, cs_reg64(b, PANVK_COMPUTE_TSD), tsd);

      /* Global attribute offset */
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, GLOBAL_ATTRIBUTE_OFFSET),
                   0);

      struct mali_compute_size_workgroup_packed wg_size;
      pan_pack(&wg_size, COMPUTE_SIZE_WORKGROUP, cfg) {
         cfg.workgroup_size_x = cs->cs.local_size.x;
         cfg.workgroup_size_y = cs->cs.local_size.y;
         cfg.workgroup_size_z = cs->cs.local_size.z;
         cfg.allow_merging_workgroups = cs->info.cs.allow_merging_workgroups;
      }
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, WG_SIZE),
                   wg_size.opaque[0]);

      /* global_id and wg_id in NIR are expected to have base_workgroup_id added.
       * Because job offset doesn't apply to wg_id on Mali, we set this to 0.
       * XXX: We could teach nir_lower_system_values how to handle Mali weird
       * case. */
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_X), 0);
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_Y), 0);
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_Z), 0);

      if (indirect) {
         /* Load parameters from indirect buffer and update workgroup count
          * registers and sysvals */
         cs_move64_to(b, cs_scratch_reg64(b, 0),
                      info->indirect.buffer_dev_addr);
         cs_load_to(b, cs_sr_reg_tuple(b, COMPUTE, JOB_SIZE_X, 3),
                    cs_scratch_reg64(b, 0), BITFIELD_MASK(3), 0);
         cs_move64_to(b, cs_scratch_reg64(b, 0), push_uniforms);

         if (shader_uses_sysval(cs, compute, num_work_groups.x)) {
            cs_store32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X),
                       cs_scratch_reg64(b, 0),
                       shader_remapped_sysval_offset(
                          cs, sysval_offset(compute, num_work_groups.x)));
         }

         if (shader_uses_sysval(cs, compute, num_work_groups.y)) {
            cs_store32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y),
                       cs_scratch_reg64(b, 0),
                       shader_remapped_sysval_offset(
                          cs, sysval_offset(compute, num_work_groups.y)));
         }

         if (shader_uses_sysval(cs, compute, num_work_groups.z)) {
            cs_store32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z),
                       cs_scratch_reg64(b, 0),
                       shader_remapped_sysval_offset(
                          cs, sysval_offset(compute, num_work_groups.z)));
         }

         cs_flush_stores(b);
      } else {
         cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X),
                      info->direct.wg_count.x);
         cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y),
                      info->direct.wg_count.y);
         cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z),
                      info->direct.wg_count.z);
      }
   }

   cs_next_iter_sb(cmdbuf, PANVK_SUBQUEUE_COMPUTE,
                   cs_scratch_reg_tuple(b, 0, 2));

   panvk_cond_render(cmdbuf, b)
   {
      if (indirect) {
         /* Use run_compute with a set task axis instead of
          * run_compute_indirect as run_compute_indirect has been found to
          * cause intermittent hangs. This is safe, as the task increment
          * will be clamped by the job size along the specified axis.
          * The chosen task axis is potentially suboptimal, as choosing good
          * increment/axis parameters requires knowledge of job dimensions,
          * but this is somewhat offset by run_compute being a native
          * instruction. */
         unsigned task_axis = MALI_TASK_AXIS_X;
         cs_trace_run_compute(b, tracing_ctx, cs_scratch_reg_tuple(b, 0, 4),
                              wg_per_task, task_axis,
                              PANVK_COMPUTE_RES_SEL);
      } else {
         unsigned task_axis = MALI_TASK_AXIS_X;
         unsigned task_increment = 0;
         panvk_per_arch(calculate_task_axis_and_increment)(
            cs, phys_dev, &dim, &task_axis, &task_increment);
         cs_trace_run_compute(b, tracing_ctx, cs_scratch_reg_tuple(b, 0, 4),
                              task_increment, task_axis,
                              PANVK_COMPUTE_RES_SEL);
      }
   }

   if (info->barrier != PANVK_CSF_BARRIER_NONE)
      panvk_per_arch(cmd_signal_barrier)(cmdbuf, info->barrier);

   clear_dirty_after_dispatch(cmdbuf);
}

static void
cmd_dispatch(struct panvk_cmd_buffer *cmdbuf, struct panvk_dispatch_info *info)
{
   const struct panvk_shader_variant *cs =
      panvk_shader_only_variant(cmdbuf->state.compute.shader);
   VkResult result;

   /* If there's no compute shader, we can skip the dispatch. */
   if (!panvk_priv_mem_check_alloc(cs->spd))
      return;

   panvk_g2_rec_stat(PANVK_G2_REC_DISPATCH);
   cmdbuf->state.g2_vt_synced &= ~BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);

   const struct panvk_shader_desc_info *cs_desc_info =
      &cmdbuf->state.compute.shader->desc_info;
   struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.compute.desc_state;
   struct panvk_shader_desc_state *cs_desc_state =
      &cmdbuf->state.compute.cs.desc;

   struct pan_compute_dim dim = {
      info->direct.wg_count.x,
      info->direct.wg_count.y,
      info->direct.wg_count.z,
   };
   bool indirect = info->indirect.buffer_dev_addr != 0;

   uint64_t tsd =
      panvk_per_arch(cmd_dispatch_prepare_tls)(cmdbuf, cs, &dim, indirect);
   if (!tsd)
      return;

   if (compute_state_dirty(cmdbuf, DESC_STATE) ||
       compute_state_dirty(cmdbuf, CS)) {
      result = panvk_per_arch(cmd_prepare_push_descs)(
         cmdbuf, desc_state, cs_desc_info->used_set_mask);
      if (result != VK_SUCCESS)
         return;
   }

   panvk_per_arch(cmd_prepare_dispatch_sysvals)(cmdbuf, info);

   result = prepare_driver_set(cmdbuf);
   if (result != VK_SUCCESS)
      return;

   struct pan_ptr push_uniforms;
   result = panvk_per_arch(cmd_prepare_compute_push_uniforms)(
      cmdbuf, cs, &push_uniforms);
   if (result != VK_SUCCESS)
      return;
   cmdbuf->state.compute.push_uniforms = push_uniforms.gpu;

   if (compute_state_dirty(cmdbuf, CS) ||
       compute_state_dirty(cmdbuf, DESC_STATE)) {
      result = panvk_per_arch(cmd_prepare_shader_res_table)(
         cmdbuf, desc_state, cs_desc_info, cs_desc_state, 1);
      if (result != VK_SUCCESS)
         return;
   }

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   /* Copy the global TLS pointer and size to the per-job TSD. */
   if (cs->info.tls_size) {
      cs_move64_to(b, cs_scratch_reg64(b, 0), cmdbuf->state.tls.desc.gpu);
      cs_load32_to(b, cs_scratch_reg32(b, 4), cs_scratch_reg64(b, 0), 0);
      cs_load64_to(b, cs_scratch_reg64(b, 2), cs_scratch_reg64(b, 0), 8);
      cs_move64_to(b, cs_scratch_reg64(b, 0), tsd);
      cs_store32(b, cs_scratch_reg32(b, 4), cs_scratch_reg64(b, 0), 0);
      cs_store64(b, cs_scratch_reg64(b, 2), cs_scratch_reg64(b, 0), 8);
      cs_flush_stores(b);
   }

   panvk_per_arch(cmd_dispatch_shader)(cmdbuf, cs, cs_desc_state,
                                       cmdbuf->state.compute.push_uniforms,
                                       tsd, info);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDispatchBase)(VkCommandBuffer commandBuffer,
                                uint32_t baseGroupX, uint32_t baseGroupY,
                                uint32_t baseGroupZ, uint32_t groupCountX,
                                uint32_t groupCountY, uint32_t groupCountZ)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   const struct panvk_shader_variant *shader =
      panvk_shader_only_variant(cmdbuf->state.compute.shader);
   if (panvk_g2_diagnostics)
      panvk_g2_trace("dispatch %ux%ux%u sh=%08x wg=%ux%ux%u glob=%d tls=%u wls=%u",
                     groupCountX, groupCountY, groupCountZ,
                     shader && shader->bin_ptr ?
                        _mesa_hash_data(shader->bin_ptr, shader->bin_size) : 0,
                     shader ? shader->cs.local_size.x : 0,
                     shader ? shader->cs.local_size.y : 0,
                     shader ? shader->cs.local_size.z : 0,
                     shader ? shader->info.writes_global : -1,
                     shader ? shader->info.tls_size : 0,
                     shader ? shader->info.wls_size : 0);
   struct panvk_dispatch_info info = {
      .wg_base = {baseGroupX, baseGroupY, baseGroupZ},
      .direct.wg_count = {groupCountX, groupCountY, groupCountZ},
      .barrier = g2_dispatch_barrier(),
   };

   panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_COMPUTE, cmdbuf,
                                          PANVK_INSTR_WORK_TYPE_DISPATCH);

   cmd_dispatch(cmdbuf, &info);

   struct panvk_instr_end_args instr_info = {
      .dispatch = {
         .base_group_x = baseGroupX,
         .base_group_y = baseGroupY,
         .base_group_z = baseGroupZ,
         .group_count_x = groupCountX,
         .group_count_y = groupCountY,
         .group_count_z = groupCountZ,
         .group_size_x = shader->cs.local_size.x,
         .group_size_y = shader->cs.local_size.y,
         .group_size_z = shader->cs.local_size.z,
      }};
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_COMPUTE, cmdbuf, PANVK_INSTR_WORK_TYPE_DISPATCH,
      &instr_info, cs_defer(dev->csf.sb.all_iters_mask, 0));
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDispatchIndirect)(VkCommandBuffer commandBuffer,
                                    VkBuffer _buffer, VkDeviceSize offset)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_buffer, buffer, _buffer);
   uint64_t buffer_gpu = panvk_buffer_gpu_ptr(buffer, offset);
   struct panvk_dispatch_info info = {
      .indirect.buffer_dev_addr = buffer_gpu,
      .barrier = g2_dispatch_barrier(),
   };

   panvk_per_arch(panvk_instr_begin_work)(
      PANVK_SUBQUEUE_COMPUTE, cmdbuf, PANVK_INSTR_WORK_TYPE_DISPATCH_INDIRECT);

   cmd_dispatch(cmdbuf, &info);

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_instr_end_args instr_info = {.dispatch_indirect = {
                                                .buffer_gpu = buffer_gpu,
                                             }};
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_COMPUTE, cmdbuf, PANVK_INSTR_WORK_TYPE_DISPATCH_INDIRECT,
      &instr_info, cs_defer(dev->csf.sb.all_iters_mask, 0));
}
