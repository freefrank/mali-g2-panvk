/*
 * Copyright © 2021 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_PRIV_BO_H
#define PANVK_PRIV_BO_H

#include <vulkan/vulkan_core.h>

#include "util/list.h"
#include "util/u_atomic.h"

struct panvk_kmod_bo;

/* Used for internal object allocation. */
struct panvk_priv_bo {
   struct list_head node;
   uint64_t refcnt;
   struct panvk_device *dev;
   struct pan_kmod_bo *bo;
   struct {
      uint64_t dev;
      void *host;
   } addr;
   /* addr.host goes away with bo, there is nothing to unmap */
   bool host_is_bo;
   /* enum panvk_g2_ledger_use */
   uint8_t use;
};

/* PANVK_G2_MEM_LEDGER (debug.mesa.panvk.g2.mem.ledger), diagnostics: what GPU memory the driver has,
 * and what for. The number is the seconds between two reports in the log, made by the next submission;
 * below 0 every submission makes one. kbase_kmod.c counts all it gets from the kernel; the uses are
 * counted here, and what none of them claims is a line of its own. */
enum panvk_g2_ledger_use {
   PANVK_G2_LEDGER_OTHER,
   PANVK_G2_LEDGER_APP,       /* vkAllocateMemory, imports left out */
   PANVK_G2_LEDGER_TLS,
   PANVK_G2_LEDGER_WLS,
   PANVK_G2_LEDGER_DESC_POOL, /* vkCreateDescriptorPool */
   PANVK_G2_LEDGER_CMD_CS,    /* command buffers: command streams, descriptors, TLS and WLS of their own */
   PANVK_G2_LEDGER_CMD_DESC,
   PANVK_G2_LEDGER_CMD_TLS,
   PANVK_G2_LEDGER_SHADER,    /* code */
   PANVK_G2_LEDGER_OBJECT,    /* small memory of views, shaders, query pools and queues */
   PANVK_G2_LEDGER_IMAGE,     /* second copies and checksums of images */
   PANVK_G2_LEDGER_RING,      /* render pass descriptors */
   PANVK_G2_LEDGER_POLY,      /* geometry shader and tessellation heap, as reserved */
   PANVK_G2_LEDGER_USES,
};
void panvk_g2_ledger_add(enum panvk_g2_ledger_use use, int64_t bytes);
/* Blocks in the free lists of command pools: bytes in, below 0 out. */
void panvk_g2_ledger_idle(int64_t bytes);
void panvk_g2_ledger_report(const char *when);
/* At a submission: a report when one is due. */
void panvk_g2_ledger_tick(void);

/* PANVK_G2_MEM_SAVE (debug.mesa.panvk.g2.mem.save), default 57. Bits 0 to 2 are for kbase only. Bit 0, v15 with the core mask
 * of XRing O3, bit 2, v15 with any mask: thread stacks and
 * workgroup memory for as many cores as there are, not for every core ID up to the highest
 * (local_storage_cores). Bit 1: the heap for geometry shaders and tessellation gets memory as the GPU uses it, not
 * 128 MiB at the first such draw. Bit 3: one block of thread stacks, as large as the largest stack so far
 * needs, and not one for every stack size; smaller stacks use its stride. Bit 4: command pools give back
 * blocks they had no use for over some seconds. Live slot 19 changes these two. Bit 5:
 * descriptor pools are as large as their sets can need without YCbCr conversions. */
unsigned panvk_g2_mem_save(void);

/* G2 diagnostics: with debug.mesa.panvk.g2.log.alloc=1 (or PANVK_G2_LOG_ALLOC=1),
 * every internal BO and VkDeviceMemory of 1 MiB or more is logged with running
 * totals, to tell driver-side memory growth from the application's. */
bool panvk_g2_log_alloc(void);
extern uint64_t panvk_g2_priv_bytes;

VkResult panvk_priv_bo_create(struct panvk_device *dev, uint64_t size,
                              uint32_t flags, VkSystemAllocationScope scope,
                              struct panvk_priv_bo **out);
VkResult panvk_priv_bo_create_for(struct panvk_device *dev, enum panvk_g2_ledger_use use,
                                  uint64_t size, uint32_t flags, VkSystemAllocationScope scope,
                                  struct panvk_priv_bo **out);

static inline struct panvk_priv_bo *
panvk_priv_bo_ref(struct panvk_priv_bo *bo)
{
   assert(p_atomic_read(&bo->refcnt) > 0);
   p_atomic_inc(&bo->refcnt);
   return bo;
}

void panvk_priv_bo_flush(struct panvk_priv_bo *bo, size_t offset, size_t size);
void panvk_priv_bo_invalidate(struct panvk_priv_bo *bo, size_t offset, size_t size);

void panvk_priv_bo_unref(struct panvk_priv_bo *bo);

#endif
