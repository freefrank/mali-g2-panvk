/*
 * Copyright © 2024 Collabora Ltd.
 * Copyright © 2026 NXP
 * SPDX-License-Identifier: MIT
 */

#include "drm-uapi/panthor_drm.h"

#include "genxml/cs_builder.h"
#include "genxml/decode.h"

#include "panvk_android.h"
#include "panvk_buffer.h"
#include "panvk_cmd_buffer.h"
#include "panvk_device_memory.h"
#include "panvk_macros.h"
#include "panvk_queue.h"
#include "panvk_utrace.h"

#include "pan_trace.h"

#include "kmod/pan_kmod.h"
#include "kmod/kbase_kmod.h"

#include "util/bitscan.h"
#include "util/log.h"
#include "util/u_debug.h"
#include "panvk_g2_framegen.h"
#include "panvk_g2_trace.h"
#include "panvk_g2_track.h"
#include "vk_drm_syncobj.h"
#include "vk_log.h"

#define PANVK_GEOM_BUF_SIZE (PAN_ARCH >= 15 ? 256 * 1024 : 64 * 1024)

/* PANVK_KBASE_GROUP_PRIORITY (debug.mesa.panvk.kbase.group.priority): raw kbase group priority, 0 high,
 * 1 medium, 2 low; -1 keeps the one mapped from the Vulkan queue priority. 3: like -1, but a program that
 * presents to a swapchain and asks for no priority gets low. kbase takes turns among groups of one priority
 * every 100 ms, so a game that keeps the GPU busy two frames ahead can hold up the compositor's short
 * work, and with it the picture. OpenGL programs on zink also enable swapchains when they
 * have none, so they stay where they are, above the games: they draw overlays and menus.
 * A display server gets high, because its short copies have to make the next refresh even when an
 * OpenGL program next to it is drawing. */
#if DETECT_OS_ANDROID
#define GROUP_PRIORITY_DEFAULT -1
#else
#define GROUP_PRIORITY_DEFAULT 3
#endif
DEBUG_GET_ONCE_NUM_OPTION(kbase_group_priority, "PANVK_KBASE_GROUP_PRIORITY", GROUP_PRIORITY_DEFAULT)
/* PANVK_G2_PREWAKE=<us> (default 0, off): queues made with it non-zero get one more kbase queue
 * of their own, which after each submission keeps the GPU busy for up to that many microseconds
 * or until the next submission is handed over, so a short gap does not let it power down. 1: the
 * driver decides by itself, second by second (g2_awake_auto()). Live
 * slot 15 changes the microseconds (0: not at all) while a queue made with it runs. */
DEBUG_GET_ONCE_NUM_OPTION(g2_prewake, "PANVK_G2_PREWAKE", 0)

#define MIN_DESC_TRACEBUF_SIZE (128 * 1024)
#define DEFAULT_DESC_TRACEBUF_SIZE (2 * 1024 * 1024)
#define MIN_CS_TRACEBUF_SIZE (512 * 1024)
#define DEFAULT_CS_TRACEBUF_SIZE (2 * 1024 * 1024)

static void
finish_render_desc_ringbuf(struct panvk_gpu_queue *queue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   const bool tracing_enabled = PANVK_DEBUG(TRACE);
   struct panvk_desc_ringbuf *ringbuf = &queue->render_desc_ringbuf;

   panvk_pool_free_mem(&ringbuf->syncobj);

   if (dev->debug.decode_ctx && ringbuf->addr.dev) {
      pandecode_inject_free(dev->debug.decode_ctx, ringbuf->addr.dev,
                            ringbuf->size);
      if (!tracing_enabled)
         pandecode_inject_free(dev->debug.decode_ctx,
                               ringbuf->addr.dev + ringbuf->size,
                               ringbuf->size);
   }

   if (ringbuf->addr.dev && pan_kmod_dev_is_kbase(dev->kmod.dev)) {
      panvk_address_binding_report(dev, NULL, ringbuf->addr.dev, ringbuf->size,
                                   VK_DEVICE_ADDRESS_BINDING_TYPE_UNBIND_EXT);
      pan_kmod_kbase_unmap_repeated(ringbuf->bo, ringbuf->addr.dev, 2);
   } else if (ringbuf->addr.dev) {
      panvk_address_binding_report(dev, NULL, ringbuf->addr.dev, ringbuf->size,
                                   VK_DEVICE_ADDRESS_BINDING_TYPE_UNBIND_EXT);

      struct pan_kmod_vm_op op = {
         .type = PAN_KMOD_VM_OP_TYPE_UNMAP,
         .va = {
            .start = ringbuf->addr.dev,
            .size = ringbuf->size * (tracing_enabled ? 2 : 1),
         },
      };

      ASSERTED int ret =
         pan_kmod_vm_bind(dev->kmod.vm, PAN_KMOD_VM_OP_MODE_IMMEDIATE, &op, 1);
      assert(!ret);

      panvk_as_free(dev, ringbuf->addr.dev, ringbuf->size * 2);
   }

   if (ringbuf->addr.host) {
      ASSERTED int ret =
         os_munmap(ringbuf->addr.host, ringbuf->size);
      assert(!ret);
   }

   if (ringbuf->bo)
      panvk_g2_ledger_add(PANVK_G2_LEDGER_RING, -(int64_t)pan_kmod_bo_size(ringbuf->bo));
   pan_kmod_bo_put(ringbuf->bo);
}

static VkResult
init_render_desc_ringbuf(struct panvk_gpu_queue *queue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   const bool tracing_enabled = PANVK_DEBUG(TRACE);
   uint32_t flags = panvk_device_adjust_bo_flags(dev, PAN_KMOD_BO_FLAG_NO_MMAP);
   struct panvk_desc_ringbuf *ringbuf = &queue->render_desc_ringbuf;
   uint64_t dev_addr = 0;
   int ret;

   if (tracing_enabled) {
      ringbuf->size = debug_get_num_option("PANVK_DESC_TRACEBUF_SIZE",
                                           DEFAULT_DESC_TRACEBUF_SIZE);
      /* kbase cannot alias GPU-uncached memory (the two views below). */
      if (!pan_kmod_dev_is_kbase(dev->kmod.dev))
         flags |= PAN_KMOD_BO_FLAG_GPU_UNCACHED;
      assert(ringbuf->size > MIN_DESC_TRACEBUF_SIZE &&
             util_is_power_of_two_nonzero(ringbuf->size));
   } else {
      ringbuf->size = RENDER_DESC_RINGBUF_SIZE;
   }

   ringbuf->bo =
      pan_kmod_bo_alloc(dev->kmod.dev, dev->kmod.vm, ringbuf->size, flags);
   if (!ringbuf->bo)
      return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "Failed to create a descriptor ring buffer context");
   panvk_g2_ledger_add(PANVK_G2_LEDGER_RING, pan_kmod_bo_size(ringbuf->bo));

   if (!(flags & PAN_KMOD_BO_FLAG_NO_MMAP)) {
      ringbuf->addr.host = pan_kmod_bo_mmap(ringbuf->bo, PROT_READ | PROT_WRITE,
                                            MAP_SHARED, NULL);
      if (ringbuf->addr.host == MAP_FAILED)
         return panvk_errorf(dev, VK_ERROR_OUT_OF_HOST_MEMORY,
                             "Failed to CPU map ringbuf BO");
   }

   /* kbase assigns VAs itself: the two back-to-back views are one MEM_ALIAS region, placed at
    * the same alignment. */
   if (pan_kmod_dev_is_kbase(dev->kmod.dev)) {
      dev_addr = pan_kmod_kbase_bo_map_repeated(ringbuf->bo, 2,
                                                MIN2(ringbuf->size * 2, 2 * 1024 * 1024));
      if (!dev_addr)
         return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                             "Failed to map the descriptor ring buffer twice");
      ringbuf->addr.dev = dev_addr;
      panvk_address_binding_report(dev, NULL, ringbuf->addr.dev, ringbuf->size,
                                   VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT);
      goto init_syncobj;
   }

   /* We choose the alignment to guarantee that we won't ever cross a 4G
    * boundary when accessing the mapping. This way we can encode the wraparound
    * using 32-bit operations. */
   dev_addr = panvk_as_alloc(dev, PANVK_NO_EXEC_VA_HEAP, ringbuf->size * 2,
                             ringbuf->size * 2);

   if (!dev_addr)
      return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "Failed to allocate virtual address for ringbuf BO");

   struct pan_kmod_vm_op vm_ops[] = {
      {
         .type = PAN_KMOD_VM_OP_TYPE_MAP,
         .va = {
            .start = dev_addr,
            .size = ringbuf->size,
         },
         .map = {
            .bo = ringbuf->bo,
            .bo_offset = 0,
         },
      },
      {
         .type = PAN_KMOD_VM_OP_TYPE_MAP,
         .va = {
            .start = dev_addr + ringbuf->size,
            .size = ringbuf->size,
         },
         .map = {
            .bo = ringbuf->bo,
            .bo_offset = 0,
         },
      },
   };

   /* If tracing is enabled, we keep the second part of the mapping unmapped
    * to serve as a guard region. */
   ret = pan_kmod_vm_bind(dev->kmod.vm, PAN_KMOD_VM_OP_MODE_IMMEDIATE, vm_ops,
                          tracing_enabled ? 1 : ARRAY_SIZE(vm_ops));
   if (ret) {
      panvk_as_free(dev, dev_addr, ringbuf->size * 2);
      return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "Failed to GPU map ringbuf BO");
   }

   ringbuf->addr.dev = dev_addr;

   panvk_address_binding_report(dev, NULL, ringbuf->addr.dev, ringbuf->size,
                                VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT);

   if (dev->debug.decode_ctx) {
      pandecode_inject_mmap(dev->debug.decode_ctx, ringbuf->addr.dev,
                            ringbuf->addr.host, ringbuf->size, NULL);
      if (!tracing_enabled)
         pandecode_inject_mmap(dev->debug.decode_ctx,
                               ringbuf->addr.dev + ringbuf->size,
                               ringbuf->addr.host, ringbuf->size, NULL);
   }

init_syncobj:;
   struct panvk_pool_alloc_info alloc_info = {
      .size = sizeof(struct panvk_cs_sync32),
      .alignment = 64,
   };

   ringbuf->syncobj = panvk_pool_alloc_mem(&dev->mempools.sync, alloc_info);
   if (!panvk_priv_mem_check_alloc(ringbuf->syncobj))
      return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "Failed to create the render desc ringbuf context");

   panvk_priv_mem_write(ringbuf->syncobj, 0, struct panvk_cs_sync32, syncobj) {
      *syncobj = (struct panvk_cs_sync32){
         .seqno = RENDER_DESC_RINGBUF_SIZE,
      };
   }

   return VK_SUCCESS;
}

static void
finish_subqueue_tracing(struct panvk_gpu_queue *queue,
                        enum panvk_subqueue_id subqueue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   struct panvk_subqueue *subq = &queue->subqueues[subqueue];

   if (subq->tracebuf.addr.dev && !pan_kmod_dev_is_kbase(dev->kmod.dev)) {
      uint64_t pgsize = panvk_get_gpu_page_size(dev);

      panvk_address_binding_report(dev, NULL, subq->tracebuf.addr.dev,
                                   subq->tracebuf.size,
                                   VK_DEVICE_ADDRESS_BINDING_TYPE_UNBIND_EXT);

      pandecode_inject_free(dev->debug.decode_ctx, subq->tracebuf.addr.dev,
                            subq->tracebuf.size);

      struct pan_kmod_vm_op op = {
         .type = PAN_KMOD_VM_OP_TYPE_UNMAP,
         .va = {
            .start = subq->tracebuf.addr.dev,
            .size = subq->tracebuf.size,
         },
      };

      ASSERTED int ret =
         pan_kmod_vm_bind(dev->kmod.vm, PAN_KMOD_VM_OP_MODE_IMMEDIATE, &op, 1);
      assert(!ret);

      panvk_as_free(dev, subq->tracebuf.addr.dev, subq->tracebuf.size + pgsize);
   }

   if (subq->tracebuf.addr.host) {
      ASSERTED int ret =
         os_munmap(subq->tracebuf.addr.host, subq->tracebuf.size);
      assert(!ret);
   }

   pan_kmod_bo_put(subq->tracebuf.bo);

   vk_free(&dev->vk.alloc, subq->reg_file);
}

static VkResult
init_subqueue_tracing(struct panvk_gpu_queue *queue,
                      enum panvk_subqueue_id subqueue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   struct panvk_subqueue *subq = &queue->subqueues[subqueue];
   uint64_t dev_addr;

   if (!PANVK_DEBUG(TRACE))
      return VK_SUCCESS;

   subq->reg_file =
      vk_zalloc(&dev->vk.alloc, sizeof(uint32_t) * 256, sizeof(uint64_t),
                VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!subq->reg_file)
      return panvk_errorf(dev->vk.physical, VK_ERROR_OUT_OF_HOST_MEMORY,
                          "Failed to allocate reg file cache");

   subq->tracebuf.size = debug_get_num_option("PANVK_CS_TRACEBUF_SIZE",
                                              DEFAULT_CS_TRACEBUF_SIZE);
   assert(subq->tracebuf.size > MIN_CS_TRACEBUF_SIZE &&
          util_is_power_of_two_nonzero(subq->tracebuf.size));

   subq->tracebuf.bo =
      pan_kmod_bo_alloc(dev->kmod.dev, dev->kmod.vm, subq->tracebuf.size,
                        PAN_KMOD_BO_FLAG_GPU_UNCACHED);
   if (!subq->tracebuf.bo)
      return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "Failed to create a CS tracebuf");

   subq->tracebuf.addr.host = pan_kmod_bo_mmap(
      subq->tracebuf.bo, PROT_READ | PROT_WRITE, MAP_SHARED, NULL);
   if (subq->tracebuf.addr.host == MAP_FAILED) {
      subq->tracebuf.addr.host = NULL;
      return panvk_errorf(dev, VK_ERROR_OUT_OF_HOST_MEMORY,
                          "Failed to CPU map tracebuf");
   }

   /* kbase places the BO itself; no guard page there. */
   if (pan_kmod_dev_is_kbase(dev->kmod.dev)) {
      struct pan_kmod_vm_op op = {
         .type = PAN_KMOD_VM_OP_TYPE_MAP,
         .va = {.start = PAN_KMOD_VM_MAP_AUTO_VA, .size = subq->tracebuf.size},
         .map = {.bo = subq->tracebuf.bo},
      };
      if (pan_kmod_vm_bind(dev->kmod.vm, PAN_KMOD_VM_OP_MODE_IMMEDIATE, &op, 1))
         return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY, "Failed to map tracebuf");
      subq->tracebuf.addr.dev = op.va.start;
      if (dev->debug.decode_ctx)
         pandecode_inject_mmap(dev->debug.decode_ctx, subq->tracebuf.addr.dev,
                               subq->tracebuf.addr.host, subq->tracebuf.size, NULL);
      return VK_SUCCESS;
   }

   /* Add a guard page. */
   uint64_t pgsize = panvk_get_gpu_page_size(dev);
   dev_addr = panvk_as_alloc(dev, PANVK_NO_EXEC_VA_HEAP,
                             subq->tracebuf.size + pgsize, pgsize);

   if (!dev_addr)
      return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "Failed to allocate virtual address for tracebuf");

   struct pan_kmod_vm_op vm_op = {
      .type = PAN_KMOD_VM_OP_TYPE_MAP,
      .va = {
         .start = dev_addr,
         .size = subq->tracebuf.size,
      },
      .map = {
         .bo = subq->tracebuf.bo,
         .bo_offset = 0,
      },
   };

   /* If tracing is enabled, we keep the second part of the mapping unmapped
    * to serve as a guard region. */
   int ret =
      pan_kmod_vm_bind(dev->kmod.vm, PAN_KMOD_VM_OP_MODE_IMMEDIATE, &vm_op, 1);
   if (ret) {
      panvk_as_free(dev, dev_addr, subq->tracebuf.size + pgsize);
      return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "Failed to GPU map ringbuf BO");
   }

   subq->tracebuf.addr.dev = dev_addr;

   panvk_address_binding_report(dev, NULL, subq->tracebuf.addr.dev,
                                subq->tracebuf.size,
                                VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT);

   if (dev->debug.decode_ctx) {
      pandecode_inject_mmap(dev->debug.decode_ctx, subq->tracebuf.addr.dev,
                            subq->tracebuf.addr.host, subq->tracebuf.size,
                            NULL);
   }

   return VK_SUCCESS;
}

static void
finish_subqueue(struct panvk_gpu_queue *queue, enum panvk_subqueue_id subqueue)
{
   panvk_pool_free_mem(&queue->subqueues[subqueue].context);
   panvk_pool_free_mem(&queue->subqueues[subqueue].req_resource.buf);
   panvk_pool_free_mem(&queue->subqueues[subqueue].regs_save);
   finish_subqueue_tracing(queue, subqueue);
}

static VkResult
init_utrace(struct panvk_gpu_queue *queue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   const struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   VkResult result;

   const struct vk_sync_type *sync_type = phys_dev->sync_types[0];
   assert(sync_type && vk_sync_type_is_drm_syncobj(sync_type) &&
          (sync_type->features & VK_SYNC_FEATURE_TIMELINE));

   result = vk_sync_create(&dev->vk, sync_type, VK_SYNC_IS_TIMELINE, 0,
                           &queue->utrace.sync);
   if (result != VK_SUCCESS)
      return result;

   queue->utrace.next_value = 1;

   return VK_SUCCESS;
}

static uint32_t
get_resource_mask(enum panvk_subqueue_id subqueue)
{
   switch (subqueue) {
   case PANVK_SUBQUEUE_VERTEX_TILER:
#if PAN_ARCH == 15
      /* g2_run_fs_preamble(). The vendor driver's draw queue always has all three. */
      if (pan_g2_preamble() & 2)
         return CS_IDVS_RES | CS_TILER_RES | CS_COMPUTE_RES;
#endif
      return CS_IDVS_RES | CS_TILER_RES;
   case PANVK_SUBQUEUE_FRAGMENT:
      return CS_FRAG_RES;
   case PANVK_SUBQUEUE_COMPUTE:
      return CS_COMPUTE_RES;
   default:
      UNREACHABLE("Unknown subqueue");
   }
}

static VkResult
init_subqueue(struct panvk_gpu_queue *queue, enum panvk_subqueue_id subqueue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   struct panvk_subqueue *subq = &queue->subqueues[subqueue];
   const struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(queue->vk.base.device->physical);

   VkResult result = init_subqueue_tracing(queue, subqueue);
   if (result != VK_SUCCESS)
      return result;

   struct panvk_pool_alloc_info alloc_info;

   if (dev->dump_region_size[subqueue]) {
      alloc_info.size = dev->dump_region_size[subqueue];
      alloc_info.alignment = sizeof(uint32_t);
      subq->regs_save = panvk_pool_alloc_mem(&dev->mempools.rw, alloc_info);
      if (!panvk_priv_mem_check_alloc(subq->regs_save)) {
         return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                             "Failed to allocate register save area");
      }
   }

   /* When tracing is enabled, we want to use a non-cached pool, so can get
    * up-to-date context even if the CS crashed in the middle. */
   struct panvk_pool *mempool =
      PANVK_DEBUG(TRACE) ? &dev->mempools.rw_nc : &dev->mempools.rw;

   alloc_info.size = sizeof(uint64_t);
   alloc_info.alignment = 64;
   subq->req_resource.buf = panvk_pool_alloc_mem(mempool, alloc_info);
   if (!panvk_priv_mem_check_alloc(subq->req_resource.buf))
      return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "Failed to create a req_resource buffer");

   struct cs_builder b;
   const struct drm_panthor_csif_info *csif_info =
      panthor_kmod_get_csif_props(dev->kmod.dev);

   struct cs_buffer root_cs = {
      .cpu = panvk_priv_mem_host_addr(subq->req_resource.buf),
      .gpu = panvk_priv_mem_dev_addr(subq->req_resource.buf),
      .capacity = 1,
   };
   struct cs_builder_conf conf = {
      .nr_registers = csif_info->cs_reg_count,
      .nr_kernel_registers = MAX2(csif_info->unpreserved_cs_reg_count, 4),
      .ls_sb_slot = SB_ID(LS),
   };

   cs_builder_init(&b, &conf, root_cs);
   cs_req_res(&b, get_resource_mask(subqueue));
   cs_end(&b);
   assert(cs_is_valid(&b));
   subq->req_resource.cs_buffer_size = cs_root_chunk_size(&b);
   subq->req_resource.cs_buffer_addr = cs_root_chunk_gpu_addr(&b);
   cs_builder_fini(&b);
   panvk_priv_mem_flush(subq->req_resource.buf, 0,
                        subq->req_resource.cs_buffer_size);

   alloc_info.size = sizeof(struct panvk_cs_subqueue_context);
   alloc_info.alignment = 64;

   subq->context = panvk_pool_alloc_mem(mempool, alloc_info);
   if (!panvk_priv_mem_check_alloc(subq->context))
      return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "Failed to create a queue context");

   panvk_priv_mem_write(subq->context, 0, struct panvk_cs_subqueue_context,
                        cs_ctx) {
      *cs_ctx = (struct panvk_cs_subqueue_context){
         .syncobjs = panvk_priv_mem_dev_addr(queue->syncobjs),
         .debug.tracebuf.cs = subq->tracebuf.addr.dev,
#if PAN_ARCH == 10
         /* On the VT/COMPUTE queue, the first iter_sb will skipped since
          * cs_next_iter_sb() is called before the first use, but that's okay,
          * because the next slot will be equally free, and the skipped one will
          * be re-used at some point.
          * On the fragment queue, we increment the iterator when the
          * FINISH_FRAGMENT job is issued, which is why we need this value
          * to point to a valid+free scoreboard from the start.
          */
         .iter_sb = SB_ITER(0),
#endif
         .reg_dump_addr = panvk_priv_mem_dev_addr(subq->regs_save),
      };

      if (subqueue != PANVK_SUBQUEUE_COMPUTE) {
         cs_ctx->render.tiler_heap =
            panvk_priv_mem_dev_addr(queue->tiler_heap.desc);
         /* Our geometry buffer comes 4k after the tiler heap, and we encode the
          * size in the lower 12 bits so the address can be copied directly
          * to the tiler descriptors. */
         cs_ctx->render.geom_buf =
            (cs_ctx->render.tiler_heap + 4096) | (PANVK_GEOM_BUF_SIZE >> 12);

         /* Initialize the ringbuf */
         cs_ctx->render.desc_ringbuf = (struct panvk_cs_desc_ringbuf){
            .syncobj =
               panvk_priv_mem_dev_addr(queue->render_desc_ringbuf.syncobj),
            .ptr = queue->render_desc_ringbuf.addr.dev,
            .pos = 0,
         };
      }

      if (subqueue == PANVK_SUBQUEUE_FRAGMENT) {
         /* The tiler OOM exception handler is registered to the fragment
          * queue, so the scratch FBD buffer is only needed there. We leave
          * it to NULL on other queues to make sure any attempt to access it
          * results in a NULL deref that can be caught.
          */
         cs_ctx->tiler_oom_ctx.ir_scratch_fbd_ptr =
            panvk_priv_mem_dev_addr(queue->tiler_heap.oom_fbd);
      }
   }

   /* We use the geometry buffer for our temporary CS buffer. */
   root_cs = (struct cs_buffer){
      .cpu = panvk_priv_mem_host_addr(queue->tiler_heap.desc) + 4096,
      .gpu = panvk_priv_mem_dev_addr(queue->tiler_heap.desc) + 4096,
      .capacity = 64 * 1024 / sizeof(uint64_t),
   };
   conf = (struct cs_builder_conf){
      .nr_registers = csif_info->cs_reg_count,
      .nr_kernel_registers = MAX2(csif_info->unpreserved_cs_reg_count, 4),
      .ls_sb_slot = SB_ID(LS),
   };

   assert(panvk_priv_mem_dev_addr(queue->tiler_heap.desc) != 0);

   cs_builder_init(&b, &conf, root_cs);
   /* Pass the context. */
   cs_move64_to(&b, cs_subqueue_ctx_reg(&b),
                panvk_priv_mem_dev_addr(subq->context));

   /* Intialize scoreboard slots used for asynchronous operations. */
#if PAN_ARCH >= 11
   cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_SEL_ENDPOINT, SB_ITER(0));
   cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_MASK_WAIT, SB_WAIT_ITER(0));
   cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_SEL_OTHER, SB_ID(LS));
   cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_SEL_DEFERRED,
                      SB_ID(DEFERRED_SYNC));
   cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_MASK_STREAM,
                      dev->csf.sb.all_iters_mask & ~SB_WAIT_ITER(0));
#else
   cs_set_scoreboard_entry(&b, SB_ITER(0), SB_ID(LS));
#endif

   /* We do greater than test on sync objects, and given the reference seqno
    * registers are all zero at init time, we need to initialize all syncobjs
    * with a seqno of one. */
   panvk_priv_mem_write(queue->syncobjs,
                        subqueue * sizeof(struct panvk_cs_sync64),
                        struct panvk_cs_sync64, syncobj) {
      syncobj->seqno = 1;
   }

   if (subqueue != PANVK_SUBQUEUE_COMPUTE) {
      struct cs_index heap_ctx_addr = cs_scratch_reg64(&b, 0);

      /* Pre-set the heap context on the vertex-tiler/fragment queues. */
      cs_move64_to(&b, heap_ctx_addr, queue->tiler_heap.context.dev_addr);
      cs_heap_set(&b, heap_ctx_addr);
   }
   cs_end(&b);

   assert(cs_is_valid(&b));

   panvk_priv_mem_flush(queue->tiler_heap.desc, 4096, cs_root_chunk_size(&b));

   if (queue->kbase_group) {
      const struct pan_kmod_kbase_cs_call call = {
         .queue = subqueue,
         .size = cs_root_chunk_size(&b),
         .addr = cs_root_chunk_gpu_addr(&b),
      };
      cs_builder_fini(&b);
      const uint64_t seq =
         pan_kmod_kbase_csf_submit(queue->kbase_group, &call, 1, 0, 0, false, NULL, NULL);
      if (!seq || !pan_kmod_kbase_csf_wait(queue->kbase_group, seq, INT64_MAX) ||
          pan_kmod_kbase_csf_group_faulted(queue->kbase_group))
         return panvk_errorf(dev->vk.physical, VK_ERROR_INITIALIZATION_FAILED,
                             "Failed to initialize subqueue %d", subqueue);
      return VK_SUCCESS;
   }

   struct drm_panthor_sync_op syncop = {
      .flags =
         DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ | DRM_PANTHOR_SYNC_OP_SIGNAL,
      .handle = queue->syncobj_handle,
      .timeline_value = 0,
   };
   struct drm_panthor_queue_submit qsubmit = {
      .queue_index = subqueue,
      .stream_size = cs_root_chunk_size(&b),
      .stream_addr = cs_root_chunk_gpu_addr(&b),
      .latest_flush = panthor_kmod_get_flush_id(dev->kmod.dev),
      .syncs = DRM_PANTHOR_OBJ_ARRAY(1, &syncop),
   };
   struct drm_panthor_group_submit gsubmit = {
      .group_handle = queue->group_handle,
      .queue_submits = DRM_PANTHOR_OBJ_ARRAY(1, &qsubmit),
   };

   cs_builder_fini(&b);

   pan_kmod_flush_bo_map_syncs(dev->kmod.dev);

   int ret = pan_kmod_ioctl(dev->drm_fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT,
                            &gsubmit);
   if (ret)
      return panvk_errorf(dev->vk.physical, VK_ERROR_INITIALIZATION_FAILED,
                          "Failed to initialized subqueue: %m");

   ret = pan_kmod_sync_wait(dev->kmod.dev, &queue->syncobj_handle, 1, INT64_MAX, 0,
                            NULL);
   if (ret)
      return panvk_errorf(dev->vk.physical, VK_ERROR_INITIALIZATION_FAILED,
                          "SyncobjWait failed: %m");

   pan_kmod_sync_reset(dev->kmod.dev, &queue->syncobj_handle, 1);

   if (PANVK_DEBUG(TRACE)) {
      pandecode_user_msg(dev->debug.decode_ctx, "Init subqueue %d binary\n\n",
                         subqueue);
      pandecode_cs_binary(dev->debug.decode_ctx, qsubmit.stream_addr,
                          qsubmit.stream_size,
                          phys_dev->kmod.dev->props.gpu_id);
   }

   return VK_SUCCESS;
}

static void
cleanup_queue(struct panvk_gpu_queue *queue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++)
      finish_subqueue(queue, i);

   if (queue->utrace.sync)
      vk_sync_destroy(&dev->vk, queue->utrace.sync);

   finish_render_desc_ringbuf(queue);

   panvk_pool_free_mem(&queue->syncobjs);
}

static VkResult
init_queue(struct panvk_gpu_queue *queue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   VkResult result;

   struct panvk_pool_alloc_info alloc_info = {
      .size =
         ALIGN_POT(sizeof(struct panvk_cs_sync64), 64) * PANVK_SUBQUEUE_COUNT,
      .alignment = 64,
   };

   queue->syncobjs = panvk_pool_alloc_mem(&dev->mempools.sync, alloc_info);
   if (!panvk_priv_mem_check_alloc(queue->syncobjs))
      return panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "Failed to allocate subqueue sync objects");

   result = init_render_desc_ringbuf(queue);
   if (result != VK_SUCCESS)
      goto err_cleanup_queue;

   if (!queue->kbase_group) {
      result = init_utrace(queue);
      if (result != VK_SUCCESS)
         goto err_cleanup_queue;
   }

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      result = init_subqueue(queue, i);
      if (result != VK_SUCCESS)
         goto err_cleanup_queue;
   }

   if (PANVK_DEBUG(TRACE))
      pandecode_next_frame(dev->debug.decode_ctx);

   return VK_SUCCESS;

err_cleanup_queue:
   cleanup_queue(queue);
   return result;
}

static bool
presents_for_itself(const struct panvk_device *dev)
{
   const char *engine = dev->vk.physical->instance->app_info.engine_name;
   return dev->vk.enabled_extensions.KHR_swapchain && !(engine && strstr(engine, "zink"));
}

/* A program that shows other programs' buffers: it imports images from outside Vulkan and has no
 * swapchain of its own (gamescope, wlroots), or it is Xwayland, which goes through zink. */
static bool
is_display_server(const struct panvk_device *dev)
{
   const struct vk_device_extension_table *ext = &dev->vk.enabled_extensions;
   const struct vk_app_info *app = &dev->vk.physical->instance->app_info;

   if (app->engine_name && strstr(app->engine_name, "zink"))
      return app->app_name && !strcmp(app->app_name, "Xwayland");
   return !ext->KHR_swapchain && ext->EXT_external_memory_dma_buf &&
          ext->EXT_image_drm_format_modifier && ext->EXT_queue_family_foreign;
}

static VkResult
create_group(struct panvk_gpu_queue *queue,
             enum drm_panthor_group_priority group_priority, bool asked,
             uint32_t shader_core_count)
{
   const struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   const struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(queue->vk.base.device->physical);

   struct drm_panthor_queue_create qc[] = {
      [PANVK_SUBQUEUE_VERTEX_TILER] =
         {
            .priority = 1,
            .ringbuf_size = 64 * 1024,
         },
      [PANVK_SUBQUEUE_FRAGMENT] =
         {
            .priority = 1,
            .ringbuf_size = 64 * 1024,
         },
      [PANVK_SUBQUEUE_COMPUTE] =
         {
            .priority = 1,
            .ringbuf_size = 64 * 1024,
         },
   };

   uint8_t max_compute_cores = util_bitcount64(phys_dev->compute_core_mask);
   uint8_t max_fragment_cores = util_bitcount64(phys_dev->fragment_core_mask);

   if (shader_core_count) {
      max_compute_cores = MIN2(shader_core_count, max_compute_cores);
      max_fragment_cores = MIN2(shader_core_count, max_fragment_cores);
   }

   if (pan_kmod_dev_is_kbase(dev->kmod.dev)) {
      static const uint8_t kbase_prio[] = {
         [PANTHOR_GROUP_PRIORITY_LOW] = PAN_KMOD_KBASE_CSF_PRIORITY_LOW,
         [PANTHOR_GROUP_PRIORITY_MEDIUM] = PAN_KMOD_KBASE_CSF_PRIORITY_MEDIUM,
         [PANTHOR_GROUP_PRIORITY_HIGH] = PAN_KMOD_KBASE_CSF_PRIORITY_HIGH,
         [PANTHOR_GROUP_PRIORITY_REALTIME] = PAN_KMOD_KBASE_CSF_PRIORITY_REALTIME,
      };
      const int64_t prio_override = debug_get_option_kbase_group_priority();
      const bool raise = prio_override == 3 && !asked && is_display_server(dev);
      pan_kmod_kbase_csf_keep_awake_queue(debug_get_option_g2_prewake() > 0);
      if (prio_override == 3 && !asked && presents_for_itself(dev))
         group_priority = PANTHOR_GROUP_PRIORITY_LOW;
      /* The kernel may refuse high, so try it first and then go on as usual. */
      if (raise)
         queue->kbase_group = pan_kmod_kbase_csf_group_create(
            dev->kmod.dev, PANVK_SUBQUEUE_COUNT, phys_dev->compute_core_mask,
            phys_dev->fragment_core_mask, max_compute_cores, max_fragment_cores,
            PAN_KMOD_KBASE_CSF_PRIORITY_HIGH);
      if (!queue->kbase_group)
         queue->kbase_group = pan_kmod_kbase_csf_group_create(
            dev->kmod.dev, PANVK_SUBQUEUE_COUNT, phys_dev->compute_core_mask,
            phys_dev->fragment_core_mask, max_compute_cores, max_fragment_cores,
            prio_override >= 0 && prio_override <= 2 ? prio_override : kbase_prio[group_priority]);
      if (!queue->kbase_group)
         return panvk_errorf(dev,
                             group_priority == PANTHOR_GROUP_PRIORITY_HIGH
                                ? VK_ERROR_NOT_PERMITTED_KHR
                                : VK_ERROR_INITIALIZATION_FAILED,
                             "Failed to create a scheduling group");
      return VK_SUCCESS;
   }

   struct drm_panthor_group_create gc = {
      .compute_core_mask = phys_dev->compute_core_mask,
      .fragment_core_mask = phys_dev->fragment_core_mask,
      .tiler_core_mask = 1,
      .max_compute_cores = max_compute_cores,
      .max_fragment_cores = max_fragment_cores,
      .max_tiler_cores = 1,
      .priority = group_priority,
      .queues = DRM_PANTHOR_OBJ_ARRAY(ARRAY_SIZE(qc), qc),
      .vm_id = pan_kmod_vm_handle(dev->kmod.vm),
   };

   int ret = pan_kmod_ioctl(dev->drm_fd, DRM_IOCTL_PANTHOR_GROUP_CREATE, &gc);
   if (ret)
      return panvk_errorf(dev, VK_ERROR_INITIALIZATION_FAILED,
                          "Failed to create a scheduling group");

   queue->group_handle = gc.group_handle;
   return VK_SUCCESS;
}

static void
destroy_group(struct panvk_gpu_queue *queue)
{
   const struct panvk_device *dev = to_panvk_device(queue->vk.base.device);

   if (queue->kbase_group) {
      pan_kmod_kbase_csf_group_destroy(queue->kbase_group);
      queue->kbase_group = NULL;
      return;
   }

   struct drm_panthor_group_destroy gd = {
      .group_handle = queue->group_handle,
   };

   ASSERTED int ret =
      pan_kmod_ioctl(dev->drm_fd, DRM_IOCTL_PANTHOR_GROUP_DESTROY, &gd);
   assert(!ret);
}

static VkResult
init_tiler(struct panvk_gpu_queue *queue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   const struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   struct panvk_tiler_heap *tiler_heap = &queue->tiler_heap;
   VkResult result;

   /* We allocate the tiler heap descriptor and geometry buffer in one go,
    * so we can pass it through a single 64-bit register to the VERTEX_TILER
    * command streams. */
   struct panvk_pool_alloc_info alloc_info = {
      .size = PANVK_GEOM_BUF_SIZE + 4096,
      .alignment = 4096,
   };

   tiler_heap->desc = panvk_pool_alloc_mem(&dev->mempools.rw, alloc_info);
   if (!panvk_priv_mem_check_alloc(tiler_heap->desc)) {
      result = panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                            "Failed to create a tiler heap context");
      goto err_free_desc;
   }

   tiler_heap->chunk_size = phys_dev->csf.tiler.chunk_size;

   alloc_info.size = get_fbd_size(true, MAX_RTS);
#if PAN_ARCH >= 14
   const unsigned fbds_alignment = alignof(struct panvk_fb_layer_state);
#else
   const unsigned fbds_alignment = pan_alignment(FRAMEBUFFER);
#endif
   alloc_info.alignment = fbds_alignment;
   tiler_heap->oom_fbd = panvk_pool_alloc_mem(&dev->mempools.rw, alloc_info);
   if (!panvk_priv_mem_check_alloc(tiler_heap->oom_fbd)) {
      result = panvk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                            "Failed to create a scratch FBD");
      goto err_free_desc;
   }

   if (pan_kmod_dev_is_kbase(dev->kmod.dev)) {
      uint64_t first_chunk;
      if (!pan_kmod_kbase_csf_tiler_heap_create(
             dev->kmod.dev, tiler_heap->chunk_size, phys_dev->csf.tiler.initial_chunks,
             phys_dev->csf.tiler.max_chunks, 65535, &tiler_heap->context.dev_addr,
             &first_chunk)) {
         result = panvk_errorf(dev, VK_ERROR_INITIALIZATION_FAILED,
                               "Failed to create a tiler heap context");
         goto err_free_desc;
      }
      tiler_heap->context.handle = 0;

      panvk_priv_mem_write_desc(tiler_heap->desc, 0, TILER_HEAP, cfg) {
         cfg.size = tiler_heap->chunk_size;
         cfg.base = first_chunk;
         cfg.bottom = cfg.base + 64;
         cfg.top = cfg.base + cfg.size;
      }
      return VK_SUCCESS;
   }

   struct drm_panthor_tiler_heap_create thc = {
      .vm_id = pan_kmod_vm_handle(dev->kmod.vm),
      .chunk_size = tiler_heap->chunk_size,
      .initial_chunk_count = phys_dev->csf.tiler.initial_chunks,
      .max_chunks = phys_dev->csf.tiler.max_chunks,
      .target_in_flight = 65535,
   };

   int ret = pan_kmod_ioctl(dev->drm_fd, DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE,
                            &thc);
   if (ret) {
      result = panvk_errorf(dev, VK_ERROR_INITIALIZATION_FAILED,
                            "Failed to create a tiler heap context");
      goto err_free_desc;
   }

   tiler_heap->context.handle = thc.handle;
   tiler_heap->context.dev_addr = thc.tiler_heap_ctx_gpu_va;

   panvk_priv_mem_write_desc(tiler_heap->desc, 0, TILER_HEAP, cfg) {
      cfg.size = tiler_heap->chunk_size;
      cfg.base = thc.first_heap_chunk_gpu_va;
      cfg.bottom = cfg.base + 64;
      cfg.top = cfg.base + cfg.size;
   }

   return VK_SUCCESS;

err_free_desc:
   panvk_pool_free_mem(&tiler_heap->desc);
   panvk_pool_free_mem(&tiler_heap->oom_fbd);
   return result;
}

static void
cleanup_tiler(struct panvk_gpu_queue *queue)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   struct panvk_tiler_heap *tiler_heap = &queue->tiler_heap;

   if (pan_kmod_dev_is_kbase(dev->kmod.dev)) {
      pan_kmod_kbase_csf_tiler_heap_destroy(dev->kmod.dev, tiler_heap->context.dev_addr);
   } else {
      struct drm_panthor_tiler_heap_destroy thd = {
         .handle = tiler_heap->context.handle,
      };
      ASSERTED int ret =
         pan_kmod_ioctl(dev->drm_fd, DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY, &thd);
      assert(!ret);
   }

   panvk_pool_free_mem(&tiler_heap->desc);
   panvk_pool_free_mem(&tiler_heap->oom_fbd);
}

struct panvk_queue_submit {
   const struct panvk_physical_device *phys_dev;
   struct panvk_device *dev;
   struct panvk_gpu_queue *queue;

   bool process_utrace;
   bool force_sync;

   uint32_t qsubmit_count;
   uint32_t wait_queue_mask;
   uint32_t signal_queue_mask;
   uint32_t req_resource_subqueue_mask;

   struct drm_panthor_queue_submit *qsubmits;
   struct drm_panthor_sync_op *wait_ops;
   struct drm_panthor_sync_op *signal_ops;

   struct {
      uint32_t queue_mask;
      enum panvk_subqueue_id first_subqueue;
      enum panvk_subqueue_id last_subqueue;
      bool needs_clone;
      const struct u_trace *last_ut;
      struct panvk_utrace_flush_data *data_storage;

      struct panvk_utrace_flush_data *data[PANVK_SUBQUEUE_COUNT];
   } utrace;
};

struct panvk_queue_submit_stack_storage {
   struct drm_panthor_queue_submit qsubmits[8];
   struct drm_panthor_sync_op syncops[8];
};

static void
panvk_queue_submit_init(struct panvk_queue_submit *submit,
                        struct vk_queue *vk_queue)
{
   PAN_TRACE_FUNC(PAN_TRACE_VK_CSF);
   struct vk_device *vk_dev = vk_queue->base.device;

   *submit = (struct panvk_queue_submit){
      .phys_dev = to_panvk_physical_device(vk_dev->physical),
      .dev = to_panvk_device(vk_dev),
      .queue = container_of(vk_queue, struct panvk_gpu_queue, vk),
   };

   submit->process_utrace =
      u_trace_should_process(&submit->dev->utrace.utctx) &&
      submit->phys_dev->kmod.dev->props.timestamp_frequency;

   submit->force_sync = PANVK_DEBUG(TRACE) || PANVK_DEBUG(SYNC);
}

static VkResult
panvk_queue_submit_init_storage(
   struct panvk_queue_submit *submit, const struct vk_queue_submit *vk_submit,
   struct panvk_queue_submit_stack_storage *stack_storage)
{
   PAN_TRACE_FUNC(PAN_TRACE_VK_CSF);
   submit->utrace.first_subqueue = PANVK_SUBQUEUE_COUNT;
   VkPipelineStageFlags2 cmd_stage_mask = VK_PIPELINE_STAGE_2_NONE;
   for (uint32_t i = 0; i < vk_submit->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf = container_of(
         vk_submit->command_buffers[i], struct panvk_cmd_buffer, vk);

      for (uint32_t j = 0; j < ARRAY_SIZE(cmdbuf->state.cs); j++) {
         struct cs_builder *b = panvk_get_cs_builder(cmdbuf, j);
         assert(cs_is_valid(b));
         if (cs_is_empty(b))
            continue;

         cmd_stage_mask |= panvk_get_subqueue_stages(j);
         submit->qsubmit_count++;

         struct panvk_subqueue *subq = &submit->queue->subqueues[j];
         /* If we need a resource the subqueue has not requested yet. */
         if (b->req_resource_mask & (~subq->req_resource.mask)) {
            /* Ensure we do not need a resource not expected for this subqueue. */
            assert(!(b->req_resource_mask & (~get_resource_mask(j))));
            submit->qsubmit_count++;
            submit->req_resource_subqueue_mask |= BITFIELD_BIT(j);
            subq->req_resource.mask = get_resource_mask(j);
         }

         struct u_trace *ut = &cmdbuf->utrace.uts[j];
         if (submit->process_utrace && u_trace_has_points(ut)) {
            submit->utrace.queue_mask |= BITFIELD_BIT(j);
            if (submit->utrace.first_subqueue == PANVK_SUBQUEUE_COUNT)
               submit->utrace.first_subqueue = j;
            submit->utrace.last_subqueue = j;
            submit->utrace.last_ut = ut;

            if (!(cmdbuf->flags &
                  VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT)) {
               /* we will follow the user cs with a timestamp copy cs */
               submit->qsubmit_count++;
               submit->utrace.needs_clone = true;
            }
         }
      }
   }

   /* wait_stages_mask is pipeline stages which limit
    * the second synchronization scope of a semaphore wait operation */
   VkPipelineStageFlags2 wait_stages_mask = cmd_stage_mask;
   for (uint32_t i = 0; i < vk_submit->wait_count; i++) {
      wait_stages_mask |= vk_submit->waits[i].stage_mask;
   }

   /* signal_stages_mask is pipeline stages which limit
    * the first synchronization scope of a semaphore signal operation */
   VkPipelineStageFlags2 signal_stages_mask = cmd_stage_mask;
   for (uint32_t i = 0; i < vk_submit->signal_count; i++) {
      signal_stages_mask |= vk_submit->signals[i].stage_mask;
   }

   /* if there is no cs in any subqueue */
   if (cmd_stage_mask == VK_PIPELINE_STAGE_2_NONE) {
      /* signal stage mask is TOP_OF_PIPE/NONE, signal immediately */
      if (signal_stages_mask == VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT ||
          signal_stages_mask == VK_PIPELINE_STAGE_2_NONE) {
         signal_stages_mask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
      }

      /* wait stage mask is BOTTOM_OF_PIPE/NONE, wait deferred */
      if (wait_stages_mask == VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT ||
          wait_stages_mask == VK_PIPELINE_STAGE_2_NONE) {
         wait_stages_mask = panvk_get_subqueue_stages(PANVK_SUBQUEUE_FRAGMENT) |
                            panvk_get_subqueue_stages(PANVK_SUBQUEUE_COMPUTE);
      }
   }

   submit->wait_queue_mask =
      vk_stages_to_subqueue_mask(wait_stages_mask, SYNC_SCOPE_SECOND);

   submit->signal_queue_mask =
      vk_stages_to_subqueue_mask(signal_stages_mask, SYNC_SCOPE_FIRST) |
      submit->utrace.queue_mask;

   /* Signal all subqueues if force_sync */
   if (submit->force_sync) {
      submit->signal_queue_mask |= BITFIELD_MASK(PANVK_SUBQUEUE_COUNT);
   }

   uint32_t syncop_count = 0;

   /* We add sync-only queue submits to place our wait/signal operations. */
   submit->qsubmit_count += util_bitcount(submit->wait_queue_mask);
   syncop_count += vk_submit->wait_count;

   submit->qsubmit_count += util_bitcount(submit->signal_queue_mask);
   syncop_count += util_bitcount(submit->signal_queue_mask);

   submit->qsubmits =
      submit->qsubmit_count <= ARRAY_SIZE(stack_storage->qsubmits)
         ? stack_storage->qsubmits
         : malloc(sizeof(*submit->qsubmits) * submit->qsubmit_count);
   if (!submit->qsubmits)
      return panvk_error(submit->dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   submit->wait_ops = syncop_count <= ARRAY_SIZE(stack_storage->syncops)
                         ? stack_storage->syncops
                         : malloc(sizeof(*submit->wait_ops) * syncop_count);
   if (!submit->wait_ops)
      return panvk_error(submit->dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   submit->signal_ops = submit->wait_ops + vk_submit->wait_count;

   /* reset so that we can initialize submit->qsubmits incrementally */
   submit->qsubmit_count = 0;

   if (submit->utrace.queue_mask) {
      submit->utrace.data_storage =
         malloc(sizeof(*submit->utrace.data_storage) *
                util_bitcount(submit->utrace.queue_mask));
      if (!submit->utrace.data_storage)
         return panvk_error(submit->dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   return VK_SUCCESS;
}

static void
panvk_queue_submit_cleanup_storage(
   struct panvk_queue_submit *submit,
   const struct panvk_queue_submit_stack_storage *stack_storage)
{
   if (submit->qsubmits != stack_storage->qsubmits)
      free(submit->qsubmits);
   if (submit->wait_ops != stack_storage->syncops)
      free(submit->wait_ops);

   /* either no utrace flush data or the data has been transferred to u_trace */
   assert(!submit->utrace.data_storage);
}

static void
panvk_queue_submit_init_utrace(struct panvk_queue_submit *submit,
                               const struct vk_queue_submit *vk_submit)
{
   PAN_TRACE_FUNC(PAN_TRACE_VK_CSF);

   if (!submit->utrace.queue_mask)
      return;

   /* u_trace_context processes trace events in order.  We want to make sure
    * it waits for the timestamp writes before processing the first event and
    * it can free the flush data after processing the last event.
    */
   struct panvk_utrace_flush_data *next = submit->utrace.data_storage;
   submit->utrace.data[submit->utrace.last_subqueue] = next++;
   submit->utrace.data[submit->utrace.last_subqueue]->free_self = true;

   u_foreach_bit(i, submit->utrace.queue_mask) {
      if (i != submit->utrace.last_subqueue)
         submit->utrace.data[i] = next++;

      const bool wait = i == submit->utrace.first_subqueue;
      *submit->utrace.data[i] = (struct panvk_utrace_flush_data){
         .subqueue = i,
         .sync = wait ? submit->queue->utrace.sync : NULL,
         .wait_value = wait ? submit->queue->utrace.next_value : 0,
         .free_self = false,
      };
   }
}

static void
panvk_queue_submit_init_req_resource(struct panvk_queue_submit *submit)
{
   if (!submit->req_resource_subqueue_mask)
      return;

   struct panvk_device *dev = submit->dev;
   uint32_t flush_id = panthor_kmod_get_flush_id(dev->kmod.dev);

   u_foreach_bit(i, submit->req_resource_subqueue_mask) {
      struct panvk_subqueue *subq = &submit->queue->subqueues[i];
      submit->qsubmits[submit->qsubmit_count++] =
         (struct drm_panthor_queue_submit){
            .queue_index = i,
            .stream_size = subq->req_resource.cs_buffer_size,
            .stream_addr = subq->req_resource.cs_buffer_addr,
            .latest_flush = flush_id,
         };
   }
}

static void
panvk_queue_submit_init_waits(struct panvk_queue_submit *submit,
                              const struct vk_queue_submit *vk_submit)
{
   PAN_TRACE_FUNC(PAN_TRACE_VK_CSF);
   if (!submit->wait_queue_mask)
      return;

   for (uint32_t i = 0; i < vk_submit->wait_count; i++) {
      const struct vk_sync_wait *wait = &vk_submit->waits[i];
      const struct vk_drm_syncobj *syncobj = vk_sync_as_drm_syncobj(wait->sync);
      assert(syncobj);

      submit->wait_ops[i] = (struct drm_panthor_sync_op){
         .flags = (syncobj->base.flags & VK_SYNC_IS_TIMELINE
                      ? DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ
                      : DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ) |
                  DRM_PANTHOR_SYNC_OP_WAIT,
         .handle = syncobj->syncobj,
         .timeline_value = wait->wait_value,
      };
   }

   u_foreach_bit(i, submit->wait_queue_mask) {
      submit->qsubmits[submit->qsubmit_count++] =
         (struct drm_panthor_queue_submit){
            .queue_index = i,
            .syncs =
               DRM_PANTHOR_OBJ_ARRAY(vk_submit->wait_count, submit->wait_ops),
         };
   }
}

static void
panvk_queue_submit_init_cmdbufs(struct panvk_queue_submit *submit,
                                const struct vk_queue_submit *vk_submit)
{
   PAN_TRACE_FUNC(PAN_TRACE_VK_CSF);
   struct panvk_device *dev = submit->dev;

   for (uint32_t i = 0; i < vk_submit->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf = container_of(
         vk_submit->command_buffers[i], struct panvk_cmd_buffer, vk);

      uint32_t flush_id = panthor_kmod_get_flush_id(dev->kmod.dev);

      for (uint32_t j = 0; j < ARRAY_SIZE(cmdbuf->state.cs); j++) {
         struct cs_builder *b = panvk_get_cs_builder(cmdbuf, j);
         if (cs_is_empty(b))
            continue;

         submit->qsubmits[submit->qsubmit_count++] =
            (struct drm_panthor_queue_submit){
               .queue_index = j,
               .stream_size = cs_root_chunk_size(b),
               .stream_addr = cs_root_chunk_gpu_addr(b),
               .latest_flush = flush_id,
            };
      }

      if (util_bitcount(submit->utrace.queue_mask) > 0)
         flush_id = panthor_kmod_get_flush_id(dev->kmod.dev);

      u_foreach_bit(j, submit->utrace.queue_mask) {
         struct u_trace *ut = &cmdbuf->utrace.uts[j];

         if (!u_trace_has_points(ut))
            continue;

         /* The last subqueue frees the flush data itself. */
         bool free_data = ut == submit->utrace.last_ut;

         struct u_trace clone_ut;
         if (!(cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT)) {
            u_trace_init(&clone_ut, &dev->utrace.utctx);
            /* For every sq, the cs buffer needs to be freed. */
            free_data = true;

            /* The clone CS builder allocates all of its chunks (including the
             * root) from the utrace copy heap via alloc_clone_cs_buffer(). */
            struct panvk_utrace_clone_cs_ctx clone_ctx = {
               .dev = dev,
            };
            util_dynarray_init(&clone_ctx.cs_bufs, NULL);
            struct cs_builder clone_builder;
            panvk_per_arch(utrace_clone_init_builder)(&clone_builder, dev,
                                                      &clone_ctx);

            u_trace_clone_append(
               u_trace_begin_iterator(ut), u_trace_end_iterator(ut), &clone_ut,
               &clone_builder, panvk_per_arch(utrace_copy_buffer));

            panvk_per_arch(utrace_clone_finish_builder)(&clone_builder);

            submit->utrace.data[j]->clone_cs_bufs = clone_ctx.cs_bufs;

            /* A mid-build overflow allocation failure leaves the builder
             * invalid; flush the original instead of submitting a broken CS. */
            if (!cs_is_valid(&clone_builder)) {
               mesa_loge("utrace: clone CS builder invalid (allocation failed "
                         "mid-build); dropping trace for this submit");
               u_trace_fini(&clone_ut);
            } else {
               submit->qsubmits[submit->qsubmit_count++] =
                  (struct drm_panthor_queue_submit){
                     .queue_index = j,
                     .stream_size = cs_root_chunk_size(&clone_builder),
                     .stream_addr = cs_root_chunk_gpu_addr(&clone_builder),
                     .latest_flush = flush_id,
                  };

               ut = &clone_ut;
            }
         }

         u_trace_flush(ut, submit->utrace.data[j], dev->vk.current_frame,
                       free_data);
      }
   }

   /* we've transferred the data ownership to utrace, if any */
   submit->utrace.data_storage = NULL;
}

static void
panvk_queue_submit_init_signals(struct panvk_queue_submit *submit,
                                const struct vk_queue_submit *vk_submit)
{
   PAN_TRACE_FUNC(PAN_TRACE_VK_CSF);
   struct panvk_gpu_queue *queue = submit->queue;

   uint32_t signal_op = 0;
   u_foreach_bit(i, submit->signal_queue_mask) {
      submit->signal_ops[signal_op] = (struct drm_panthor_sync_op){
         .flags = DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ |
                  DRM_PANTHOR_SYNC_OP_SIGNAL,
         .handle = queue->syncobj_handle,
         .timeline_value = signal_op + 1,
      };

      submit->qsubmits[submit->qsubmit_count++] =
         (struct drm_panthor_queue_submit){
            .queue_index = i,
            .syncs = DRM_PANTHOR_OBJ_ARRAY(1, &submit->signal_ops[signal_op++]),
         };
   }
}

static VkResult
panvk_queue_submit_ioctl(struct panvk_queue_submit *submit)
{
   const struct panvk_device *dev = submit->dev;
   struct panvk_gpu_queue *queue = submit->queue;
   int ret;

   if (PANVK_DEBUG(TRACE)) {
      /* If we're tracing, we need to reset the desc ringbufs and the CS
       * tracebuf. */
      for (uint32_t i = 0; i < ARRAY_SIZE(queue->subqueues); i++) {
         panvk_priv_mem_rmw(queue->subqueues[i].context, 0,
                            struct panvk_cs_subqueue_context, ctx) {
            if (ctx->render.desc_ringbuf.ptr) {
               ctx->render.desc_ringbuf.ptr =
                  queue->render_desc_ringbuf.addr.dev;
               ctx->render.desc_ringbuf.pos = 0;
            }

            if (ctx->debug.tracebuf.cs)
               ctx->debug.tracebuf.cs = queue->subqueues[i].tracebuf.addr.dev;
         }
      }
   }

   /* Flush pending synchronization requests before submitting the job, to
    * make sure things are GPU-visible. */
   pan_kmod_flush_bo_map_syncs(dev->kmod.dev);

   struct drm_panthor_group_submit gsubmit = {
      .group_handle = queue->group_handle,
      .queue_submits =
         DRM_PANTHOR_OBJ_ARRAY(submit->qsubmit_count, submit->qsubmits),
   };

   ret = pan_kmod_ioctl(dev->drm_fd, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, &gsubmit);
   if (ret)
      return vk_queue_set_lost(&queue->vk, "GROUP_SUBMIT: %m");

   return VK_SUCCESS;
}

static void
panvk_queue_submit_process_signals(struct panvk_queue_submit *submit,
                                   const struct vk_queue_submit *vk_submit)
{
   struct panvk_device *dev = submit->dev;
   struct panvk_gpu_queue *queue = submit->queue;
   ASSERTED int ret;

   if (!submit->signal_queue_mask)
      return;

   if (submit->force_sync) {
      uint64_t point = util_bitcount(submit->signal_queue_mask);
      ret = pan_kmod_sync_timeline_wait(dev->kmod.dev, &queue->syncobj_handle,
                                        &point, 1, INT64_MAX,
                                        DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL);
      assert(!ret);
   }

   for (uint32_t i = 0; i < vk_submit->signal_count; i++) {
      const struct vk_sync_signal *signal = &vk_submit->signals[i];
      const struct vk_drm_syncobj *syncobj =
         vk_sync_as_drm_syncobj(signal->sync);
      assert(syncobj);

      pan_kmod_sync_transfer(dev->kmod.dev, syncobj->syncobj,
                             signal->signal_value, queue->syncobj_handle, 0, 0);
   }

   if (submit->utrace.queue_mask) {
      const struct vk_drm_syncobj *syncobj =
         vk_sync_as_drm_syncobj(queue->utrace.sync);

      pan_kmod_sync_transfer(dev->kmod.dev, syncobj->syncobj,
                             queue->utrace.next_value++, queue->syncobj_handle,
                             0, 0);

      /* process flushed events after the syncobj is set up */
      u_trace_context_process(&dev->utrace.utctx, false);
   }

   pan_kmod_sync_reset(dev->kmod.dev, &queue->syncobj_handle, 1);
}

static void
panvk_queue_submit_process_debug(const struct panvk_queue_submit *submit,
                                 const struct vk_queue_submit *vk_submit)
{
   struct panvk_gpu_queue *queue = submit->queue;
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   struct pandecode_context *decode_ctx = submit->dev->debug.decode_ctx;

   if (PANVK_DEBUG(TRACE)) {
      const struct pan_kmod_dev_props *props =
         &submit->phys_dev->kmod.dev->props;

      /* First we invalidate all desc buffers to make sure we see GPU updates
       * on those. */
      for (uint32_t i = 0; i < vk_submit->command_buffer_count; i++) {
         struct panvk_cmd_buffer *cmdbuf = container_of(
            vk_submit->command_buffers[i], struct panvk_cmd_buffer, vk);

         panvk_pool_invalidate_maps(&cmdbuf->desc_pool);
      }

      pan_kmod_flush_bo_map_syncs(dev->kmod.dev);

      for (uint32_t i = 0; i < submit->qsubmit_count; i++) {
         const struct drm_panthor_queue_submit *qsubmit = &submit->qsubmits[i];
         if (!qsubmit->stream_size)
            continue;

         pandecode_user_msg(decode_ctx, "CS %d on subqueue %d binaries\n\n", i,
                            qsubmit->queue_index);
         pandecode_cs_binary(decode_ctx, qsubmit->stream_addr,
                             qsubmit->stream_size, props->gpu_id);
         pandecode_user_msg(decode_ctx, "\n");
      }

      for (uint32_t i = 0; i < ARRAY_SIZE(queue->subqueues); i++) {
         panvk_priv_mem_readback(queue->subqueues[i].context, 0,
                                 struct panvk_cs_subqueue_context, ctx) {
            size_t trace_size =
               ctx->debug.tracebuf.cs - queue->subqueues[i].tracebuf.addr.dev;

            if (trace_size) {
               assert(
                  trace_size <= queue->subqueues[i].tracebuf.size ||
                  !"OOB access on the CS tracebuf, pass a bigger PANVK_CS_TRACEBUF_SIZE");

               assert(
                  !ctx->render.desc_ringbuf.ptr ||
                  ctx->render.desc_ringbuf.pos <=
                     queue->render_desc_ringbuf.size ||
                  !"OOB access on the desc tracebuf, pass a bigger PANVK_DESC_TRACEBUF_SIZE");

               uint64_t trace = queue->subqueues[i].tracebuf.addr.dev;

               pandecode_user_msg(decode_ctx, "\nCS traces on subqueue %d\n\n",
                                  i);
               pandecode_cs_trace(decode_ctx, trace, trace_size, props->gpu_id);
               pandecode_user_msg(decode_ctx, "\n");
            }
         }
      }
   }

   if (PANVK_DEBUG(DUMP))
      pandecode_dump_mappings(decode_ctx);

   if (PANVK_DEBUG(TRACE))
      pandecode_next_frame(decode_ctx);

   /* validate last after the command streams are dumped */
   if (submit->force_sync)
      panvk_per_arch(gpu_queue_check_status)(&queue->vk);
}

/* PANVK_DEBUG=trace on kbase: the command buffers' streams and the CS traces, once the
 * submission is done. The ring's own instructions are not decoded. */
static void
panvk_queue_kbase_decode(struct panvk_gpu_queue *queue, const struct vk_queue_submit *vk_submit)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   struct pandecode_context *decode_ctx = dev->debug.decode_ctx;
   const uint64_t gpu_id = dev->kmod.dev->props.gpu_id;

   for (uint32_t i = 0; i < vk_submit->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf =
         container_of(vk_submit->command_buffers[i], struct panvk_cmd_buffer, vk);
      panvk_pool_invalidate_maps(&cmdbuf->desc_pool);
      for (uint32_t j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
         struct cs_builder *b = panvk_get_cs_builder(cmdbuf, j);
         if (cs_is_empty(b))
            continue;
         pandecode_user_msg(decode_ctx, "CS of cmdbuf %u on subqueue %u\n\n", i, j);
         pandecode_cs_binary(decode_ctx, cs_root_chunk_gpu_addr(b), cs_root_chunk_size(b),
                             gpu_id);
      }
   }

   for (uint32_t i = 0; i < ARRAY_SIZE(queue->subqueues); i++) {
      panvk_priv_mem_readback(queue->subqueues[i].context, 0,
                              struct panvk_cs_subqueue_context, ctx) {
         const size_t trace_size =
            ctx->debug.tracebuf.cs - queue->subqueues[i].tracebuf.addr.dev;
         if (trace_size) {
            pandecode_user_msg(decode_ctx, "\nCS traces on subqueue %u\n\n", i);
            pandecode_cs_trace(decode_ctx, queue->subqueues[i].tracebuf.addr.dev, trace_size,
                               gpu_id);
         }
      }
      panvk_priv_mem_rmw(queue->subqueues[i].context, 0, struct panvk_cs_subqueue_context,
                         ctx) {
         if (ctx->render.desc_ringbuf.ptr) {
            ctx->render.desc_ringbuf.ptr = queue->render_desc_ringbuf.addr.dev;
            ctx->render.desc_ringbuf.pos = 0;
         }
         if (ctx->debug.tracebuf.cs)
            ctx->debug.tracebuf.cs = queue->subqueues[i].tracebuf.addr.dev;
      }
   }
   pandecode_next_frame(decode_ctx);
}

/* What a kbase submission still has to do once the GPU is done with it. */
struct panvk_kbase_csf_done {
   struct panvk_gpu_queue *queue;
   uint32_t nr_signals;
   uint32_t *signals; /* after gens, in the same allocation */
   uint64_t gens[];
};

/* On the kmod's CSF event thread, once every subqueue is past the submission. */
static void
panvk_kbase_csf_done(void *data, bool ok)
{
   struct panvk_kbase_csf_done *d = data;

   if (!ok)
      d->queue->kbase_lost = true;
   /* Only what this submission still owns: the application may have reset a semaphore and
    * handed it to a later submission before we got here. */
   if (d->nr_signals)
      pan_kmod_kbase_sync_signal_submitted(d->signals, d->gens, d->nr_signals);
   free(d);
}

/*
 * kbase CSF: the command streams of every command buffer go into the subqueues' rings through
 * the kmod (pan_kmod_kbase_csf_submit), which also appends a completion signal on all three
 * subqueues, so the submission completes when all of the queue's earlier work has too. Waits
 * are done here, on the CPU, to completion: kbase has no syncobj the firmware could wait on,
 * and a wait that only saw the signal submitted could let this submission's subqueues run
 * alongside the producer's remaining ones.
 */
/* Submissions of this queue the GPU may still be running when vkQueueSubmit returns. 1 makes
 * every submission wait for the one before it: an application that submits twice per frame
 * (the scene, then the present) then records and renders strictly in turn, and the GPU
 * idles while the CPU records. 2 lets one frame of such an
 * application overlap with the recording of the next. -2: a signalling submission waits for the
 * previous signalling one. Negative otherwise: no limit. */
DEBUG_GET_ONCE_NUM_OPTION(kbase_max_inflight, "PANVK_KBASE_MAX_INFLIGHT", 2)
/* PANVK_KBASE_DOORBELL (default 0): 1 tells the firmware about new work through the queue's
 * doorbell page while the queue is active, 0 always through the kernel (CS_QUEUE_KICK). */
DEBUG_GET_ONCE_BOOL_OPTION(kbase_doorbell, "PANVK_KBASE_DOORBELL", false)
/* PANVK_KBASE_IDLE_FLUSH (default 1): 0 lets the subqueues a submission gives no work skip the
 * cache flush ahead of their completion signal (live slot 14). 2, for pricing only and unsafe: no
 * subqueue flushes there. */
DEBUG_GET_ONCE_NUM_OPTION(kbase_idle_flush, "PANVK_KBASE_IDLE_FLUSH", 1)
/* PANVK_KBASE_INFLIGHT_FRAMES=<n> (default 2, 0 off): count the in-flight
 * limit in frames. The limit becomes n times the number of submissions the previous frame made
 * (frames end where an image goes back to the window), never below PANVK_KBASE_MAX_INFLIGHT and
 * never above 64. One that submits a dozen times a frame is no longer held to two of those
 * pieces, which made it wait inside vkQueueSubmit for work it would overlap with. With 1, a game
 * whose CPU and GPU take about as long per frame is still blocked here while the GPU idles.
 * Without presents the limit stays PANVK_KBASE_MAX_INFLIGHT. */
DEBUG_GET_ONCE_NUM_OPTION(kbase_inflight_frames, "PANVK_KBASE_INFLIGHT_FRAMES", 2)
static unsigned g2_inflight_limit;

/* Diagnostics: where the submitting thread's time goes. blocked = waiting for an earlier
 * submission under the in-flight limit, inside = the whole submit call, between = time the
 * application spent between two submit calls. */
static __thread uint64_t g2_blocked_ns;
/* Time a submission spent on the CPU waiting for sync objects somebody else signals (the acquire
 * fence of a swapchain image, mostly). */
static __thread uint64_t g2_extwait_ns;

static uint64_t
g2_now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

/* PANVK_G2_PREWAKE=1: whether keeping the GPU awake between submissions is worth its power, decided
 * from the last second. It is for an application whose CPU and GPU take turns: the GPU then goes
 * idle many times a frame, and the system lowers its clock because of that. One that is held at a
 * frame rate gains nothing and only takes more power: its rate does not move from one second to the
 * next, which that of a free-running one does. Returns the microseconds to stay awake. */
#define G2_AWAKE_AUTO_US 5000
static uint32_t
g2_awake_auto(struct panvk_gpu_queue *queue)
{
   __typeof__(queue->g2_awake) *s = &queue->g2_awake;
   const uint32_t present = __atomic_load_n(&panvk_g2_present_count, __ATOMIC_RELAXED);

   /* Seconds are counted from one frame to another. */
   if (present == s->present)
      return s->on ? G2_AWAKE_AUTO_US : 0;
   s->present = present;

   const uint64_t now = g2_now_ns(), took = now - s->start_ns;
   if (s->start_ns && took < 1000000000)
      return s->on ? G2_AWAKE_AUTO_US : 0;

   const uint32_t frames = present - s->first;
   const uint64_t wait_ns = pan_kmod_kbase_own_wait_ns(), waited = wait_ns - s->wait_ns;
   const bool usable = s->start_ns && took < 2000000000 && frames >= 10;
   s->start_ns = now;
   s->first = present;
   s->wait_ns = wait_ns;
   if (!usable) {
      s->on = false;
      s->votes = s->steady = 0;
      return 0;
   }

   const uint32_t rate = frames * 1000000000000ull / took;
   if (s->steady && rate <= s->lo + s->lo / 125 && rate + s->hi / 125 >= s->hi) {
      s->lo = MIN2(s->lo, rate);
      s->hi = MAX2(s->hi, rate);
      s->steady++;
   } else {
      s->lo = s->hi = rate;
      s->steady = 1;
   }
   if (s->steady >= 5)
      s->cap = rate;
   else if (rate > s->cap + s->cap / 40)
      s->cap = 0;

   const bool held = s->cap && rate + s->cap / 40 >= s->cap;
   const bool turns = waited >= took / (s->on ? 12 : 7);
   const bool was = s->on;
   if (s->hold)
      s->hold--;
   if (!turns || (held && !s->hold)) {
      s->on = false;
      s->votes = 0;
   } else if (!s->on && ++s->votes >= 2) {
      s->on = true;
      /* It only kept its frame rate because of this: leave it for a minute. */
      if (s->cap && s->since_off && s->since_off < 10)
         s->hold = 60;
   }
   if (s->on)
      s->since_off = 0;
   else if (was || s->since_off)
      s->since_off = was ? held : MIN2(s->since_off + 1, 10);
   if (was != s->on)
      mesa_logi("panvk g2: keep awake %s, %u.%u fps, waited %u%%", s->on ? "on" : "off",
                rate / 1000, rate / 100 % 10, (unsigned)(waited * 100 / took));
   return s->on ? G2_AWAKE_AUTO_US : 0;
}

static void
g2_submit_stats(uint64_t enter_ns, uint64_t exit_ns, uint64_t blocked_ns, uint64_t extwait_ns,
                bool signals, bool final)
{
   static uint64_t last_exit, last_report, n, sig, inside, blocked, between, max_between, max_inside;
   static uint64_t extwait, extwaits, max_extwait, interval_start;
   static simple_mtx_t lock = SIMPLE_MTX_INITIALIZER;
   simple_mtx_lock(&lock);
   if (!final) {
      if (!interval_start)
         interval_start = enter_ns;
      if (last_exit) {
         const uint64_t gap = enter_ns - last_exit;
         between += gap;
         max_between = MAX2(max_between, gap);
      }
      n++;
      sig += signals;
      inside += exit_ns - enter_ns;
      max_inside = MAX2(max_inside, exit_ns - enter_ns);
      blocked += blocked_ns;
      extwait += extwait_ns;
      extwaits += extwait_ns != 0;
      max_extwait = MAX2(max_extwait, extwait_ns);
      last_exit = exit_ns;
      if (!last_report)
         last_report = exit_ns;
   }
   if (last_report && (final || exit_ns - last_report >= 5000000000ull)) {
      unsigned long rec[PANVK_G2_REC_COUNT];
      uint64_t lat[PAN_KMOD_KBASE_LAT_COUNT];
      if (final) {
         bool nonempty = n != 0;
         for (unsigned i = 0; i < PANVK_G2_REC_COUNT; i++) {
            rec[i] = __atomic_exchange_n(&panvk_g2_rec_stats[i], 0, __ATOMIC_RELAXED);
            nonempty |= rec[i] != 0;
         }
         pan_kmod_kbase_lat_stats(lat);
         for (unsigned i = 0; i < PAN_KMOD_KBASE_LAT_COUNT; i++)
            nonempty |= lat[i] != 0;
         if (!nonempty) {
            last_exit = last_report = interval_start = 0;
            simple_mtx_unlock(&lock);
            return;
         }
      }
      const uint64_t interval_ns = MAX2(exit_ns - (final ? interval_start : last_report), 1ull);
      const double secs = (double)interval_ns / 1e9;
      const uint64_t count = MAX2(n, 1);
      if (final)
         panvk_g2_trace("submitstat final interval_ns=%" PRIu64 " submissions=%" PRIu64
                        " signalling=%" PRIu64 " waits=%" PRIu64 " hops=%" PRIu64
                        " evts=%" PRIu64 " csfwaits=%" PRIu64 " pollhits=%" PRIu64,
                        interval_ns, n, sig, lat[PAN_KMOD_KBASE_LAT_WAITS],
                        lat[PAN_KMOD_KBASE_LAT_HOPS], lat[PAN_KMOD_KBASE_LAT_EVTS],
                        lat[PAN_KMOD_KBASE_LAT_CSFWAITS], lat[PAN_KMOD_KBASE_LAT_POLLHITS]);
      panvk_g2_trace("submitstat per_s=%.1f signalling_per_s=%.1f inside_ms=%.2f blocked_ms=%.2f "
                     "between_ms=%.2f max_inside_ms=%.1f max_between_ms=%.1f "
                     "blocked_share=%.0f%% inside_share=%.0f%% between_share=%.0f%% "
                     "extwait_ms=%.2f extwaits_per_s=%.1f max_extwait_ms=%.1f",
                     n / secs, sig / secs, inside / 1e6 / count, blocked / 1e6 / count,
                     between / 1e6 / count,
                     max_inside / 1e6, max_between / 1e6, 100.0 * blocked / 1e9 / secs,
                     100.0 * (inside - blocked) / 1e9 / secs, 100.0 * between / 1e9 / secs,
                     extwait / 1e6 / count, extwaits / secs, max_extwait / 1e6);
      panvk_g2_draw_key_dump();
      if (!final) {
         for (unsigned i = 0; i < PANVK_G2_REC_COUNT; i++)
            rec[i] = __atomic_exchange_n(&panvk_g2_rec_stats[i], 0, __ATOMIC_RELAXED);
      }
      /* subqueues: 0 vertex/tiler, 1 fragment, 2 compute; xIJ = subqueue I waits for J */
      panvk_g2_trace("recstat per_s passes=%.0f barriers=%.0f self=%.0f/%.0f/%.0f "
                     "x01=%.0f x02=%.0f x10=%.0f x12=%.0f x20=%.0f x21=%.0f flush=%.0f/%.0f/%.0f "
                     "defer=%.0f/-/%.0f emit=%.0f/-/%.0f vtdraw=tex%.0f/vs%.0f/fs%.0f/cond%.0f "
                     "vtf=sig%.0f/bld%.0f/begin%.0f/draw%.0f/end%.0f/other%.0f",
                     rec[PANVK_G2_REC_PASSES] / secs, rec[PANVK_G2_REC_BARRIERS] / secs,
                     rec[PANVK_G2_REC_SELF_WAIT] / secs, rec[PANVK_G2_REC_SELF_WAIT + 1] / secs,
                     rec[PANVK_G2_REC_SELF_WAIT + 2] / secs,
                     rec[PANVK_G2_REC_CROSS_WAIT + 1] / secs, rec[PANVK_G2_REC_CROSS_WAIT + 2] / secs,
                     rec[PANVK_G2_REC_CROSS_WAIT + 3] / secs, rec[PANVK_G2_REC_CROSS_WAIT + 5] / secs,
                     rec[PANVK_G2_REC_CROSS_WAIT + 6] / secs, rec[PANVK_G2_REC_CROSS_WAIT + 7] / secs,
                     rec[PANVK_G2_REC_FLUSH] / secs, rec[PANVK_G2_REC_FLUSH + 1] / secs,
                     rec[PANVK_G2_REC_FLUSH + 2] / secs,
                     rec[PANVK_G2_REC_LAZY_DEFER] / secs, rec[PANVK_G2_REC_LAZY_DEFER + 2] / secs,
                     rec[PANVK_G2_REC_LAZY_EMIT] / secs, rec[PANVK_G2_REC_LAZY_EMIT + 2] / secs,
                     rec[PANVK_G2_REC_LAZY_VT_TEX] / secs, rec[PANVK_G2_REC_LAZY_VT_VSSTORE] / secs,
                     rec[PANVK_G2_REC_LAZY_VT_FSSTORE] / secs, rec[PANVK_G2_REC_LAZY_VT_COND] / secs,
                     rec[PANVK_G2_REC_VTF_SITE] / secs, rec[PANVK_G2_REC_VTF_SITE + 1] / secs,
                     rec[PANVK_G2_REC_VTF_SITE + 2] / secs, rec[PANVK_G2_REC_VTF_SITE + 3] / secs,
                     rec[PANVK_G2_REC_VTF_SITE + 4] / secs, rec[PANVK_G2_REC_VTF_SITE + 5] / secs);
      panvk_g2_trace("recstat waitwhy per_s vsw=tex%.0f/fsw%.0f/fsg%.0f/none%.0f "
                     "csf=tex%.0f/fsw%.0f/fsg%.0f/none_w%.0f/none_ro%.0f draw_fsglobal=%.0f "
                     "csf_tex_clean=%.0f clean_drop=%.0f/%.0f cs_w=buf%.0f/img%.0f/none%.0f "
                     "vtc=first%.0f/begin_buf%.0f/begin_nobuf%.0f/other_buf%.0f/other_nobuf%.0f",
                     rec[PANVK_G2_REC_VSW] / secs, rec[PANVK_G2_REC_VSW + 1] / secs,
                     rec[PANVK_G2_REC_VSW + 2] / secs, rec[PANVK_G2_REC_VSW + 3] / secs,
                     rec[PANVK_G2_REC_CSF] / secs, rec[PANVK_G2_REC_CSF + 1] / secs,
                     rec[PANVK_G2_REC_CSF + 2] / secs, rec[PANVK_G2_REC_CSF + 3] / secs,
                     rec[PANVK_G2_REC_CSF + 4] / secs, rec[PANVK_G2_REC_DRAW_FSGLOBAL] / secs,
                     rec[PANVK_G2_REC_CSF_TEX_CLEAN] / secs, rec[PANVK_G2_REC_CLEAN_DROP] / secs,
                     rec[PANVK_G2_REC_CLEAN_DROP_CS] / secs, rec[PANVK_G2_REC_CS_WBUF] / secs,
                     rec[PANVK_G2_REC_CS_WIMG] / secs, rec[PANVK_G2_REC_CS_WNONE] / secs,
                     rec[PANVK_G2_REC_VTC_FIRST] / secs, rec[PANVK_G2_REC_VTC_BEGIN_BUF] / secs,
                     rec[PANVK_G2_REC_VTC_BEGIN_NOBUF] / secs,
                     rec[PANVK_G2_REC_VTC_OTHER_BUF] / secs,
                     rec[PANVK_G2_REC_VTC_OTHER_NOBUF] / secs);
      panvk_g2_trace("irdstat per_s relax=%.0f keep=drain%.0f/waiter%.0f/other%.0f "
                     "pass=same%.0f/diff%.0f/nok%.0f/wb%.0f owed=%.0f/%.0f",
                     rec[PANVK_G2_REC_IRD_RELAX] / secs, rec[PANVK_G2_REC_IRD_KEEP_DRAIN] / secs,
                     rec[PANVK_G2_REC_IRD_KEEP_WAITER] / secs,
                     rec[PANVK_G2_REC_IRD_KEEP_OTHER] / secs, rec[PANVK_G2_REC_IRD_SAME] / secs,
                     rec[PANVK_G2_REC_IRD_DIFF] / secs, rec[PANVK_G2_REC_IRD_NOK] / secs,
                     rec[PANVK_G2_REC_IRD_WB] / secs, rec[PANVK_G2_REC_OWED_DEFER] / secs,
                     rec[PANVK_G2_REC_OWED_EMIT] / secs);
      for (unsigned q = 0; q < 2; q++) {
         const unsigned long *w = &rec[q ? PANVK_G2_REC_TRACK_C : PANVK_G2_REC_TRACK_F];

         panvk_g2_trace("recstat vttrack per_s %s tex=%.0f unknown=%.0f shader=%.0f vb=%.0f ib=%.0f "
                        "ind=%.0f vsr=%.0f vsw=%.0f fsr=%.0f end=%.0f pass=%.0f cunk=%.0f/%.0f",
                        q ? "compute" : "frag", w[0] / secs, w[1] / secs, w[2] / secs, w[3] / secs,
                        w[4] / secs, w[5] / secs, w[6] / secs, w[7] / secs, w[8] / secs, w[9] / secs,
                        rec[PANVK_G2_REC_TRACK_PASS] / secs, rec[PANVK_G2_REC_TRACK_CUNK_META] / secs,
                        rec[PANVK_G2_REC_TRACK_CUNK_OTHER] / secs);
      }
      panvk_g2_trace("recstat cftrack per_s skip=%.0f over_w=%.0f over_r=%.0f not_buf=%.0f "
                     "over_v=%.0f early=%.0f over_all=%.0f cap=vf%.0f/vc%.0f/fv%.0f/fc%.0f/cv%.0f/cf%.0f handed=%.0f sig_emit=%.0f vt_compute=%.0f cunk_site=%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f "
                     "cunk_tag=%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f "
                     "ev_src=%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f "
                     "ev_dst=%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f ev_kept=%.0f vt_async=%.0f stand_in=%.0f/%.0f inv=%.0f/%.0f "
                     "cv=skip%.0f/not%.0f/over%.0f/all%.0f/handed%.0f/sig%.0f",
                     rec[PANVK_G2_REC_CF_SKIP] / secs, rec[PANVK_G2_REC_CF_OVER_W] / secs,
                     rec[PANVK_G2_REC_CF_OVER_R] / secs, rec[PANVK_G2_REC_CF_NOT_BUF] / secs,
                     rec[PANVK_G2_REC_CF_OVER_V] / secs, rec[PANVK_G2_REC_IDVS_EARLY] / secs,
                     rec[PANVK_G2_REC_CF_OVER_ALL] / secs,
                     rec[PANVK_G2_REC_SBW_CAP_PAIR + 1] / secs, rec[PANVK_G2_REC_SBW_CAP_PAIR + 2] / secs,
                     rec[PANVK_G2_REC_SBW_CAP_PAIR + 3] / secs, rec[PANVK_G2_REC_SBW_CAP_PAIR + 5] / secs,
                     rec[PANVK_G2_REC_SBW_CAP_PAIR + 6] / secs, rec[PANVK_G2_REC_SBW_CAP_PAIR + 7] / secs,
                     rec[PANVK_G2_REC_CF_HANDED] / secs, rec[PANVK_G2_REC_CF_SIG_EMIT] / secs,
                     rec[PANVK_G2_REC_CF_VT_COMPUTE] / secs,
                     rec[PANVK_G2_REC_TRACK_CUNK_SITE] / secs, rec[PANVK_G2_REC_TRACK_CUNK_SITE + 1] / secs,
                     rec[PANVK_G2_REC_TRACK_CUNK_SITE + 2] / secs, rec[PANVK_G2_REC_TRACK_CUNK_SITE + 3] / secs,
                     rec[PANVK_G2_REC_TRACK_CUNK_SITE + 4] / secs, rec[PANVK_G2_REC_TRACK_CUNK_SITE + 5] / secs,
                     rec[PANVK_G2_REC_TRACK_CUNK_SITE + 6] / secs,
                     rec[PANVK_G2_REC_TRACK_CUNK_TAG] / secs, rec[PANVK_G2_REC_TRACK_CUNK_TAG + 1] / secs,
                     rec[PANVK_G2_REC_TRACK_CUNK_TAG + 2] / secs, rec[PANVK_G2_REC_TRACK_CUNK_TAG + 3] / secs,
                     rec[PANVK_G2_REC_TRACK_CUNK_TAG + 4] / secs, rec[PANVK_G2_REC_TRACK_CUNK_TAG + 5] / secs,
                     rec[PANVK_G2_REC_TRACK_CUNK_TAG + 6] / secs, rec[PANVK_G2_REC_TRACK_CUNK_TAG + 7] / secs,
                     rec[PANVK_G2_REC_EV_SRC] / secs, rec[PANVK_G2_REC_EV_SRC + 1] / secs,
                     rec[PANVK_G2_REC_EV_SRC + 2] / secs, rec[PANVK_G2_REC_EV_SRC + 3] / secs,
                     rec[PANVK_G2_REC_EV_SRC + 4] / secs, rec[PANVK_G2_REC_EV_SRC + 5] / secs,
                     rec[PANVK_G2_REC_EV_SRC + 6] / secs, rec[PANVK_G2_REC_EV_SRC + 7] / secs,
                     rec[PANVK_G2_REC_EV_DST] / secs, rec[PANVK_G2_REC_EV_DST + 1] / secs,
                     rec[PANVK_G2_REC_EV_DST + 2] / secs, rec[PANVK_G2_REC_EV_DST + 3] / secs,
                     rec[PANVK_G2_REC_EV_DST + 4] / secs, rec[PANVK_G2_REC_EV_DST + 5] / secs,
                     rec[PANVK_G2_REC_EV_DST + 6] / secs, rec[PANVK_G2_REC_EV_DST + 7] / secs,
                     rec[PANVK_G2_REC_EV_KEPT] / secs, rec[PANVK_G2_REC_VT_ASYNC] / secs,
                     rec[PANVK_G2_REC_CF_STAND_IN] / secs, rec[PANVK_G2_REC_CV_STAND_IN] / secs,
                     rec[PANVK_G2_REC_INV_DEFER] / secs,
                     rec[PANVK_G2_REC_INV_NOW] / secs,
                     rec[PANVK_G2_REC_CV_SKIP] / secs, rec[PANVK_G2_REC_CV_NOT] / secs,
                     rec[PANVK_G2_REC_CV_OVER] / secs, rec[PANVK_G2_REC_CV_ALL] / secs,
                     rec[PANVK_G2_REC_CV_HANDED] / secs, rec[PANVK_G2_REC_CV_SIG_EMIT] / secs);
      for (unsigned q = 0; q < 2; q++) {
         const unsigned long *w = &rec[q ? PANVK_G2_REC_AHEAD_V : PANVK_G2_REC_AHEAD_F];

         panvk_g2_trace("recstat ahead per_s of=%s ok=%.0f shader=%.0f images=%.0f aliased=%.0f "
                        "buf_r=%.0f buf_w=%.0f tex=%.0f simg=%.0f fs_images=%.0f args=%.0f all=%.0f",
                        q ? "vt" : "frag", w[0] / secs, w[1] / secs, w[2] / secs, w[3] / secs,
                        w[4] / secs, w[5] / secs, w[6] / secs, w[7] / secs, w[8] / secs,
                        w[9] / secs, w[10] / secs);
      }
      panvk_g2_trace("recstat cc per_s relax=%.0f skip=%.0f wait=%.0f other=%.0f",
                     rec[PANVK_G2_REC_CC_RELAX] / secs, rec[PANVK_G2_REC_CC_SKIP] / secs,
                     rec[PANVK_G2_REC_CC_WAIT] / secs, rec[PANVK_G2_REC_CC_WAIT_OTHER] / secs);
      {
         const unsigned long *m = &rec[PANVK_G2_REC_MERGE_WHY];

         panvk_g2_trace("recstat merge per_s ok=%.0f first=%.0f key=%.0f wait_vt=%.0f wait_cs=%.0f "
                        "barrier=%.0f evset=%.0f evwait=%.0f query=%.0f other=%.0f in_wait=%.0f "
                        "in_tex=%.0f end=%.0f hist=%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f real=%.0f",
                        rec[PANVK_G2_REC_MERGE_OK] / secs, m[PANVK_G2_MERGE_FIRST] / secs,
                        m[PANVK_G2_MERGE_KEY] / secs, m[PANVK_G2_MERGE_WAIT_VT] / secs,
                        m[PANVK_G2_MERGE_WAIT_CS] / secs, m[PANVK_G2_MERGE_BARRIER] / secs,
                        m[PANVK_G2_MERGE_EVSET] / secs, m[PANVK_G2_MERGE_EVWAIT] / secs,
                        m[PANVK_G2_MERGE_QUERY] / secs, m[PANVK_G2_MERGE_OTHER] / secs,
                        m[PANVK_G2_MERGE_IN_WAIT] / secs, m[PANVK_G2_MERGE_IN_TEX] / secs,
                        m[PANVK_G2_MERGE_END] / secs, rec[PANVK_G2_REC_MERGE_HIST] / secs,
                        rec[PANVK_G2_REC_MERGE_HIST + 1] / secs, rec[PANVK_G2_REC_MERGE_HIST + 2] / secs,
                        rec[PANVK_G2_REC_MERGE_HIST + 3] / secs, rec[PANVK_G2_REC_MERGE_HIST + 4] / secs,
                        rec[PANVK_G2_REC_MERGE_HIST + 5] / secs, rec[PANVK_G2_REC_MERGE_HIST + 6] / secs,
                        rec[PANVK_G2_REC_MERGE_HIST + 7] / secs, rec[PANVK_G2_REC_MERGE_REAL] / secs);

         const unsigned long *c = &rec[PANVK_G2_REC_PM_CLOSE], *sp = &rec[PANVK_G2_REC_PM_SPLIT];
         panvk_g2_trace("recstat passmerge per_s hold=%.0f cont=%.0f close key=%.0f vt=%.0f cs=%.0f "
                        "barrier=%.0f builder=%.0f cmd=%.0f end=%.0f split vt=%.0f cs=%.0f cmd=%.0f "
                        "tex=%.0f buf=%.0f store=%.0f tile=%.0f pv=%.0f query=%.0f",
                        rec[PANVK_G2_REC_PM_HOLD] / secs, rec[PANVK_G2_REC_PM_CONT] / secs,
                        c[PANVK_G2_PM_KEY] / secs, c[PANVK_G2_PM_WAIT_VT] / secs,
                        c[PANVK_G2_PM_WAIT_CS] / secs, c[PANVK_G2_PM_BARRIER] / secs,
                        c[PANVK_G2_PM_BUILDER] / secs, c[PANVK_G2_PM_CMD] / secs,
                        c[PANVK_G2_PM_END] / secs, sp[PANVK_G2_PM_WAIT_VT] / secs,
                        sp[PANVK_G2_PM_WAIT_CS] / secs, sp[PANVK_G2_PM_CMD] / secs,
                        sp[PANVK_G2_PM_TEX] / secs, sp[PANVK_G2_PM_BUF] / secs,
                        sp[PANVK_G2_PM_STORE] / secs, sp[PANVK_G2_PM_TILE] / secs,
                        sp[PANVK_G2_PM_PV] / secs, sp[PANVK_G2_PM_QUERY] / secs);

         const unsigned long *no = &rec[PANVK_G2_REC_PM_NO];
         panvk_g2_trace("recstat passhold per_s hold=%.0f not cmdbuf=%.0f info=%.0f att=%.0f empty=%.0f "
                        "self=%.0f query=%.0f size=%.0f", rec[PANVK_G2_REC_PM_HOLD] / secs,
                        no[PANVK_G2_PM_NO_CMDBUF] / secs, no[PANVK_G2_PM_NO_INFO] / secs,
                        no[PANVK_G2_PM_NO_ATT] / secs, no[PANVK_G2_PM_NO_EMPTY] / secs,
                        no[PANVK_G2_PM_NO_SELF] / secs, no[PANVK_G2_PM_NO_QUERY] / secs,
                        no[PANVK_G2_PM_NO_SIZE] / secs);
      }
      panvk_g2_trace("recstat oq per_s defer=%.0f settle=%.0f end=%.0f chain=%.0f passes=%.0f",
                     rec[PANVK_G2_REC_OQ_DEFER] / secs, rec[PANVK_G2_REC_OQ_SETTLE] / secs,
                     rec[PANVK_G2_REC_OQ_END] / secs, rec[PANVK_G2_REC_OQ_CHAIN] / secs,
                     rec[PANVK_G2_REC_PASSES] / secs);
      panvk_g2_trace("bufwstat per_s widen=%.0f/%.0f dispatch=%.0f draw=%.0f draw_writes=%.0f "
                     "noatest=%.0f/a2c%.0f/late%.0f nofs=%.0f/new%.0f clrmerge=%.0f ubobufs=%u/stor%u",
                     rec[PANVK_G2_REC_WIDEN_ELIG] / secs, rec[PANVK_G2_REC_WIDEN_APPLIED] / secs,
                     rec[PANVK_G2_REC_DISPATCH] / secs, rec[PANVK_G2_REC_DRAW] / secs,
                     rec[PANVK_G2_REC_DRAW_WRITES] / secs, rec[PANVK_G2_REC_NOATEST] / secs,
                     rec[PANVK_G2_REC_NOATEST_A2C] / secs, rec[PANVK_G2_REC_NOATEST_LATE] / secs,
                     rec[PANVK_G2_REC_NOFS] / secs, rec[PANVK_G2_REC_NOFS_NEW] / secs,
                     rec[PANVK_G2_REC_CLEAR_MERGED] / secs, panvk_g2_ubo_buffers[0],
                     panvk_g2_ubo_buffers[1]);
      panvk_g2_trace("sbwstat per_s token=%.0f dec=%.0f ondemand=%.0f covered=%.0f cap=%.2f "
                     "left=%.0f over=%.2f block=%.2f end=%.0f e7=%.1f promo_copy=%.0f promo_reuse=%.0f",
                     rec[PANVK_G2_REC_SBW_TOKEN] / secs, rec[PANVK_G2_REC_SBW_DEC] / secs,
                     rec[PANVK_G2_REC_SBW_ONDEMAND] / secs, rec[PANVK_G2_REC_SBW_COVERED] / secs,
                     rec[PANVK_G2_REC_SBW_CAP] / secs, rec[PANVK_G2_REC_SBW_LEFT] / secs,
                     rec[PANVK_G2_REC_SBW_OVER] / secs,
                     rec[PANVK_G2_REC_SBW_BLOCK] / secs, rec[PANVK_G2_REC_SBW_END] / secs,
                     rec[PANVK_G2_REC_SBW_E7] / secs, rec[PANVK_G2_REC_PROMO_COPY] / secs,
                     rec[PANVK_G2_REC_PROMO_REUSE] / secs);
      if (!final)
         pan_kmod_kbase_lat_stats(lat);
      panvk_g2_trace("latstat per_s waits=%.0f wait_ms=%.2f hops=%.0f hop_us=%.0f max_hop_us=%.0f "
                     "evts=%.0f evt_us=%.0f max_evt_us=%.0f csfwaits=%.0f csfwait_ms=%.2f "
                     "pollhits=%.0f inflight_limit=%u rings=%.0f kicks=%.0f rekicks=%.0f "
                     "noflush=%.0f awake=%.0f awake_skips=%.0f awake_runs=%.0f awake_ms=%.2f",
                     lat[PAN_KMOD_KBASE_LAT_WAITS] / secs,
                     lat[PAN_KMOD_KBASE_LAT_WAIT_NS] / 1e6 / MAX2(lat[PAN_KMOD_KBASE_LAT_WAITS], 1),
                     lat[PAN_KMOD_KBASE_LAT_HOPS] / secs,
                     lat[PAN_KMOD_KBASE_LAT_HOP_NS] / 1e3 / MAX2(lat[PAN_KMOD_KBASE_LAT_HOPS], 1),
                     lat[PAN_KMOD_KBASE_LAT_HOP_MAX] / 1e3, lat[PAN_KMOD_KBASE_LAT_EVTS] / secs,
                     lat[PAN_KMOD_KBASE_LAT_EVT_NS] / 1e3 / MAX2(lat[PAN_KMOD_KBASE_LAT_EVTS], 1),
                     lat[PAN_KMOD_KBASE_LAT_EVT_MAX] / 1e3, lat[PAN_KMOD_KBASE_LAT_CSFWAITS] / secs,
                     lat[PAN_KMOD_KBASE_LAT_CSFWAIT_NS] / 1e6 /
                        MAX2(lat[PAN_KMOD_KBASE_LAT_CSFWAITS], 1),
                     lat[PAN_KMOD_KBASE_LAT_POLLHITS] / secs, g2_inflight_limit,
                     lat[PAN_KMOD_KBASE_LAT_RINGS] / secs, lat[PAN_KMOD_KBASE_LAT_KICKS] / secs,
                     lat[PAN_KMOD_KBASE_LAT_REKICKS] / secs,
                     lat[PAN_KMOD_KBASE_LAT_IDLE_FLUSH_SKIPS] / secs,
                     lat[PAN_KMOD_KBASE_LAT_AWAKE_SUBS] / secs,
                     lat[PAN_KMOD_KBASE_LAT_AWAKE_SKIPS] / secs,
                     lat[PAN_KMOD_KBASE_LAT_AWAKE_RUNS] / secs,
                     lat[PAN_KMOD_KBASE_LAT_AWAKE_NS] / 1e6 / secs);
      {
         const uint64_t *h = &lat[PAN_KMOD_KBASE_GAP_HIST];

         /* The GPU out of work, ms per second: starved = until the next submission was handed
          * over, of that wake = until whoever waited for the GPU ran again, after = from there on.
          * hist: gaps below 0.1, 0.5, 2 ms and longer, count:ms. */
         panvk_g2_trace("gapstat per_s subs=%.0f gaps=%.0f idle_ms=%.1f starved_ms=%.1f "
                        "woke=%.0f wake_ms=%.1f after_ms=%.1f "
                        "hist=%.0f:%.1f/%.0f:%.1f/%.0f:%.1f/%.0f:%.1f",
                        lat[PAN_KMOD_KBASE_GAP_SUBS] / secs, lat[PAN_KMOD_KBASE_GAP_COUNT] / secs,
                        lat[PAN_KMOD_KBASE_GAP_NS] / 1e6 / secs,
                        lat[PAN_KMOD_KBASE_GAP_STARVED_NS] / 1e6 / secs,
                        lat[PAN_KMOD_KBASE_GAP_WOKE] / secs,
                        lat[PAN_KMOD_KBASE_GAP_WAKE_NS] / 1e6 / secs,
                        lat[PAN_KMOD_KBASE_GAP_AFTER_NS] / 1e6 / secs, h[0] / secs,
                        h[4] / 1e6 / secs, h[1] / secs, h[5] / 1e6 / secs, h[2] / secs,
                        h[6] / 1e6 / secs, h[3] / secs, h[7] / 1e6 / secs);
         /* Of the handed-over part: until the first ring got there, its own waits (same group,
          * sync files), the rest (other subqueues, flush); and by the gap's length. */
         const uint64_t *lh = &lat[PAN_KMOD_KBASE_GAP_LATE_HIST];
         /* "gapstat..." so that the trace keeps it with the other statistics. */
         panvk_g2_trace("gapstat2 split per_s pickup_ms=%.1f ownwait_ms=%.1f pre_ms=%.1f "
                        "late_by_len=%.1f/%.1f/%.1f/%.1f",
                        lat[PAN_KMOD_KBASE_GAP_PICKUP_NS] / 1e6 / secs,
                        lat[PAN_KMOD_KBASE_GAP_OWNWAIT_NS] / 1e6 / secs,
                        lat[PAN_KMOD_KBASE_GAP_PRE_NS] / 1e6 / secs, lh[0] / 1e6 / secs,
                        lh[1] / 1e6 / secs, lh[2] / 1e6 / secs, lh[3] / 1e6 / secs);
      }
      last_report = exit_ns;
      n = sig = inside = blocked = between = max_between = max_inside = 0;
      extwait = extwaits = max_extwait = 0;
      interval_start = exit_ns;
      if (final)
         last_exit = last_report = interval_start = 0;
   }
   simple_mtx_unlock(&lock);
}

#if PAN_ARCH == 15
/* PANVK_G2_VT_TRACK bit 6: what the fragment [0] and compute [1] subqueues were given since the
 * vertex/tiler subqueue last waited for them. Used by whoever submits, one at a time. */
struct g2_carry {
   struct {
      struct g2_ranges w;
      bool any;
      /* In the calls collected for the submission being built, not sent yet. */
      bool here;
      uint64_t seq;
   } q[2];
   /* Command buffers, those that waited, by reason, and those that went ahead; [12]: those
    * that went ahead only because bit 10 listed the buffers their draws read. */
   uint32_t stat[13], early[5];
   uint64_t report_ns;
};

DEBUG_GET_ONCE_BOOL_OPTION(g2_batch_split, "PANVK_G2_BATCH_SPLIT", false)

enum g2_carry_stat {
   G2_CARRY_CMDBUF,
   G2_CARRY_IDLE,
   G2_CARRY_AHEAD,
   G2_CARRY_SPLIT,
   G2_CARRY_OLD,
   G2_CARRY_EARLY_ALL,
   G2_CARRY_EARLY_W,
   G2_CARRY_ALIAS,
   G2_CARRY_UNKNOWN_F,
   G2_CARRY_UNKNOWN_C,
   G2_CARRY_BUFFER,
   G2_CARRY_IMAGE,
   G2_CARRY_READS,
};

static void
g2_carry_split_done(void *data, bool ok)
{
}

static void
g2_carry_report(struct g2_carry *c)
{
   const uint64_t now = os_time_get_nano();

   if (!c->report_ns)
      c->report_ns = now;
   if (now - c->report_ns < 5000000000ull)
      return;
   mesa_logi("g2 carry: cmdbufs=%u idle=%u ahead=%u split=%u waits: old=%u early=%u vsw=%u "
             "alias=%u unknown_f=%u unknown_c=%u buffer=%u image=%u; reads_ahead=%u; early: "
             "builder=%u signal=%u shader=%u resume=%u secondary=%u",
             c->stat[0], c->stat[1], c->stat[2], c->stat[3], c->stat[4], c->stat[5], c->stat[6],
             c->stat[7], c->stat[8], c->stat[9], c->stat[10], c->stat[11], c->stat[12], c->early[0],
             c->early[1], c->early[2], c->early[3], c->early[4]);
   memset(c->stat, 0, sizeof(c->stat));
   memset(c->early, 0, sizeof(c->early));
   c->report_ns = now;
}

/* Whether what w lists may be read by the vertex/tiler work of a command buffer before it waits:
 * any buffer alive, unless bit 10 listed what its draws read (g2_track_early_reads()). Reads
 * through a device address only reach buffers that have one, with bit 7. */
static bool
g2_carry_reads(struct panvk_device *dev, struct g2_ranges *w, const struct g2_track *t)
{
   const unsigned opts = panvk_per_arch(g2_vt_track)();

   if (!(opts & 1024) || t->early_r_all)
      return true;
   if (t->early_global && g2_ranges_hit_bufs(dev, w, (opts & 128) ? 1 : 0))
      return true;
   return g2_ranges_overlap(w, &t->early_r);
}

/* The subqueues the vertex/tiler work of cmdbuf has to wait for before it starts. A command
 * buffer leaves out the waits its vertex/tiler work still owed at the end, and does not know what
 * ran before it, so nothing but this keeps it behind earlier work that wrote what it reads. Its
 * draws may read any buffer alive (bound ones, or through an address), so all of them count;
 * images read by vertex shaders were listed. Work that is done needs no wait: the caches were
 * flushed after it. */
static uint32_t
g2_carry_waits(struct panvk_device *dev, struct g2_carry *c, const struct g2_track *t,
               uint64_t done_seq, bool *ahead)
{
   uint32_t waits = 0;
   bool busy = false;

   c->stat[G2_CARRY_CMDBUF]++;
   u_foreach_bit(e, t->early_all)
      c->early[e]++;
   for (uint32_t k = 0; k < 2; k++) {
      if (c->q[k].any && !c->q[k].here && c->q[k].seq <= done_seq) {
         g2_ranges_clear(&c->q[k].w);
         c->q[k].any = false;
      }
      if (!c->q[k].any)
         continue;
      busy = true;

      enum g2_carry_stat why;
      if (!t->carry)
         why = G2_CARRY_OLD;
      else if (t->early_all)
         why = G2_CARRY_EARLY_ALL;
      else if (t->early_w)
         why = G2_CARRY_EARLY_W;
      else if (g2_track_aliased(dev))
         why = G2_CARRY_ALIAS;
      else if (c->q[k].w.all)
         why = k ? G2_CARRY_UNKNOWN_C : G2_CARRY_UNKNOWN_F;
      else if (g2_ranges_hit_bufs(dev, &c->q[k].w, 0) && g2_carry_reads(dev, &c->q[k].w, t))
         why = G2_CARRY_BUFFER;
      else if (g2_ranges_overlap(&c->q[k].w, &t->early_img))
         why = G2_CARRY_IMAGE;
      else {
         if (panvk_g2_diagnostics && g2_ranges_hit_bufs(dev, &c->q[k].w, 0))
            c->stat[G2_CARRY_READS]++;
         *ahead = true;
         continue;
      }
      c->stat[why]++;
      waits |= BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT + k);
   }
   if (!busy)
      c->stat[G2_CARRY_IDLE]++;
   else if (*ahead)
      c->stat[G2_CARRY_AHEAD]++;
   return waits;
}

/* The vertex/tiler work of cmdbuf went in behind waits. Adds what its other work writes. */
static void
g2_carry_add(struct g2_carry *c, const struct g2_track *t, uint32_t waits)
{
   for (uint32_t k = 0; k < 2; k++) {
      const uint32_t x = PANVK_SUBQUEUE_FRAGMENT + k;

      /* It may have waited for all before it on the way, too. */
      if ((waits & BITFIELD_BIT(x)) || (t->carry && !(t->open & BITFIELD_BIT(x)))) {
         g2_ranges_clear(&c->q[k].w);
         c->q[k].any = false;
      }
      for (uint32_t s = 0; s < 2; s++) {
         g2_ranges_merge(&c->q[k].w, &t->w[x][s]);
         if (x == PANVK_SUBQUEUE_FRAGMENT)
            g2_ranges_merge(&c->q[k].w, &t->w[PANVK_SUBQUEUE_VERTEX_TILER][s]);
      }
      c->q[k].any = c->q[k].here = true;
   }
}

static void
g2_carry_sent(struct g2_carry *c, uint64_t seq)
{
   for (uint32_t k = 0; c && k < 2; k++) {
      if (c->q[k].here)
         c->q[k].seq = seq;
      c->q[k].here = false;
   }
}
#endif

static VkResult
panvk_queue_submit_kbase(struct panvk_gpu_queue *queue, struct vk_queue_submit *vk_submit)
{
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);

   if (queue->kbase_lost || pan_kmod_kbase_csf_group_faulted(queue->kbase_group)) {
#if PAN_ARCH == 15
      panvk_per_arch(g2_mark_report)(dev);
#endif
      return vk_queue_set_lost(&queue->vk, "kbase: the queue group faulted");
   }

   uint64_t wait_seq = 0;
   if (vk_submit->wait_count) {
      uint32_t waits[vk_submit->wait_count];
      for (uint32_t i = 0; i < vk_submit->wait_count; i++)
         waits[i] = vk_sync_as_drm_syncobj(vk_submit->waits[i].sync)->syncobj;

      /* Nothing for the GPU to run (a present's release, a semaphore hand-off): the signals
       * stand for the waits, as one sync file, so nobody blocks here. They also stand for all
       * the queue was given before, which the waits may say nothing about. */
      if (!vk_submit->command_buffer_count && vk_submit->signal_count) {
         const uint64_t covered =
            pan_kmod_kbase_sync_csf_seq(waits, vk_submit->wait_count, queue->kbase_group);
         const uint64_t last = pan_kmod_kbase_csf_pending_seq(queue->kbase_group);
         int fd = pan_kmod_kbase_sync_merged_fd(waits, vk_submit->wait_count);
         if (fd != -2 && last > covered) {
            const int own = pan_kmod_kbase_csf_fence_fd(queue->kbase_group, last);
            int both = -1;
            if (own >= 0)
               both = fd >= 0 ? pan_kmod_kbase_sync_merge(fd, own) : dup(own);
            if (both >= 0) {
               if (fd >= 0)
                  close(fd);
               fd = both;
            } else {
               /* Done meanwhile, or no fence to be had: then it is this thread that waits. */
               pan_kmod_kbase_csf_wait(queue->kbase_group, last, INT64_MAX);
            }
            if (own >= 0)
               close(own);
         }
         if (fd != -2) {
            for (uint32_t i = 0; i < vk_submit->signal_count; i++) {
               const uint32_t h = vk_sync_as_drm_syncobj(vk_submit->signals[i].sync)->syncobj;
               if (fd >= 0)
                  dev->vk.sync->import_sync_file(dev->vk.sync, h, fd);
               else
                  dev->vk.sync->signal(dev->vk.sync, &h, 1);
            }
            if (fd >= 0)
               close(fd);
            return VK_SUCCESS;
         }
      }

      /* Signaled by our own earlier submissions: the rings wait for them on the GPU. */
      unsigned others = pan_kmod_kbase_sync_csf_split(waits, vk_submit->wait_count,
                                                      queue->kbase_group, &wait_seq);
      /* Somebody else's: the kernel tells the rings, as far as there is a sync file. */
      if (others)
         others = pan_kmod_kbase_csf_wait_foreign(queue->kbase_group, waits, others);
      if (others) {
         const uint64_t t0 = g2_now_ns();
         dev->vk.sync->wait(dev->vk.sync, waits, others, INT64_MAX,
                            DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL);
         const uint64_t waited = MAX2(g2_now_ns() - t0, 1);
         g2_extwait_ns += waited;
#if DETECT_OS_ANDROID
         p_atomic_inc(&panvk_g2_foreign_waits);
         p_atomic_add(&panvk_g2_foreign_wait_ns, waited);
#endif
      }
   }

   /* u_trace: each traced subqueue of a command buffer gets one flush; a command buffer that can
    * be submitted again also gets a clone stream copying its timestamps out. */
   const bool utrace = u_trace_should_process(&dev->utrace.utctx) &&
                       dev->kmod.dev->props.timestamp_frequency;
   unsigned max_calls = PANVK_SUBQUEUE_COUNT;
   for (uint32_t i = 0; i < vk_submit->command_buffer_count; i++)
      max_calls += PANVK_SUBQUEUE_COUNT * (utrace ? 2 : 1);
   struct panvk_utrace_flush_data *ut_data[utrace ? max_calls : 1];
   unsigned nr_ut = 0;
   struct pan_kmod_kbase_cs_call *calls = malloc(max_calls * sizeof(*calls));
   struct panvk_kbase_csf_done *d =
      malloc(sizeof(*d) +
             vk_submit->signal_count * (sizeof(uint64_t) + sizeof(uint32_t)));
   if (!calls || !d) {
      free(calls);
      free(d);
      return vk_queue_set_lost(&queue->vk, "out of memory submitting");
   }
   unsigned nr_calls = 0;

   pan_kmod_kbase_csf_use_doorbell(
      panvk_g2_live(PANVK_G2_LIVE_DOORBELL, debug_get_option_kbase_doorbell()));
   pan_kmod_kbase_csf_idle_flush(
      panvk_g2_live(PANVK_G2_LIVE_IDLE_FLUSH, debug_get_option_kbase_idle_flush()));
   const int64_t prewake = panvk_g2_live(PANVK_G2_LIVE_PREWAKE, debug_get_option_g2_prewake());
   pan_kmod_kbase_csf_keep_awake(prewake == 1 ? g2_awake_auto(queue) : CLAMP(prewake, 0, 100000));

   /* Resources a subqueue has not asked the firmware for yet come first. */
   for (uint32_t i = 0; i < vk_submit->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf =
         container_of(vk_submit->command_buffers[i], struct panvk_cmd_buffer, vk);
      for (uint32_t j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
         struct cs_builder *b = panvk_get_cs_builder(cmdbuf, j);
         struct panvk_subqueue *subq = &queue->subqueues[j];
         if (cs_is_empty(b) || !(b->req_resource_mask & ~subq->req_resource.mask))
            continue;
         calls[nr_calls++] = (struct pan_kmod_kbase_cs_call){
            .queue = j,
            .size = subq->req_resource.cs_buffer_size,
            .addr = subq->req_resource.cs_buffer_addr,
         };
         subq->req_resource.mask = get_resource_mask(j);
      }
   }

#if PAN_ARCH == 15
   if (!queue->g2_carry && vk_submit->command_buffer_count &&
       (panvk_per_arch(g2_vt_track)() & 64))
      queue->g2_carry = calloc(1, sizeof(*queue->g2_carry));
   struct g2_carry *carry = queue->g2_carry;
   if (!carry && vk_submit->command_buffer_count && (panvk_per_arch(g2_vt_track)() & 64)) {
      free(calls);
      free(d);
      return vk_queue_set_lost(&queue->vk, "out of memory submitting");
   }
   const uint64_t carry_done = carry ? pan_kmod_kbase_csf_done_seq(queue->kbase_group) : 0;
#endif

   for (uint32_t i = 0; i < vk_submit->command_buffer_count; i++) {
      struct panvk_cmd_buffer *cmdbuf =
         container_of(vk_submit->command_buffers[i], struct panvk_cmd_buffer, vk);
#if PAN_ARCH == 15
      uint32_t vt_waits = 0;
      bool vt_flush = false;
      bool signal_before = false;

      if (carry) {
         /* Without vertex/tiler work there is nothing to hold back, nor to wait on its behalf. */
         if (!cs_is_empty(&cmdbuf->state.cs[PANVK_SUBQUEUE_VERTEX_TILER].builder))
            vt_waits = g2_carry_waits(dev, carry, &cmdbuf->state.g2_track, carry_done, &vt_flush);
         bool split = false;
         for (uint32_t k = 0; k < 2; k++)
            split |= carry->q[k].here && (vt_waits & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT + k));
         if (split && !utrace && vk_submit->command_buffer_count <= 4 &&
             debug_get_option_g2_batch_split()) {
            signal_before = true;
            if (panvk_g2_diagnostics)
               panvk_g2_trace("batch_split cb=%u/%u waits=%u", i,
                              vk_submit->command_buffer_count, vt_waits);
         } else if (split) {
            pan_kmod_flush_bo_map_syncs(dev->kmod.dev);
            const uint64_t seq =
               pan_kmod_kbase_csf_submit(queue->kbase_group, calls, nr_calls,
                                         BITFIELD_MASK(PANVK_SUBQUEUE_COUNT), wait_seq, false,
                                         g2_carry_split_done, NULL);
            if (!seq) {
               free(calls);
               free(d);
               return vk_queue_set_lost(&queue->vk, "kbase: the submission was refused");
            }
            g2_carry_sent(carry, seq);
            carry->stat[G2_CARRY_SPLIT]++;
            nr_calls = 0;
            wait_seq = 0;
         }
         g2_carry_add(carry, &cmdbuf->state.g2_track, vt_waits);
      }
#endif
      for (uint32_t j = 0; j < PANVK_SUBQUEUE_COUNT; j++) {
         struct cs_builder *b = panvk_get_cs_builder(cmdbuf, j);
         assert(cs_is_valid(b));
         if (cs_is_empty(b))
            continue;
         calls[nr_calls++] = (struct pan_kmod_kbase_cs_call){
            .queue = j,
            .size = cs_root_chunk_size(b),
            .addr = cs_root_chunk_gpu_addr(b),
#if PAN_ARCH == 15
            .signal_before = signal_before,
            .wait_queues = j == PANVK_SUBQUEUE_VERTEX_TILER ? vt_waits : 0,
            /* Bit 9 (pricing only, unsafe): no flush ahead of the vertex/tiler work. */
            .flush = j == PANVK_SUBQUEUE_VERTEX_TILER && vt_flush &&
                     !(panvk_per_arch(g2_vt_track)() & 512),
#endif
         };
#if PAN_ARCH == 15
         signal_before = false;
#endif
      }

      for (uint32_t j = 0; utrace && j < PANVK_SUBQUEUE_COUNT; j++) {
         struct u_trace *ut = &cmdbuf->utrace.uts[j];
         if (!u_trace_has_points(ut))
            continue;

         struct panvk_utrace_flush_data *data = calloc(1, sizeof(*data));
         if (!data)
            continue;
         *data = (struct panvk_utrace_flush_data){
            .subqueue = j,
            .kbase_group = queue->kbase_group,
            .free_self = true,
         };
         util_dynarray_init(&data->clone_cs_bufs, NULL);

         struct u_trace clone_ut;
         if (!(cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT)) {
            u_trace_init(&clone_ut, &dev->utrace.utctx);
            struct panvk_utrace_clone_cs_ctx clone_ctx = {
               .dev = dev,
            };
            util_dynarray_init(&clone_ctx.cs_bufs, NULL);
            struct cs_builder clone_builder;
            panvk_per_arch(utrace_clone_init_builder)(&clone_builder, dev, &clone_ctx);
            u_trace_clone_append(u_trace_begin_iterator(ut), u_trace_end_iterator(ut),
                                 &clone_ut, &clone_builder, panvk_per_arch(utrace_copy_buffer));
            panvk_per_arch(utrace_clone_finish_builder)(&clone_builder);
            data->clone_cs_bufs = clone_ctx.cs_bufs;

            if (!cs_is_valid(&clone_builder)) {
               /* The command buffer keeps its own trace: it writes it again next time. */
               mesa_loge("utrace: clone CS builder invalid; dropping trace for this submit");
               u_trace_fini(&clone_ut);
               dev->utrace.utctx.delete_flush_data(&dev->utrace.utctx, data);
               continue;
            }
            calls[nr_calls++] = (struct pan_kmod_kbase_cs_call){
               .queue = j,
               .size = cs_root_chunk_size(&clone_builder),
               .addr = cs_root_chunk_gpu_addr(&clone_builder),
            };
            ut = &clone_ut;
         }
         ut_data[nr_ut++] = data;
         u_trace_flush(ut, data, dev->vk.current_frame, true);
      }
   }

   d->queue = queue;

   d->nr_signals = vk_submit->signal_count;
   d->signals = (uint32_t *)&d->gens[vk_submit->signal_count];
   for (uint32_t i = 0; i < vk_submit->signal_count; i++)
      d->signals[i] = vk_sync_as_drm_syncobj(vk_submit->signals[i].sync)->syncobj;

   /* Before submitting: the completion may run before the submit even returns. */
   pan_kmod_kbase_sync_submitted(d->signals, d->nr_signals, d->gens);
   pan_kmod_flush_bo_map_syncs(dev->kmod.dev);

   const uint64_t seq =
      pan_kmod_kbase_csf_submit(queue->kbase_group, calls, nr_calls,
                                BITFIELD_MASK(PANVK_SUBQUEUE_COUNT), wait_seq,
                                vk_submit->signal_count != 0, panvk_kbase_csf_done, d);
   free(calls);
#if PAN_ARCH == 15
   if (carry) {
      g2_carry_sent(carry, seq);
      if (panvk_per_arch(g2_vt_track)() & 256)
         g2_carry_report(carry);
   }
#endif
   for (unsigned i = 0; i < nr_ut; i++)
      ut_data[i]->kbase_seq = seq;
   if (nr_ut)
      u_trace_context_process(&dev->utrace.utctx, false);
   if (!seq) {
      /* Signal anyway, so nothing waits forever on work that was never sent. */
      panvk_kbase_csf_done(d, false);
      return vk_queue_set_lost(&queue->vk, "kbase: the submission was refused");
   }

   /* A sync file for what this submission signals, so exporting one (a present, a fence fd)
    * hands the wait to whoever consumes it instead of blocking the CPU here. d may already be
    * freed by the event thread: the handles come from the submit info. */
   if (vk_submit->signal_count) {
      uint32_t handles[vk_submit->signal_count];
      for (uint32_t i = 0; i < vk_submit->signal_count; i++)
         handles[i] = vk_sync_as_drm_syncobj(vk_submit->signals[i].sync)->syncobj;
      pan_kmod_kbase_sync_attach_csf(handles, vk_submit->signal_count, queue->kbase_group, seq);
      const int fd = pan_kmod_kbase_csf_fence_fd(queue->kbase_group, seq);
      if (fd >= 0) {
         pan_kmod_kbase_sync_attach_fd(handles, vk_submit->signal_count, fd);
         close(fd);
      }
   }

   const int64_t max_inflight = debug_get_option_kbase_max_inflight();
   if (max_inflight == -2 && vk_submit->signal_count) {
      /* Frame throttle: work within a frame overlaps freely, but a signalling submission waits
       * for the previous one, so the GPU queues at most about one frame ahead of the display. */
      if (queue->kbase_frame_seq) {
         struct timespec ts;
         clock_gettime(CLOCK_MONOTONIC, &ts);
         pan_kmod_kbase_csf_wait(queue->kbase_group, queue->kbase_frame_seq,
                                 (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec + 3000000000ll);
      }
      queue->kbase_frame_seq = seq;
   } else if (max_inflight >= 0) {
      uint64_t limit = max_inflight;
      const uint64_t frames = MAX2(debug_get_option_kbase_inflight_frames(), 0);
      if (frames) {
         const uint32_t present = __atomic_load_n(&panvk_g2_present_count, __ATOMIC_RELAXED);
         if (present != queue->kbase_present_id) {
            queue->kbase_present_id = present;
            queue->kbase_prev_frame_subs = queue->kbase_frame_subs;
            queue->kbase_frame_subs = 0;
         }
         queue->kbase_frame_subs++;
         limit = MAX2(limit, MIN2(frames * queue->kbase_prev_frame_subs, 64));
      }
      g2_inflight_limit = limit; /* for the statistics line only */
      if (seq > limit) {
         struct timespec ts;
         clock_gettime(CLOCK_MONOTONIC, &ts);
         pan_kmod_kbase_csf_wait(queue->kbase_group, seq - limit,
                                 (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec + 3000000000ll);
         if (panvk_g2_diagnostics)
            g2_blocked_ns += g2_now_ns() - ((uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec);
      }
   }

   if (PANVK_DEBUG(SYNC) || PANVK_DEBUG(TRACE)) {
      /* Tracing a submission that never completes still shows what it ran. */
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      const bool waited = pan_kmod_kbase_csf_wait(queue->kbase_group, seq,
                              (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec + 3000000000ll);
      const struct panvk_cs_sync64 *so = panvk_priv_mem_host_addr(queue->syncobjs);
      mesa_logi("kbase submission %" PRIu64 " %s: subqueue syncobjs %" PRIu64 " %" PRIu64
                " %" PRIu64 ", errors %u %u %u",
                seq, waited ? "done" : "TIMED OUT", so[0].seqno, so[1].seqno, so[2].seqno,
                so[0].error, so[1].error, so[2].error);
      if (PANVK_DEBUG(TRACE))
         panvk_queue_kbase_decode(queue, vk_submit);
      return panvk_per_arch(gpu_queue_check_status)(&queue->vk);
   }

   return VK_SUCCESS;
}

VkResult
panvk_per_arch(gpu_queue_submit)(struct vk_queue *vk_queue, struct vk_queue_submit *vk_submit)
{
   PAN_TRACE_FUNC(PAN_TRACE_VK_CSF);
   panvk_g2_adpf_note_thread();
   struct panvk_queue_submit_stack_storage stack_storage;
   struct panvk_queue_submit submit;
   VkResult result = VK_SUCCESS;

   if (vk_queue_is_lost(vk_queue))
      return VK_ERROR_DEVICE_LOST;

   if (vk_queue_submit_has_bind(vk_submit)) {
      struct panvk_gpu_queue *queue = container_of(vk_queue, struct panvk_gpu_queue, vk);
      return panvk_queue_vm_bind(vk_queue, vk_submit, queue->syncobj_handle);
   }

   struct panvk_gpu_queue *gpu_queue = container_of(vk_queue, struct panvk_gpu_queue, vk);
   if (gpu_queue->kbase_group) {
      const bool stats = PAN_ARCH == 15 && panvk_g2_diagnostics;
      const uint64_t enter_ns = stats ? g2_now_ns() : 0;
      g2_blocked_ns = 0;
      g2_extwait_ns = 0;
      result = panvk_queue_submit_kbase(gpu_queue, vk_submit);
      if (stats) {
         const uint64_t exit_ns = g2_now_ns();
         g2_submit_stats(enter_ns, exit_ns, g2_blocked_ns, g2_extwait_ns,
                         vk_submit->signal_count != 0, false);
         panvk_g2_cpu_mark('S', enter_ns, exit_ns, (g2_blocked_ns + g2_extwait_ns) / 1000);
      }
#if PAN_ARCH == 15
      if (stats) {
         panvk_per_arch(g2_pprof_dump)(to_panvk_device(vk_queue->base.device));
         panvk_per_arch(g2_cprof_dump)(to_panvk_device(vk_queue->base.device));
      }
#endif
      if (PAN_ARCH == 15 && result != VK_SUCCESS)
         panvk_g2_trace("submit failed result=%d", result);
      panvk_g2_ledger_tick();
      return result;
   }

   panvk_queue_submit_init(&submit, vk_queue);
   result = panvk_queue_submit_init_storage(&submit, vk_submit, &stack_storage);
   if (result != VK_SUCCESS)
      goto out;
   panvk_queue_submit_init_utrace(&submit, vk_submit);
   panvk_queue_submit_init_req_resource(&submit);
   panvk_queue_submit_init_waits(&submit, vk_submit);
   panvk_queue_submit_init_cmdbufs(&submit, vk_submit);
   panvk_queue_submit_init_signals(&submit, vk_submit);

   result = panvk_queue_submit_ioctl(&submit);
   if (result != VK_SUCCESS)
      goto out;

   panvk_queue_submit_process_signals(&submit, vk_submit);
   panvk_queue_submit_process_debug(&submit, vk_submit);

out:
   panvk_queue_submit_cleanup_storage(&submit, &stack_storage);
   return result;
}

static enum drm_panthor_group_priority
get_panthor_group_priority(const VkDeviceQueueCreateInfo *create_info)
{
   const VkDeviceQueueGlobalPriorityCreateInfoKHR *priority_info =
      vk_find_struct_const(create_info->pNext,
                           DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR);
   const VkQueueGlobalPriorityKHR priority =
      priority_info ? priority_info->globalPriority
                    : VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR;

   switch (priority) {
   case VK_QUEUE_GLOBAL_PRIORITY_LOW_KHR:
      return PANTHOR_GROUP_PRIORITY_LOW;
   case VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR:
      return PANTHOR_GROUP_PRIORITY_MEDIUM;
   case VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR:
      return PANTHOR_GROUP_PRIORITY_HIGH;
   case VK_QUEUE_GLOBAL_PRIORITY_REALTIME_KHR:
      return PANTHOR_GROUP_PRIORITY_REALTIME;
   default:
      UNREACHABLE("Invalid global priority");
   }
}

VkResult
panvk_per_arch(create_gpu_queue)(struct panvk_device *dev,
                                 const VkDeviceQueueCreateInfo *create_info,
                                 uint32_t queue_idx,
                                 struct vk_queue **out_queue)
{
   struct panvk_gpu_queue *queue = vk_zalloc(&dev->vk.alloc, sizeof(*queue), 8,
                                         VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!queue)
      return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   VkResult result =
      vk_queue_init(&queue->vk, &dev->vk, create_info, queue_idx);
   if (result != VK_SUCCESS)
      goto err_free_queue;

   int ret = pan_kmod_dev_is_kbase(dev->kmod.dev)
                ? 0
                : pan_kmod_sync_create(dev->kmod.dev, 0, &queue->syncobj_handle);
   if (ret) {
      result = panvk_errorf(dev, VK_ERROR_INITIALIZATION_FAILED,
                            "Failed to create our internal sync object");
      goto err_finish_queue;
   }

   result = init_tiler(queue);
   if (result != VK_SUCCESS)
      goto err_destroy_syncobj;

   const VkDeviceQueueShaderCoreControlCreateInfoARM *core_ctrl =
      vk_find_struct_const(create_info->pNext,
                           DEVICE_QUEUE_SHADER_CORE_CONTROL_CREATE_INFO_ARM);

   result = create_group(queue, get_panthor_group_priority(create_info),
                         vk_find_struct_const(create_info->pNext, DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR),
                         core_ctrl ? core_ctrl->shaderCoreCount : 0);
   if (result != VK_SUCCESS)
      goto err_cleanup_tiler;

   result = init_queue(queue);
   if (result != VK_SUCCESS)
      goto err_destroy_group;

   queue->vk.driver_submit = panvk_per_arch(gpu_queue_submit);
   *out_queue = &queue->vk;
   return VK_SUCCESS;

err_destroy_group:
   destroy_group(queue);

err_cleanup_tiler:
   cleanup_tiler(queue);

err_destroy_syncobj:
   if (!pan_kmod_dev_is_kbase(dev->kmod.dev))
      pan_kmod_sync_destroy(dev->kmod.dev, queue->syncobj_handle);

err_finish_queue:
   vk_queue_finish(&queue->vk);

err_free_queue:
   vk_free(&dev->vk.alloc, queue);
   return result;
}

void
panvk_per_arch(destroy_gpu_queue)(struct vk_queue *vk_queue)
{
   struct panvk_gpu_queue *queue = container_of(vk_queue, struct panvk_gpu_queue, vk);
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);

   cleanup_queue(queue);
   destroy_group(queue);
   cleanup_tiler(queue);
   free(queue->g2_carry);
   if (!pan_kmod_dev_is_kbase(dev->kmod.dev))
      pan_kmod_sync_destroy(dev->kmod.dev, queue->syncobj_handle);
   vk_queue_finish(&queue->vk);
   if (PAN_ARCH == 15 && panvk_g2_diagnostics && pan_kmod_dev_is_kbase(dev->kmod.dev)) {
      bool last_gpu_queue = true;
      vk_foreach_queue(other, &dev->vk) {
         if (other->queue_family_index == PANVK_QUEUE_FAMILY_GPU) {
            last_gpu_queue = false;
            break;
         }
      }
      if (last_gpu_queue)
         g2_submit_stats(0, g2_now_ns(), 0, 0, false, true);
   }
   vk_free(&dev->vk.alloc, queue);
}

VkResult
panvk_per_arch(gpu_queue_check_status)(struct vk_queue *vk_queue)
{
   struct panvk_gpu_queue *queue = container_of(vk_queue, struct panvk_gpu_queue, vk);
   struct panvk_device *dev = to_panvk_device(queue->vk.base.device);
   struct drm_panthor_group_get_state state = {
      .group_handle = queue->group_handle,
   };

   /* check for CS error and treat it as device lost */
   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      panvk_priv_mem_readback(queue->subqueues[i].context, 0,
                              struct panvk_cs_subqueue_context, subq_ctx) {
         if (subq_ctx->last_error != 0) {
            /* Check printf buffer one more time before exiting */
            u_printf_with_ctx(stdout, &dev->printf.ctx);

            return vk_queue_set_lost(&queue->vk, "CS_FAULT");
         }
      }
   }

   if (queue->kbase_group) {
      if (!queue->kbase_lost && !pan_kmod_kbase_csf_group_faulted(queue->kbase_group))
         return VK_SUCCESS;
      u_printf_with_ctx(stdout, &dev->printf.ctx);
#if PAN_ARCH == 15
      panvk_per_arch(g2_mark_report)(dev);
#endif
      return vk_queue_set_lost(&queue->vk, "kbase: the queue group faulted");
   }

   int ret = pan_kmod_ioctl(dev->drm_fd, DRM_IOCTL_PANTHOR_GROUP_GET_STATE,
                            &state);
   if (!ret && !state.state)
      return VK_SUCCESS;

   /* Check printf buffer one more time before exiting */
   u_printf_with_ctx(stdout, &dev->printf.ctx);

   vk_queue_set_lost(&queue->vk,
                     "group state: err=%d, state=0x%x, fatal_queues=0x%x", ret,
                     state.state, state.fatal_queues);

   return VK_ERROR_DEVICE_LOST;
}
