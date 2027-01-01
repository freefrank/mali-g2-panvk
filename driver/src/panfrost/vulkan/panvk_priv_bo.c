/*
 * Copyright © 2021 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>

#include "vk_alloc.h"
#include "vk_log.h"
#include "util/log.h"
#include "util/u_debug.h"
#include <inttypes.h>

#include "panvk_device.h"
#include "panvk_priv_bo.h"
#include "util/os_time.h"
#include "util/simple_mtx.h"

#include "kmod/kbase_kmod.h"
#include "kmod/pan_kmod.h"
#include "pan_props.h"

#include "genxml/decode.h"

uint64_t panvk_g2_priv_bytes;

bool
panvk_g2_log_alloc(void)
{
   static int enabled = -1;

   if (enabled < 0)
      enabled = debug_get_bool_option("PANVK_G2_LOG_ALLOC", false);
   return enabled;
}

DEBUG_GET_ONCE_NUM_OPTION(g2_mem_save, "PANVK_G2_MEM_SAVE", 57)

unsigned
panvk_g2_mem_save(void)
{
   return debug_get_option_g2_mem_save();
}

static struct {
   simple_mtx_t lock;
   struct {
      int64_t bytes, peak, count;
   } use[PANVK_G2_LEDGER_USES];
   int64_t idle;
   int64_t next_ns;
} g2_mem = {.lock = SIMPLE_MTX_INITIALIZER};

void
panvk_g2_ledger_add(enum panvk_g2_ledger_use use, int64_t bytes)
{
   if (likely(!pan_kmod_kbase_mem_ledger()))
      return;
   simple_mtx_lock(&g2_mem.lock);
   g2_mem.use[use].bytes += bytes;
   g2_mem.use[use].peak = MAX2(g2_mem.use[use].peak, g2_mem.use[use].bytes);
   g2_mem.use[use].count += bytes < 0 ? -1 : 1;
   simple_mtx_unlock(&g2_mem.lock);
}

void
panvk_g2_ledger_idle(int64_t bytes)
{
   if (unlikely(pan_kmod_kbase_mem_ledger()))
      p_atomic_add(&g2_mem.idle, bytes);
}

/* Bytes of the process's first mappings of kbase memory, those at their own GPU address: the memory of
 * every driver in the process, but not shader code. */
static uint64_t
g2_mem_mapped(void)
{
   char line[512];
   uint64_t sum = 0;
   FILE *f = fopen("/proc/self/maps", "re");
   if (!f)
      return 0;
   while (fgets(line, sizeof(line), f)) {
      uint64_t start, end, offset;
      if (sscanf(line, "%" SCNx64 "-%" SCNx64 " %*s %" SCNx64, &start, &end, &offset) == 3 &&
          start == offset && strstr(line, "/dev/mali"))
         sum += end - start;
   }
   fclose(f);
   return sum;
}

void
panvk_g2_ledger_report(const char *when)
{
   static const char *const names[PANVK_G2_LEDGER_USES] = {
      [PANVK_G2_LEDGER_OTHER] = "other",
      [PANVK_G2_LEDGER_APP] = "app",
      [PANVK_G2_LEDGER_TLS] = "tls",
      [PANVK_G2_LEDGER_WLS] = "wls",
      [PANVK_G2_LEDGER_DESC_POOL] = "desc-pool",
      [PANVK_G2_LEDGER_CMD_CS] = "cmd-cs",
      [PANVK_G2_LEDGER_CMD_DESC] = "cmd-desc",
      [PANVK_G2_LEDGER_CMD_TLS] = "cmd-tls",
      [PANVK_G2_LEDGER_SHADER] = "shader",
      [PANVK_G2_LEDGER_OBJECT] = "object",
      [PANVK_G2_LEDGER_IMAGE] = "image",
      [PANVK_G2_LEDGER_RING] = "ring",
      [PANVK_G2_LEDGER_POLY] = "poly",
   };
   const double mib = 1 << 20;

   if (likely(!pan_kmod_kbase_mem_ledger()))
      return;

   struct pan_kmod_kbase_mem k[PAN_KMOD_KBASE_MEM_KINDS];
   uint64_t peak, total = 0;
   pan_kmod_kbase_mem_stats(k, &peak);
   for (unsigned i = 0; i < PAN_KMOD_KBASE_MEM_EXPORT; i++)
      total += k[i].bytes;
   mesa_logi("panvk-mem: %s kbase %.1f MiB (%" PRIu64 " bytes) peak %.1f: buffers %.1f/%" PRIu64
             " grow %.1f/%" PRIu64 " of %.1f shader %.1f/%" PRIu64 " queues %.1f/%" PRIu64
             " tiler %.1f/%" PRIu64,
             when, total / mib, total, peak / mib,
             k[PAN_KMOD_KBASE_MEM_BUFFER].bytes / mib, k[PAN_KMOD_KBASE_MEM_BUFFER].count,
             k[PAN_KMOD_KBASE_MEM_GROW].bytes / mib, k[PAN_KMOD_KBASE_MEM_GROW].count,
             k[PAN_KMOD_KBASE_MEM_GROW].reserved / mib,
             k[PAN_KMOD_KBASE_MEM_EXEC].bytes / mib, k[PAN_KMOD_KBASE_MEM_EXEC].count,
             k[PAN_KMOD_KBASE_MEM_QUEUE].bytes / mib, k[PAN_KMOD_KBASE_MEM_QUEUE].count,
             k[PAN_KMOD_KBASE_MEM_TILER].bytes / mib, k[PAN_KMOD_KBASE_MEM_TILER].count);

   /* What the uses are parts of: all that comes from pan_kmod_bo_alloc. */
   int64_t rest = k[PAN_KMOD_KBASE_MEM_BUFFER].reserved + k[PAN_KMOD_KBASE_MEM_GROW].reserved +
                  k[PAN_KMOD_KBASE_MEM_EXEC].reserved + k[PAN_KMOD_KBASE_MEM_EXPORT].reserved;
   char text[768];
   int n = 0;
   simple_mtx_lock(&g2_mem.lock);
   for (unsigned i = 0; i < PANVK_G2_LEDGER_USES; i++) {
      rest -= g2_mem.use[i].bytes;
      if (g2_mem.use[i].peak && n < (int)sizeof(text))
         n += snprintf(text + n, sizeof(text) - n, " %s %.1f/%.1f/%" PRId64, names[i],
                       g2_mem.use[i].bytes / mib, g2_mem.use[i].peak / mib, g2_mem.use[i].count);
   }
   simple_mtx_unlock(&g2_mem.lock);
   mesa_logi("panvk-mem: use now/peak/count:%s unnamed %.1f (%" PRId64 " bytes)", n ? text : "", rest / mib,
             rest);

   const uint64_t own = k[PAN_KMOD_KBASE_MEM_BUFFER].bytes + k[PAN_KMOD_KBASE_MEM_GROW].reserved +
                        k[PAN_KMOD_KBASE_MEM_QUEUE].bytes;
   mesa_logi("panvk-mem: idle in command pools %.1f; dma-buf made %.1f/%" PRIu64 " imported %.1f/%" PRIu64
             " host %.1f/%" PRIu64 "; mali mappings of the process %.1f, buffers and queues above %.1f",
             p_atomic_read(&g2_mem.idle) / mib,
             k[PAN_KMOD_KBASE_MEM_EXPORT].bytes / mib, k[PAN_KMOD_KBASE_MEM_EXPORT].count,
             k[PAN_KMOD_KBASE_MEM_IMPORT].bytes / mib, k[PAN_KMOD_KBASE_MEM_IMPORT].count,
             k[PAN_KMOD_KBASE_MEM_HOST].bytes / mib, k[PAN_KMOD_KBASE_MEM_HOST].count,
             g2_mem_mapped() / mib, own / mib);
}

void
panvk_g2_ledger_tick(void)
{
   const int64_t period = pan_kmod_kbase_mem_ledger();
   if (likely(!period))
      return;
   if (period > 0) {
      const int64_t now = os_time_get_nano(), next = p_atomic_read(&g2_mem.next_ns);
      if (now < next || p_atomic_cmpxchg(&g2_mem.next_ns, next, now + period * 1000000000ll) != next)
         return;
   }
   panvk_g2_ledger_report("submit");
}

VkResult
panvk_priv_bo_create_for(struct panvk_device *dev, enum panvk_g2_ledger_use use, uint64_t size,
                         uint32_t flags, VkSystemAllocationScope scope, struct panvk_priv_bo **out)
{
   VkResult result;
   int ret;
   struct panvk_priv_bo *priv_bo =
      vk_zalloc(&dev->vk.alloc, sizeof(*priv_bo), 8, scope);

   if (!priv_bo)
      return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   struct pan_kmod_bo *bo =
      pan_kmod_bo_alloc(dev->kmod.dev, dev->kmod.vm, size, flags);
   if (!bo) {
      result = panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      goto err_free_priv_bo;
   }

   priv_bo->bo = bo;
   priv_bo->dev = dev;
   priv_bo->use = use;

   uint64_t total = p_atomic_add_return(&panvk_g2_priv_bytes,
                                        pan_kmod_bo_size(bo));
   if (pan_kmod_bo_size(bo) >= (1 << 20) && panvk_g2_log_alloc())
      mesa_logi("panvk-alloc: priv +%" PRIu64 " flags 0x%x, priv total %" PRIu64
                " MiB", (uint64_t)pan_kmod_bo_size(bo), flags, total >> 20);

   if (!(flags & PAN_KMOD_BO_FLAG_NO_MMAP)) {
      priv_bo->addr.host = pan_kmod_kbase_bo_host(bo);
      priv_bo->host_is_bo = priv_bo->addr.host != NULL;
      if (!priv_bo->host_is_bo)
         priv_bo->addr.host =
            pan_kmod_bo_mmap(bo, PROT_READ | PROT_WRITE, MAP_SHARED, NULL);
      if (priv_bo->addr.host == MAP_FAILED) {
         result = panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
         goto err_put_bo;
      }
   }

   struct pan_kmod_vm_op op = {
      .type = PAN_KMOD_VM_OP_TYPE_MAP,
      .va = {
         .start = PAN_KMOD_VM_MAP_AUTO_VA,
         .size = pan_kmod_bo_size(bo),
      },
      .map = {
         .bo = priv_bo->bo,
         .bo_offset = 0,
      },
   };

   if (!(dev->kmod.vm->flags & PAN_KMOD_VM_FLAG_AUTO_VA)) {
      enum panvk_va_heap_id heap = flags & PAN_KMOD_BO_FLAG_EXECUTABLE
                                      ? PANVK_EXEC_VA_HEAP
                                      : PANVK_NO_EXEC_VA_HEAP;
      op.va.start =
         panvk_as_alloc(dev, heap, op.va.size,
                        pan_choose_gpu_va_alignment(dev->kmod.vm, op.va.size));
      if (!op.va.start) {
         result = panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
         goto err_munmap_bo;
      }
   }

   ret = pan_kmod_vm_bind(dev->kmod.vm, PAN_KMOD_VM_OP_MODE_IMMEDIATE, &op, 1);
   if (ret) {
      result = panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      goto err_return_va;
   }

   priv_bo->addr.dev = op.va.start;

   panvk_address_binding_report(dev, NULL, priv_bo->addr.dev,
                                pan_kmod_bo_size(priv_bo->bo),
                                VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT);

   if (dev->debug.decode_ctx) {
      pandecode_inject_mmap(dev->debug.decode_ctx, priv_bo->addr.dev,
                            priv_bo->addr.host, pan_kmod_bo_size(priv_bo->bo),
                            NULL);
   }

   p_atomic_set(&priv_bo->refcnt, 1);
   panvk_g2_ledger_add(use, pan_kmod_bo_size(bo));

   *out = priv_bo;
   return VK_SUCCESS;

err_return_va:
   if (!(dev->kmod.vm->flags & PAN_KMOD_VM_FLAG_AUTO_VA)) {
      panvk_as_free(dev, op.va.start, op.va.size);
   }

err_munmap_bo:
   if (priv_bo->addr.host && !priv_bo->host_is_bo) {
      ret = os_munmap(priv_bo->addr.host, pan_kmod_bo_size(bo));
      assert(!ret);
   }

err_put_bo:
   pan_kmod_bo_put(bo);

err_free_priv_bo:
   vk_free(&dev->vk.alloc, priv_bo);
   return result;
}

VkResult
panvk_priv_bo_create(struct panvk_device *dev, uint64_t size, uint32_t flags,
                     VkSystemAllocationScope scope, struct panvk_priv_bo **out)
{
   return panvk_priv_bo_create_for(dev, PANVK_G2_LEDGER_OTHER, size, flags, scope, out);
}

void
panvk_priv_bo_flush(struct panvk_priv_bo *priv_bo, size_t offset, size_t size)
{
   assert(priv_bo->addr.host != NULL);
   pan_kmod_queue_bo_map_sync(priv_bo->bo, offset, priv_bo->addr.host + offset,
                              size, PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);
}

void
panvk_priv_bo_invalidate(struct panvk_priv_bo *priv_bo, size_t offset,
                         size_t size)
{
   assert(priv_bo->addr.host != NULL);
   pan_kmod_queue_bo_map_sync(priv_bo->bo, offset, priv_bo->addr.host + offset,
                              size,
                              PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE);
}

static void
panvk_priv_bo_destroy(struct panvk_priv_bo *priv_bo)
{
   struct panvk_device *dev = priv_bo->dev;

   panvk_address_binding_report(dev, NULL, priv_bo->addr.dev,
                                pan_kmod_bo_size(priv_bo->bo),
                                VK_DEVICE_ADDRESS_BINDING_TYPE_UNBIND_EXT);

   if (dev->debug.decode_ctx) {
      pandecode_inject_free(dev->debug.decode_ctx, priv_bo->addr.dev,
                            pan_kmod_bo_size(priv_bo->bo));
   }

   struct pan_kmod_vm_op op = {
      .type = PAN_KMOD_VM_OP_TYPE_UNMAP,
      .va = {
         .start = priv_bo->addr.dev,
         .size = pan_kmod_bo_size(priv_bo->bo),
      },
   };
   ASSERTED int ret =
      pan_kmod_vm_bind(dev->kmod.vm, PAN_KMOD_VM_OP_MODE_IMMEDIATE, &op, 1);
   assert(!ret);

   if (!(dev->kmod.vm->flags & PAN_KMOD_VM_FLAG_AUTO_VA)) {
      panvk_as_free(dev, op.va.start, op.va.size);
   }

   if (priv_bo->addr.host && !priv_bo->host_is_bo) {
      ret = os_munmap(priv_bo->addr.host, pan_kmod_bo_size(priv_bo->bo));
      assert(!ret);
   }

   uint64_t bo_size = pan_kmod_bo_size(priv_bo->bo);
   uint64_t total = p_atomic_add_return(&panvk_g2_priv_bytes, -(int64_t)bo_size);
   if (bo_size >= (1 << 20) && panvk_g2_log_alloc())
      mesa_logi("panvk-alloc: priv -%" PRIu64 ", priv total %" PRIu64 " MiB",
                bo_size, total >> 20);
   panvk_g2_ledger_add(priv_bo->use, -(int64_t)pan_kmod_bo_size(priv_bo->bo));

   pan_kmod_bo_put(priv_bo->bo);
   vk_free(&dev->vk.alloc, priv_bo);
}

void
panvk_priv_bo_unref(struct panvk_priv_bo *priv_bo)
{
   if (!priv_bo || p_atomic_dec_return(&priv_bo->refcnt))
      return;

   panvk_priv_bo_destroy(priv_bo);
}
