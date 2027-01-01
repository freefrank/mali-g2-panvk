/*
 * Copyright © 2018 Alyssa Rosenzweig
 * Copyright (C) 2019 Collabora, Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "panvk_device.h"
#include "panvk_g2_trace.h"
#include "panvk_mempool.h"
#include "panvk_priv_bo.h"

#include "kmod/kbase_kmod.h"
#include "kmod/pan_kmod.h"

#include "util/os_time.h"
#include "util/u_debug.h"

DEBUG_GET_ONCE_BOOL_OPTION(panvk_pool_flush_used, "PANVK_POOL_FLUSH_USED", true)

void
panvk_bo_pool_cleanup(struct panvk_bo_pool *bo_pool)
{
   simple_mtx_lock(&bo_pool->lock);
   list_for_each_entry_safe(struct panvk_priv_bo, bo, &bo_pool->free_bos,
                            node) {
      list_del(&bo->node);
      panvk_g2_ledger_idle(-(int64_t)pan_kmod_bo_size(bo->bo));
      panvk_priv_bo_unref(bo);
   }
   bo_pool->nr_free = bo_pool->low = 0;
   simple_mtx_unlock(&bo_pool->lock);
}

/* A BO left the free list, which is locked. */
static void
panvk_bo_pool_took(struct panvk_bo_pool *bo_pool)
{
   bo_pool->nr_free--;
   bo_pool->low = MIN2(bo_pool->low, bo_pool->nr_free);
}

/* Half of what stayed in the locked free list for two seconds goes to list. */
static void
panvk_bo_pool_trim(struct panvk_bo_pool *bo_pool, struct list_head *list)
{
   if (++bo_pool->returns % 32)
      return;

   const int64_t now = os_time_get_nano();
   if (now - bo_pool->looked_ns < 2000000000)
      return;

   if (bo_pool->looked_ns &&
       (panvk_g2_live(PANVK_G2_LIVE_MEM_SAVE, panvk_g2_mem_save()) & 16)) {
      for (unsigned n = DIV_ROUND_UP(bo_pool->low, 2); n; n--) {
         struct panvk_priv_bo *bo =
            list_first_entry(&bo_pool->free_bos, struct panvk_priv_bo, node);
         list_del(&bo->node);
         list_addtail(&bo->node, list);
         bo_pool->nr_free--;
      }
   }
   bo_pool->low = bo_pool->nr_free;
   bo_pool->looked_ns = now;
}

/* The BOs of list go to the free list of bo_pool. */
static void
panvk_bo_pool_return(struct panvk_bo_pool *bo_pool, struct list_head *list)
{
   if (unlikely(pan_kmod_kbase_mem_ledger())) {
      list_for_each_entry(struct panvk_priv_bo, bo, list, node)
         panvk_g2_ledger_idle(pan_kmod_bo_size(bo->bo));
   }
   struct list_head trimmed;
   list_inithead(&trimmed);
   simple_mtx_lock(&bo_pool->lock);
   bo_pool->nr_free += list_length(list);
   list_splicetail(list, &bo_pool->free_bos);
   panvk_bo_pool_trim(bo_pool, &trimmed);
   simple_mtx_unlock(&bo_pool->lock);
   list_inithead(list);

   list_for_each_entry_safe(struct panvk_priv_bo, bo, &trimmed, node) {
      list_del(&bo->node);
      panvk_g2_ledger_idle(-(int64_t)pan_kmod_bo_size(bo->bo));
      panvk_priv_bo_unref(bo);
   }
}

/* Knockoff u_upload_mgr. Uploads wherever we left off, allocating new entries
 * when needed.
 *
 * In "owned" mode, a single parent owns the entire pool, and the pool owns all
 * created BOs. All BOs are tracked and addable as
 * panvk_pool_get_bo_handles. Freeing occurs at the level of an entire pool.
 * This is useful for streaming uploads, where the batch owns the pool.
 *
 * In "unowned" mode, the pool is freestanding. It does not track created BOs
 * or hold references. Instead, the consumer must manage the created BOs. This
 * is more flexible, enabling non-transient CSO state or shader code to be
 * packed with conservative lifetime handling.
 */

static struct panvk_priv_bo *
panvk_pool_alloc_backing(struct panvk_pool *pool, size_t sz)
{
   size_t bo_sz = ALIGN_POT(MAX2(pool->base.slab_size, sz),
                            panvk_get_gpu_page_size(pool->dev));
   struct panvk_priv_bo *bo = NULL;

   /* If there's a free BO in our BO pool, let's pick it. */
   if (pool->bo_pool && bo_sz == pool->base.slab_size) {
      simple_mtx_lock(&pool->bo_pool->lock);
      if (!list_is_empty(&pool->bo_pool->free_bos)) {
         bo = list_first_entry(&pool->bo_pool->free_bos, struct panvk_priv_bo,
                               node);
         list_del(&bo->node);
         panvk_bo_pool_took(pool->bo_pool);
         panvk_g2_ledger_idle(-(int64_t)pan_kmod_bo_size(bo->bo));
      }
      simple_mtx_unlock(&pool->bo_pool->lock);
   }

   if (bo == NULL) {
      if (pool->big_bo_pool) {
         simple_mtx_lock(&pool->big_bo_pool->lock);
         list_for_each_entry_safe(struct panvk_priv_bo, pooled_bo,
                                  &pool->big_bo_pool->free_bos, node) {
            const size_t picked_bo_sz = pan_kmod_bo_size(pooled_bo->bo);
            /* check if we have any sufficient match */
            if (picked_bo_sz >= bo_sz) {
               bo = pooled_bo;
               list_del(&bo->node);
               panvk_bo_pool_took(pool->big_bo_pool);
               panvk_g2_ledger_idle(-(int64_t)picked_bo_sz);
               break;
            }
         }
         simple_mtx_unlock(&pool->big_bo_pool->lock);
      }

      if (bo == NULL) {
         /* We don't know what the BO will be used for, so let's flag it
          * RW and attach it to both the fragment and vertex/tiler jobs.
          * TODO: if we want fine grained BO assignment we should pass
          * flags to this function and keep the read/write,
          * fragment/vertex+tiler pools separate.
          */
         VkResult result =
            panvk_priv_bo_create_for(pool->dev, pool->props.use, bo_sz,
                                     pool->props.create_flags,
                                     VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &bo);

         /* Pool allocations are indirect, meaning there's no VkResult returned
          * and no way for the caller to know why the device memory allocation
          * failed. We want to propagate host allocation failures, so set
          * errno to -ENOMEM if panvk_priv_bo_create() returns
          * VK_ERROR_OUT_OF_HOST_MEMORY.
          * We expect the caller to check the returned pointer and catch the
          * host allocation failure with a call to panvk_error(). */
         if (result == VK_ERROR_OUT_OF_HOST_MEMORY) {
            assert(bo == NULL);
            errno = -ENOMEM;
         }
      }
   }

   if (bo == NULL)
      return NULL;

   if (pool->props.owns_bos) {
      if (pan_kmod_bo_size(bo->bo) == pool->base.slab_size)
         list_addtail(&bo->node, &pool->bos);
      else
         list_addtail(&bo->node, &pool->big_bos);
      pool->bo_count++;
   }

   size_t new_remaining_size = pan_kmod_bo_size(bo->bo) - sz;
   size_t prev_remaining_size =
      pool->transient_bo
         ? pan_kmod_bo_size(pool->transient_bo->bo) - pool->transient_offset
         : 0;

   /* If there's less room in the new BO after the allocation, we stick to the
    * previous one. We also don't hold on BOs that are bigger than the pool
    * allocation granularity, to avoid memory fragmentation (retaining a big
    * BO which has just one tiny allocation active is not great). */
   if (prev_remaining_size < new_remaining_size &&
       (pool->props.owns_bos || bo_sz <= pool->base.slab_size)) {
      if (!pool->props.owns_bos)
         panvk_priv_bo_unref(pool->transient_bo);

      pool->transient_bo = bo;
      pool->transient_offset = 0;
   }

   return bo;
}

struct panvk_priv_mem
panvk_pool_alloc_mem(struct panvk_pool *pool, struct panvk_pool_alloc_info info)
{
   struct panvk_physical_device *pdev =
      to_panvk_physical_device(pool->dev->vk.physical);

   /* Make sure objects allocated from shared BOs are aligned on a cacheline. */
   if (!pool->props.owns_bos &&
       (pool->props.create_flags & PAN_KMOD_BO_FLAG_WB_MMAP)) {
      info.alignment =
         MAX2(pdev->vk.properties.nonCoherentAtomSize, info.alignment);
   }

   assert(info.alignment == util_next_power_of_two(info.alignment));

   if (pool->props.needs_locking)
      simple_mtx_lock(&pool->lock);

   /* Find or create a suitable BO */
   struct panvk_priv_bo *bo = pool->transient_bo;
   unsigned offset = ALIGN_POT(pool->transient_offset, info.alignment);

   /* If we don't fit, allocate a new backing */
   if (unlikely(bo == NULL || offset + info.size > pan_kmod_bo_size(bo->bo))) {
      bo = panvk_pool_alloc_backing(pool, info.size);
      offset = 0;
   }

   pool->maps_dirty = true;

   if (bo != NULL && pool->transient_bo == bo) {
      pool->transient_offset = offset + info.size;
      if (!pool->props.owns_bos)
         panvk_priv_bo_ref(bo);
   }

   uint32_t flags = 0;

   if (pool->props.owns_bos)
      flags |= PANVK_PRIV_MEM_OWNED_BY_POOL;

   assert(!((uintptr_t)bo & 7));
   assert(!(flags & ~7));

   struct panvk_priv_mem ret = {
      .bo = (uintptr_t)bo | flags,
      .offset = offset,
   };

   if (pool->props.needs_locking)
      simple_mtx_unlock(&pool->lock);

   return ret;
}

static struct pan_ptr
panvk_pool_alloc_aligned(struct panvk_pool *pool, size_t sz, unsigned alignment)
{
   /* We just return the host/dev address, so callers can't
    * release the BO ref they acquired. */
   assert(pool->props.owns_bos);

   struct panvk_pool_alloc_info info = {
      .size = sz,
      .alignment = alignment,
   };
   struct panvk_priv_mem mem = panvk_pool_alloc_mem(pool, info);

   return (struct pan_ptr){
      .cpu = panvk_priv_mem_host_addr(mem),
      .gpu = panvk_priv_mem_dev_addr(mem),
   };
}
PAN_POOL_ALLOCATOR(struct panvk_pool, panvk_pool_alloc_aligned)

void
panvk_pool_init(struct panvk_pool *pool, struct panvk_device *dev,
                struct panvk_bo_pool *bo_pool,
                struct panvk_bo_pool *big_bo_pool,
                const struct panvk_pool_properties *props)
{
   memset(pool, 0, sizeof(*pool));
   pool->props = *props;
   simple_mtx_init(&pool->lock, mtx_plain);
   pan_pool_init(&pool->base, pool->props.slab_size);
   pool->dev = dev;
   pool->bo_pool = bo_pool;
   pool->big_bo_pool = big_bo_pool;

   list_inithead(&pool->bos);
   list_inithead(&pool->big_bos);

   if (props->prealloc)
      panvk_pool_alloc_backing(pool, pool->base.slab_size);
}

static void
panvk_pool_flush_all_maps(struct panvk_pool *pool)
{
   list_for_each_entry(struct panvk_priv_bo, bo, &pool->bos, node)
      panvk_priv_bo_flush(bo, 0, bo->bo->size);

   list_for_each_entry(struct panvk_priv_bo, bo, &pool->big_bos, node)
      panvk_priv_bo_flush(bo, 0, bo->bo->size);
}

void
panvk_pool_reset(struct panvk_pool *pool)
{
   /* Dirty lines left by an abandoned recording would be written back over
    * whatever the BO holds next time, past what that recording flushes. */
   if (pool->maps_dirty &&
       (pool->props.create_flags & PAN_KMOD_BO_FLAG_WB_MMAP))
      panvk_pool_flush_all_maps(pool);
   pool->maps_dirty = false;

   if (pool->bo_pool) {
      panvk_bo_pool_return(pool->bo_pool, &pool->bos);
   } else {
      list_for_each_entry_safe(struct panvk_priv_bo, bo, &pool->bos, node) {
         list_del(&bo->node);
         panvk_priv_bo_unref(bo);
      }
   }

   if (pool->big_bo_pool) {
      panvk_bo_pool_return(pool->big_bo_pool, &pool->big_bos);
   } else {
      list_for_each_entry_safe(struct panvk_priv_bo, bo, &pool->big_bos, node) {
         list_del(&bo->node);
         panvk_priv_bo_unref(bo);
      }
   }

   if (!pool->props.owns_bos)
      panvk_priv_bo_unref(pool->transient_bo);

   pool->bo_count = 0;
   pool->transient_bo = NULL;
}

void
panvk_pool_cleanup(struct panvk_pool *pool)
{
   panvk_pool_reset(pool);
}

void
panvk_pool_get_bo_handles(struct panvk_pool *pool, uint32_t *handles)
{
   unsigned idx = 0;

   list_for_each_entry(struct panvk_priv_bo, bo, &pool->bos, node)
      handles[idx++] = pan_kmod_bo_handle(bo->bo);

   list_for_each_entry(struct panvk_priv_bo, bo, &pool->big_bos, node)
      handles[idx++] = pan_kmod_bo_handle(bo->bo);
}

void
panvk_pool_flush_maps(struct panvk_pool *pool)
{
   /* Don't walk the buffers if we know the synchronization is not needed. */
   if (!(pool->props.create_flags & PAN_KMOD_BO_FLAG_WB_MMAP))
      return;

   /* Only [0, transient_offset) of the transient BO was written; the rest of
    * the 64 KB slab is clean (a reset flushes it all when it isn't), so don't
    * walk it line by line. PANVK_POOL_FLUSH_USED=0 flushes whole BOs. */
   const bool used_only = debug_get_option_panvk_pool_flush_used();

   list_for_each_entry(struct panvk_priv_bo, bo, &pool->bos, node) {
      size_t size = bo->bo->size;
      if (used_only && bo == pool->transient_bo)
         size = MIN2(size, pool->transient_offset);
      if (size)
         panvk_priv_bo_flush(bo, 0, size);
   }

   list_for_each_entry(struct panvk_priv_bo, bo, &pool->big_bos, node)
      panvk_priv_bo_flush(bo, 0, bo->bo->size);

   pool->maps_dirty = false;
}

void
panvk_pool_flush_maps_ends(struct panvk_pool *pool, const struct panvk_pool_end *ends,
                           unsigned count)
{
   if (!(pool->props.create_flags & PAN_KMOD_BO_FLAG_WB_MMAP))
      return;

   /* What lies past the end is clean for the same reason as in panvk_pool_flush_maps(). */
   list_for_each_entry(struct panvk_priv_bo, bo, &pool->bos, node) {
      size_t size = bo->bo->size;
      for (unsigned i = 0; i < count; i++) {
         if (ends[i].host == bo->addr.host)
            size = MIN2(size, ends[i].size);
      }
      if (size)
         panvk_priv_bo_flush(bo, 0, size);
   }

   list_for_each_entry(struct panvk_priv_bo, bo, &pool->big_bos, node)
      panvk_priv_bo_flush(bo, 0, bo->bo->size);

   pool->maps_dirty = false;
}

void
panvk_pool_invalidate_maps(struct panvk_pool *pool)
{
   /* Don't walk the buffers if we know the synchronization is not needed. */
   if (!(pool->props.create_flags & PAN_KMOD_BO_FLAG_WB_MMAP))
      return;

   list_for_each_entry(struct panvk_priv_bo, bo, &pool->bos, node)
      panvk_priv_bo_invalidate(bo, 0, bo->bo->size);

   list_for_each_entry(struct panvk_priv_bo, bo, &pool->big_bos, node)
      panvk_priv_bo_invalidate(bo, 0, bo->bo->size);
}
