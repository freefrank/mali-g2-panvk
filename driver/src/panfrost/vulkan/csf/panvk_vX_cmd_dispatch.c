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
#include "panvk_g2_track.h"
#include <unistd.h>

#include "util/hash_table.h"
#include "util/os_misc.h"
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

#if PAN_ARCH == 15
/* PANVK_G2_MARK=1 finds the dispatch a hang is in: every dispatch waits for the ones before it and
 * stores its number and size in memory the CPU can read, and a lost queue logs the last one with
 * its shader. The compile logs which SPIR-V module (by its blake3) each binary came from.
 * PANVK_G2_MARK_DIR=<directory>: the lost queue also writes the buffers of set 0 of the last
 * dispatches there (first MiB of each, as they were when it stopped), <address>.bin, listed in the log.
 * PANVK_G2_SKIP_CS lists binaries whose dispatches are dropped. Both are for debugging only. */
#define G2_MARK_ENTRIES 8192
#define G2_MARK_DESCS   32

struct g2_mark_entry {
   uint32_t hash, size;
   uint32_t local[3];
   bool indirect, precomp;
   uint64_t indirect_va;
   uint32_t desc_count;
   struct mali_buffer_packed desc[G2_MARK_DESCS];
};

struct panvk_g2_mark {
   struct panvk_priv_bo *bo;
   uint32_t next, reported;
   struct g2_mark_entry e[G2_MARK_ENTRIES];
};

DEBUG_GET_ONCE_BOOL_OPTION(g2_mark, "PANVK_G2_MARK", false)
DEBUG_GET_ONCE_OPTION(g2_skip_cs, "PANVK_G2_SKIP_CS", NULL)

/* The compute side of PANVK_G2_PASS_PROF: GPU timestamps around every dispatch and the number of
 * workgroups it ran, in a ring. Nothing waits for them. Every five seconds the finished ones go to
 * the trace file (`pprofcs` lines) for tools/analysis/pprofcs.py. */
#define CPROF_SLOTS 32768

struct g2_cprof_gpu {
   uint64_t begin, end;
   uint32_t wg[4];
};

struct panvk_g2_cprof {
   struct panvk_priv_bo *bo;
   uint32_t next, dumped;
   int64_t last_ns;
   struct {
      uint32_t id, hash, size;
      uint16_t local[3];
      bool indirect, precomp;
   } info[CPROF_SLOTS];
};

static void
g2_cprof_init(struct panvk_device *dev)
{
   if (!debug_get_num_option("PANVK_G2_PASS_PROF", 0) || !panvk_g2_diagnostics)
      return;

   struct panvk_g2_cprof *p = calloc(1, sizeof(*p));
   if (!p)
      return;
   if (panvk_priv_bo_create(dev, CPROF_SLOTS * sizeof(struct g2_cprof_gpu), 0,
                            VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &p->bo) != VK_SUCCESS) {
      free(p);
      return;
   }
   p->last_ns = os_time_get_nano();
   dev->g2_cprof = p;
}

static void
g2_cprof_finish(struct panvk_device *dev)
{
   if (!dev->g2_cprof)
      return;
   panvk_priv_bo_unref(dev->g2_cprof->bo);
   free(dev->g2_cprof);
   dev->g2_cprof = NULL;
}

void
panvk_per_arch(g2_cprof_dump)(struct panvk_device *dev)
{
   struct panvk_g2_cprof *p = dev->g2_cprof;
   const int64_t now = os_time_get_nano();
   const int64_t last = p ? p_atomic_read(&p->last_ns) : 0;

   if (!p || !panvk_g2_dumping() ||
       now - last < (panvk_g2_profile_pid ? 100000000ll : 5000000000ll) ||
       p_atomic_cmpxchg(&p->last_ns, last, now) != last)
      return;
   /* The newest ones may not have run yet. */
   const uint32_t next = p_atomic_read(&p->next);
   if (panvk_g2_profile_pid ? next == p->dumped : next < 2048)
      return;
   const uint32_t end = panvk_g2_profile_pid ? next : next - 1024;
   const uint32_t begin = end - MIN2(end - MIN2(p->dumped, end), CPROF_SLOTS - 8192);
   const struct g2_cprof_gpu *gpu = p->bo->addr.host;
   char text[8192];
   int length = 0;

   p->dumped = end;
   panvk_g2_trace("pprofcs begin freq=%" PRIu64, dev->kmod.dev->props.timestamp_frequency);
   for (uint32_t i = begin; i != end; i++) {
      const struct g2_cprof_gpu *g = &gpu[i % CPROF_SLOTS];
      __typeof__(p->info[0]) in = p->info[i % CPROF_SLOTS];

      length += snprintf(text + length, sizeof(text) - length,
                         " pprofcs %u %08x %u %ux%ux%u %ux%ux%u %s%s %" PRIu64 " %" PRIu64 "\n", i,
                         in.hash, in.size, in.local[0], in.local[1], in.local[2], g->wg[0],
                         g->wg[1], g->wg[2], in.precomp ? "p" : "s", in.indirect ? "i" : "d",
                         g->begin, g->end);
      if (length > (int)sizeof(text) - 256) {
         panvk_g2_trace_block(text, length);
         length = 0;
      }
   }
   panvk_g2_trace_block(text, length);
}

static void
g2_trace_dep(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader *shader,
             const struct panvk_dispatch_info *info, uint32_t id);

/* Before the dispatch, after its registers and its scoreboard slot are set. Returns the slot. */
uint32_t
panvk_per_arch(g2_cprof_begin)(struct panvk_cmd_buffer *cmdbuf,
                               const struct panvk_shader_variant *cs, bool indirect, bool precomp)
{
   struct panvk_g2_cprof *p = to_panvk_device(cmdbuf->vk.base.device)->g2_cprof;

   if (likely(!p) || !panvk_g2_recording())
      return 0;

   const uint32_t id = p_atomic_inc_return(&p->next) - 1;
   const uint32_t s = id % CPROF_SLOTS;
   p->info[s].id = id;
   if (panvk_g2_profile_pid)
      panvk_g2_trace("dispatch_id %u precomp=%u", id, precomp);
   memset((struct g2_cprof_gpu *)p->bo->addr.host + s, 0, sizeof(struct g2_cprof_gpu));
   p->info[s].hash = cs->bin_ptr ? _mesa_hash_data(cs->bin_ptr, cs->bin_size) : 0;
   p->info[s].size = cs->bin_size;
   p->info[s].local[0] = cs->cs.local_size.x;
   p->info[s].local[1] = cs->cs.local_size.y;
   p->info[s].local[2] = cs->cs.local_size.z;
   p->info[s].indirect = indirect;
   p->info[s].precomp = precomp;

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   struct cs_index addr = cs_scratch_reg64(b, CS_REG_SCRATCH_COUNT - 2);
   struct cs_async_op now = cs_now();

   now.signal_slot = SB_ID(DEFERRED_SYNC);
   cs_move64_to(b, addr, p->bo->addr.dev + s * sizeof(struct g2_cprof_gpu));
   cs_store(b, cs_sr_reg_tuple(b, COMPUTE, JOB_SIZE_X, 3), addr, BITFIELD_MASK(3),
            offsetof(struct g2_cprof_gpu, wg));
   cs_flush_stores(b);
   cs_store_state(b, addr, offsetof(struct g2_cprof_gpu, begin), MALI_CS_STATE_TIMESTAMP, now);
   return s + 1;
}

void
panvk_per_arch(g2_cprof_end)(struct panvk_cmd_buffer *cmdbuf, uint32_t slot)
{
   if (likely(!slot))
      return;

   const struct panvk_g2_cprof *p = to_panvk_device(cmdbuf->vk.base.device)->g2_cprof;
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   struct cs_index addr = cs_scratch_reg64(b, CS_REG_SCRATCH_COUNT - 2);

   cs_move64_to(b, addr, p->bo->addr.dev + (slot - 1) * sizeof(struct g2_cprof_gpu));
   cs_store_state(b, addr, offsetof(struct g2_cprof_gpu, end), MALI_CS_STATE_TIMESTAMP,
                  cs_defer_indirect());
}

void
panvk_per_arch(g2_mark_init)(struct panvk_device *dev)
{
   g2_cprof_init(dev);
   if (!debug_get_option_g2_mark())
      return;

   struct panvk_g2_mark *m = calloc(1, sizeof(*m));
   if (!m)
      return;
   if (panvk_priv_bo_create(dev, 4096, PAN_KMOD_BO_FLAG_GPU_UNCACHED,
                            VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &m->bo) != VK_SUCCESS) {
      free(m);
      return;
   }
   memset(m->bo->addr.host, 0, 16);
   dev->g2_mark = m;
   mesa_logi("panvk mark: on");
}

void
panvk_per_arch(g2_mark_finish)(struct panvk_device *dev)
{
   g2_cprof_finish(dev);
   if (!dev->g2_mark)
      return;
   panvk_priv_bo_unref(dev->g2_mark->bo);
   free(dev->g2_mark);
   dev->g2_mark = NULL;
}

/* The CPU has most GPU memory at the same address; the kernel tells what is not mapped. */
bool
panvk_per_arch(g2_mark_read)(uint64_t va, void *out, size_t size)
{
   int fd[2];
   if (pipe(fd))
      return false;
   bool ok = true;
   for (size_t done = 0; ok && done < size; done += 4096) {
      const size_t n = MIN2(size - done, 4096);
      ok = write(fd[1], (const void *)(uintptr_t)(va + done), n) == (ssize_t)n &&
           read(fd[0], (char *)out + done, n) == (ssize_t)n;
   }
   close(fd[0]);
   close(fd[1]);
   return ok;
}

static void
g2_mark_buffers(const struct g2_mark_entry *e)
{
   const char *dir = os_get_option("PANVK_G2_MARK_DIR");
   uint32_t *data = dir ? malloc(1 << 20) : NULL;

   if (e->indirect_va)
      mesa_loge("panvk mark:      arguments at %" PRIx64, e->indirect_va);
   for (uint32_t i = 0; data && i < e->desc_count; i++) {
      pan_unpack(&e->desc[i], BUFFER, buf);
      if (buf.type != MALI_DESCRIPTOR_TYPE_BUFFER || !buf.address || !buf.size)
         continue;
      const size_t size = MIN2(buf.size & ~3u, 1u << 20);
      const bool ok = panvk_per_arch(g2_mark_read)(buf.address, data, size);
      mesa_loge("panvk mark:      desc %u: %" PRIx64 " size %u%s: %x %x %x %x %x %x %x %x", i,
                (uint64_t)buf.address, (unsigned)buf.size, ok ? "" : " (not readable)",
                ok ? data[0] : 0, ok && size > 4 ? data[1] : 0, ok && size > 8 ? data[2] : 0,
                ok && size > 12 ? data[3] : 0, ok && size > 16 ? data[4] : 0,
                ok && size > 20 ? data[5] : 0, ok && size > 24 ? data[6] : 0,
                ok && size > 28 ? data[7] : 0);
      char path[256];
      snprintf(path, sizeof(path), "%s/%" PRIx64 ".bin", dir, (uint64_t)buf.address);
      FILE *f = ok ? fopen(path, "wb") : NULL;
      if (f) {
         fwrite(data, 1, size, f);
         fclose(f);
      }
   }
   free(data);
}

void
panvk_per_arch(g2_mark_report)(struct panvk_device *dev)
{
   struct panvk_g2_mark *m = dev->g2_mark;

   if (!m || p_atomic_xchg(&m->reported, 1))
      return;
   const volatile uint32_t *v = m->bo->addr.host;
   const uint32_t id = v[0];
   mesa_loge("panvk mark: last dispatch %u of %u, size %ux%ux%u", id, p_atomic_read(&m->next),
             v[1], v[2], v[3]);
   /* The ones before it, too: a loop often comes from what they wrote. */
   for (uint32_t i = id; i && id - i < 24; i--) {
      const struct g2_mark_entry *e = &m->e[i % G2_MARK_ENTRIES];
      mesa_loge("panvk mark:   %u: %s %08x (%u bytes), workgroup %ux%ux%u%s", i,
                e->precomp ? "driver" : "shader", e->hash, e->size, e->local[0], e->local[1],
                e->local[2], e->indirect ? ", indirect" : "");
      g2_mark_buffers(e);
   }
}

/* After the registers of the dispatch are set. */
void
panvk_per_arch(g2_mark_dispatch)(struct panvk_cmd_buffer *cmdbuf,
                                 const struct panvk_shader_variant *cs, uint64_t indirect_va,
                                 bool indirect, bool precomp)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_g2_mark *m = dev->g2_mark;

   if (likely(!m))
      return;

   const uint32_t id = p_atomic_inc_return(&m->next);
   struct g2_mark_entry *e = &m->e[id % G2_MARK_ENTRIES];
   *e = (struct g2_mark_entry){
      .hash = cs->bin_ptr ? _mesa_hash_data(cs->bin_ptr, cs->bin_size) : 0,
      .size = cs->bin_size,
      .local = {cs->cs.local_size.x, cs->cs.local_size.y, cs->cs.local_size.z},
      .indirect = indirect,
      .precomp = precomp,
      .indirect_va = indirect_va,
   };
   const struct panvk_descriptor_set *set = cmdbuf->state.compute.desc_state.sets[0];
   if (set && set->descs.host && !precomp) {
      const struct panvk_opaque_desc *descs = set->descs.host;
      e->desc_count = MIN2(set->desc_count, G2_MARK_DESCS);
      for (uint32_t i = 0; i < e->desc_count; i++)
         memcpy(&e->desc[i], &descs[i], sizeof(e->desc[i]));
   }

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   cs_wait_slots(b, dev->csf.sb.all_iters_mask);
   cs_move32_to(b, cs_scratch_reg32(b, 0), 0);
   cs_flush_caches(b, MALI_CS_FLUSH_MODE_CLEAN, MALI_CS_FLUSH_MODE_CLEAN,
                   MALI_CS_OTHER_FLUSH_MODE_NONE, cs_scratch_reg32(b, 0),
                   cs_defer(SB_IMM_MASK, SB_ID(IMM_FLUSH)));
   cs_wait_slot(b, SB_ID(IMM_FLUSH));
   cs_move64_to(b, cs_scratch_reg64(b, 0), m->bo->addr.dev);
   cs_move32_to(b, cs_scratch_reg32(b, 2), id);
   cs_store32(b, cs_scratch_reg32(b, 2), cs_scratch_reg64(b, 0), 0);
   cs_store(b, cs_sr_reg_tuple(b, COMPUTE, JOB_SIZE_X, 3), cs_scratch_reg64(b, 0),
            BITFIELD_MASK(3), 4);
   cs_flush_stores(b);
}

static bool
g2_skip_cs(const struct panvk_shader_variant *cs)
{
   const char *list = debug_get_option_g2_skip_cs();
   if (likely(!list) || !cs || !cs->bin_ptr)
      return false;

   char hash[9];
   snprintf(hash, sizeof(hash), "%08x", _mesa_hash_data(cs->bin_ptr, cs->bin_size));
   return strstr(list, hash) != NULL;
}
#endif

void panvk_per_arch(cmd_signal_barrier)(
   struct panvk_cmd_buffer *cmdbuf, enum panvk_csf_barrier barrier)
{
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
#if PAN_ARCH == 15
   if (!cmdbuf->state.g2_cunk_tag)
      G2_CUNK_TAG(cmdbuf, 7);
#endif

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
#if PAN_ARCH == 15
   if (desc_count == 1 && cs_desc_state->driver_set.dev_addr &&
       cs_desc_state->driver_set.size == PANVK_DESCRIPTOR_SIZE) {
      compute_state_set_dirty(cmdbuf, DESC_STATE);
      return VK_SUCCESS;
   }
#endif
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
alloc_wls_block(struct panvk_cmd_buffer *cmdbuf, uint32_t size)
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

static uint64_t
alloc_wls(struct panvk_cmd_buffer *cmdbuf, uint32_t size)
{
   if (PAN_ARCH != 15 || !(pan_g2_bda_push() & BITFIELD_BIT(9)))
      return alloc_wls_block(cmdbuf, size);

   uint64_t gpu = alloc_wls_block(cmdbuf, size + PAN_G2_WLS_MIN_LO);
   if (gpu && (uint32_t)gpu < PAN_G2_WLS_MIN_LO)
      gpu += PAN_G2_WLS_MIN_LO;
   return gpu;
}

#if PAN_ARCH == 15
DEBUG_GET_ONCE_BOOL_OPTION(g2_wls_pad, "PANVK_G2_WLS_PAD", !DETECT_OS_ANDROID)
DEBUG_GET_ONCE_NUM_OPTION(g2_dispatch_pack, "PANVK_G2_DISPATCH_PACK", 0)
DEBUG_GET_ONCE_NUM_OPTION(g2_task_threads, "PANVK_G2_TASK_THREADS", DETECT_OS_ANDROID ? 4 : 3)
DEBUG_GET_ONCE_BOOL_OPTION(g2_indirect_reg_task, "PANVK_G2_INDIRECT_REG_TASK", false)

static unsigned
g2_indirect_task_increment(const struct panvk_shader_variant *cs,
                           const struct pan_kmod_dev_props *props, unsigned increment)
{
   if (increment <= 1 || cs->gs.poly || cs->info.work_reg_count <= 32 ||
       !cs->info.wls_size || cs->info.has_shader_clk_instr)
      return increment;

   const struct pan_compute_dim *local = &cs->cs.local_size;
   const unsigned threads = local->x * local->y * local->z;
   const unsigned resident = pan_compute_max_thread_count(props, cs->info.work_reg_count);
   const unsigned per_task = DIV_ROUND_UP(resident, props->max_tasks_per_core);
   return CLAMP(per_task / threads, 1u, increment);
}

static unsigned
g2_task_budget(const struct panvk_shader_variant *cs, unsigned setting)
{
   /* Mode 4 leaves image dispatches alone on Android. */
   if (!cs->info.reads_images) {
      const struct pan_compute_dim *local = &cs->cs.local_size;
      return (setting == 3 || setting == 4) && local->x == 64 &&
             local->y == 1 && local->z == 1 ? 128 : 0;
   }
   if (setting == 4)
      return 0;
   if (setting == 2 || setting == 3)
      return cs->info.cs.g2_horizontal_filter && !cs->info.contains_barrier &&
             !cs->info.has_shader_clk_instr ? 256 : 0;
   if (setting != 1)
      return setting;

   const struct valhall_stats *stats = &cs->info.stats.valhall;
   if (cs->info.work_reg_count <= 32 || cs->info.stats.isa != PAN_STAT_VALHALL ||
       cs->info.contains_barrier ||
       cs->info.has_shader_clk_instr || stats->ls > stats->t ||
       !stats->instrs || stats->t < 8 || stats->t * 10 < stats->instrs)
      return 0;

   return 256;
}

static unsigned
g2_buffer_task_increment(const struct panvk_shader_variant *cs,
                         const struct pan_compute_dim *dim, unsigned cores,
                         unsigned increment, unsigned budget)
{
   const struct pan_compute_dim *local = &cs->cs.local_size;
   const struct valhall_stats *stats = &cs->info.stats.valhall;
   /* Pair only short tasks with light memory traffic. A two-buffer
    * transform with four load/store instructions regresses on MC16.
    */
   if (increment != 1 || budget < 128 || !cores || dim->x / 2 < 4 * cores ||
       dim->y != 1 || dim->z != 1 || local->x != 64 || local->y != 1 ||
       local->z != 1 || cs->gs.poly || cs->info.reads_images ||
       cs->info.work_reg_count > 32 || cs->info.wls_size || cs->info.tls_size ||
       cs->info.contains_barrier || cs->info.has_shader_clk_instr ||
       cs->info.stats.isa != PAN_STAT_VALHALL || !stats->instrs ||
       stats->instrs > 32 || stats->loops || stats->t ||
       !stats->ls || stats->ls > 3)
      return increment;
   return 2;
}

static unsigned
g2_image_task_increment(const struct panvk_shader_variant *cs,
                        const struct pan_compute_dim *dim, unsigned cores,
                        unsigned increment, unsigned budget)
{
   const struct pan_compute_dim *local = &cs->cs.local_size;
   if (!cs->info.reads_images || cs->info.wls_size || cs->info.tls_size ||
       cs->gs.poly || dim->z != 1 || dim->y < 2 || local->z != 1 ||
       local->x < 2 || local->y < 2 || !cores)
      return increment;

   const unsigned groups = MIN2(budget, 256u) / (local->x * local->y);
   if (groups <= increment || groups > dim->x ||
       (uint64_t)(dim->x / groups) * dim->y < 4u * cores)
      return increment;

   return groups;
}
#endif

/* The size of the shared memory of one workgroup. The instances lie back to back, so a shader that
 * goes past the end of its shared variables writes into another workgroup that is running. The usual
 * parallel prefix sum does that when it has one invocation per element: half of them would do, and
 * the rest reaches up to twice the array. Other GPUs hand out shared memory in steps of 512 bytes or
 * more, or check the bounds, and games ship with such shaders. Leave as much room again behind the
 * small sizes. */
static unsigned
g2_wls_size(unsigned size)
{
#if PAN_ARCH == 15
   if (size && size <= 4096 && debug_get_option_g2_wls_pad())
      return pan_wls_adjust_size(size) * 2;
#endif
   return size;
}

uint64_t
panvk_per_arch(cmd_dispatch_prepare_tls)(
   struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader_variant *cs,
   const struct pan_compute_dim *dim, bool indirect, bool *copy_tls)
{
   *copy_tls = cs->info.tls_size != 0;
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(cmdbuf->vk.base.device->physical);

#if PAN_ARCH == 15
   const bool empty = !cs->info.tls_size && !cs->info.wls_size &&
                      (debug_get_option_g2_dispatch_pack() & 2);
   if (empty && cmdbuf->state.tls.empty_compute_tsd)
      return cmdbuf->state.tls.empty_compute_tsd;
#endif

   struct pan_ptr tsd = panvk_cmd_alloc_desc(cmdbuf, LOCAL_STORAGE);
   if (!tsd.gpu)
      return tsd.gpu;

   struct pan_tls_info tlsinfo = {
      .tls.size = cs->info.tls_size,
      .wls.size = g2_wls_size(cs->info.wls_size),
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
#if PAN_ARCH == 15
      cmdbuf->wls.active_bytes += wls_total_size;
#endif
   }

   cmdbuf->state.tls.info.tls.size =
      MAX2(cs->info.tls_size, cmdbuf->state.tls.info.tls.size);

   if (!cmdbuf->state.tls.desc.gpu) {
      cmdbuf->state.tls.desc = panvk_cmd_alloc_desc(cmdbuf, LOCAL_STORAGE);
      if (!cmdbuf->state.tls.desc.gpu)
         return 0;
   }

   GENX(pan_emit_tls)(&tlsinfo, tsd.cpu);
#if PAN_ARCH == 15
   struct panvk_tls_state *tls = &cmdbuf->state.tls;
   if (*copy_tls && (debug_get_option_g2_dispatch_pack() & 8) &&
       tls->patch_count < ARRAY_SIZE(tls->patch)) {
      tls->patch[tls->patch_count++] = tsd.cpu;
      *copy_tls = false;
   }
   if (empty)
      tls->empty_compute_tsd = tsd.gpu;
#endif

   return tsd.gpu;
}

void
panvk_per_arch(cmd_emit_compute_grid)(struct cs_builder *b,
                                     const struct pan_compute_dim *dim)
{
#if PAN_ARCH == 15
   if (debug_get_option_g2_dispatch_pack() & 1) {
      static_assert(MALI_COMPUTE_SR_JOB_OFFSET_Y == MALI_COMPUTE_SR_JOB_OFFSET_X + 1, "grid register pair");
      static_assert(MALI_COMPUTE_SR_JOB_SIZE_X == MALI_COMPUTE_SR_JOB_OFFSET_Z + 1, "grid register pair");
      static_assert(MALI_COMPUTE_SR_JOB_SIZE_Z == MALI_COMPUTE_SR_JOB_SIZE_Y + 1, "grid register pair");
      cs_move64_to(b, cs_sr_reg64(b, COMPUTE, JOB_OFFSET_X), 0);
      if (dim) {
         cs_move64_to(b, cs_sr_reg64(b, COMPUTE, JOB_OFFSET_Z),
                      (uint64_t)dim->x << 32);
         cs_move64_to(b, cs_sr_reg64(b, COMPUTE, JOB_SIZE_Y),
                      ((uint64_t)dim->z << 32) | dim->y);
      } else {
         cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_Z), 0);
      }
      return;
   }
#endif

   cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_X), 0);
   cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_Y), 0);
   cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_Z), 0);
   if (dim) {
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X), dim->x);
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y), dim->y);
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z), dim->z);
   }
}

static void
emit_dispatch_grid(struct panvk_cmd_buffer *cmdbuf, struct cs_builder *b,
                   const struct panvk_shader_variant *cs,
                   const struct pan_compute_dim *dim)
{
   struct mali_compute_size_workgroup_packed wg_size;
   pan_pack(&wg_size, COMPUTE_SIZE_WORKGROUP, cfg) {
      cfg.workgroup_size_x = cs->cs.local_size.x;
      cfg.workgroup_size_y = cs->cs.local_size.y;
      cfg.workgroup_size_z = cs->cs.local_size.z;
      cfg.allow_merging_workgroups = cs->info.cs.allow_merging_workgroups;
   }

#if PAN_ARCH == 15
   const unsigned pack = debug_get_option_g2_dispatch_pack();
   if (pack & (4 | 16)) {
      __typeof__(cmdbuf->state.g2_grid) *grid = &cmdbuf->state.g2_grid;
      if ((!dim && !(pack & 16)) || cs_cur_block(b) || cs->gs.poly ||
          cmdbuf->state.cond_render.enabled || cmdbuf->state.g2_meta_compute) {
         grid->valid = false;
      } else {
         const bool reuse = grid->valid && ((pack & 4) || !dim || grid->indirect);
         if (reuse) {
            if (grid->wg_size != wg_size.opaque[0])
               cs_move32_to(b, cs_sr_reg32(b, COMPUTE, WG_SIZE), wg_size.opaque[0]);
            if (dim && (grid->indirect || grid->dim.x != dim->x))
               cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X), dim->x);
            if (dim && (grid->indirect || grid->dim.y != dim->y))
               cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y), dim->y);
            if (dim && (grid->indirect || grid->dim.z != dim->z))
               cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z), dim->z);
         }
         grid->valid = true;
         grid->indirect = !dim;
         grid->wg_size = wg_size.opaque[0];
         if (dim)
            grid->dim = *dim;
         if (reuse)
            return;
      }
   }
#endif

   cs_move32_to(b, cs_sr_reg32(b, COMPUTE, GLOBAL_ATTRIBUTE_OFFSET), 0);
   cs_move32_to(b, cs_sr_reg32(b, COMPUTE, WG_SIZE), wg_size.opaque[0]);
   panvk_per_arch(cmd_emit_compute_grid)(b, dim);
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
   /* The stages src/poly makes of a draw read graphics sysvals, which are something else at the
    * same offsets. */
   const bool num_wg_sysval = !cs->gs.poly;
#if PAN_ARCH == 15
   const bool patch_num_wg = indirect && num_wg_sysval &&
      shader_uses_sysval(cs, compute, num_work_groups);
#endif

   /* Only used for indirect dispatch */
   unsigned wg_per_task = 0;
   if (indirect)
      wg_per_task = pan_calc_workgroups_per_task(&cs->cs.local_size,
                                                 &phys_dev->kmod.dev->props);
#if PAN_ARCH == 15
   if (indirect && !cmdbuf->state.g2_meta_compute &&
       panvk_g2_live(PANVK_G2_LIVE_INDIRECT_REG_TASK,
                     debug_get_option_g2_indirect_reg_task()) == 1) {
      const unsigned groups = g2_indirect_task_increment(cs, &phys_dev->kmod.dev->props,
                                                         wg_per_task);
      if (panvk_g2_diagnostics && groups != wg_per_task)
         panvk_g2_trace("indirect task regs=%u groups=%u->%u", cs->info.work_reg_count,
                        wg_per_task, groups);
      wg_per_task = groups;
   }
#endif

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
#if PAN_ARCH == 15
   STATIC_ASSERT(PANVK_SB_LS == PANVK_SB_IMM_FLUSH);
   bool wait_inv = cs->info.reads_images &&
                   panvk_per_arch(g2_inv_begin)(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   if (wait_inv && (!(debug_get_option_g2_dispatch_pack() & 32) ||
                    cs->gs.poly || cmdbuf->state.g2_meta_compute || cs_cur_block(b) ||
                    cmdbuf->state.cond_render.enabled || b->cur_ls_tracker->pending_stores)) {
      cs_wait_slot(b, SB_ID(IMM_FLUSH));
      wait_inv = false;
   }
#endif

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

      /* global_id and wg_id in NIR are expected to have base_workgroup_id added.
       * Because job offset doesn't apply to wg_id on Mali, we set this to 0.
       * XXX: We could teach nir_lower_system_values how to handle Mali weird
       * case. */
      emit_dispatch_grid(cmdbuf, b, cs, indirect ? NULL : &dim);

      if (indirect) {
         /* Load parameters from indirect buffer and update workgroup count
          * registers and sysvals */
         cs_move64_to(b, cs_scratch_reg64(b, 0),
                      info->indirect.buffer_dev_addr);
         cs_load_to(b, cs_sr_reg_tuple(b, COMPUTE, JOB_SIZE_X, 3),
                    cs_scratch_reg64(b, 0), BITFIELD_MASK(3), 0);
      }
#if PAN_ARCH == 15
      if (wait_inv)
         cs_wait_slot(b, SB_ID(IMM_FLUSH));
#endif

      if (indirect) {
#if PAN_ARCH == 15
         if (patch_num_wg || !(debug_get_option_g2_dispatch_pack() & 16))
#endif
            cs_move64_to(b, cs_scratch_reg64(b, 0), push_uniforms);

         if (num_wg_sysval && shader_uses_sysval(cs, compute, num_work_groups.x)) {
            cs_store32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X),
                       cs_scratch_reg64(b, 0),
                       shader_remapped_sysval_offset(
                          cs, sysval_offset(compute, num_work_groups.x)));
         }

         if (num_wg_sysval && shader_uses_sysval(cs, compute, num_work_groups.y)) {
            cs_store32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y),
                       cs_scratch_reg64(b, 0),
                       shader_remapped_sysval_offset(
                          cs, sysval_offset(compute, num_work_groups.y)));
         }

         if (num_wg_sysval && shader_uses_sysval(cs, compute, num_work_groups.z)) {
            cs_store32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z),
                       cs_scratch_reg64(b, 0),
                       shader_remapped_sysval_offset(
                          cs, sysval_offset(compute, num_work_groups.z)));
         }

         cs_flush_stores(b);
      }
   }

#if PAN_ARCH == 15
   panvk_per_arch(g2_mark_dispatch)(cmdbuf, cs, info->indirect.buffer_dev_addr, indirect, false);
#endif

   cs_next_iter_sb(cmdbuf, PANVK_SUBQUEUE_COMPUTE,
                   cs_scratch_reg_tuple(b, 0, 2));

#if PAN_ARCH == 15
   const uint32_t cprof = panvk_per_arch(g2_cprof_begin)(cmdbuf, cs, indirect, false);
   if (cprof && panvk_per_arch(g2_vt_track)())
      g2_trace_dep(cmdbuf, cmdbuf->state.compute.shader, info,
                   to_panvk_device(cmdbuf->vk.base.device)->g2_cprof->info[cprof - 1].id);
#endif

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
#if PAN_ARCH == 15
         const int setting = debug_get_option_g2_task_threads();
         const unsigned requested = setting > 0 ? g2_task_budget(cs, setting) : 0;
         if (requested && task_axis == MALI_TASK_AXIS_X && !cmdbuf->state.g2_meta_compute) {
            const unsigned budget = MIN2(requested, pan_compute_max_thread_count(
               &phys_dev->kmod.dev->props, cs->info.work_reg_count));
            const unsigned cores = util_bitcount64(phys_dev->compute_core_mask);
            const unsigned groups = cs->info.reads_images
               ? g2_image_task_increment(cs, &dim, cores, task_increment, budget)
               : g2_buffer_task_increment(cs, &dim, cores, task_increment, budget);
            if (panvk_g2_diagnostics && groups != task_increment)
               panvk_g2_trace("compute task %ux%u groups=%u->%u", dim.x, dim.y, task_increment, groups);
            task_increment = groups;
         }
#endif
         cs_trace_run_compute(b, tracing_ctx, cs_scratch_reg_tuple(b, 0, 4),
                              task_increment, task_axis,
                              PANVK_COMPUTE_RES_SEL);
      }
   }

#if PAN_ARCH == 15
   panvk_per_arch(g2_cprof_end)(cmdbuf, cprof);
#endif

   if (info->barrier != PANVK_CSF_BARRIER_NONE)
      panvk_per_arch(cmd_signal_barrier)(cmdbuf, info->barrier);

   clear_dirty_after_dispatch(cmdbuf);
#if PAN_ARCH == 15
   if (patch_num_wg)
      compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);
#endif
}

#if PAN_ARCH == 15
/* Diagnostics with PANVK_G2_PASS_PROF: the memory a dispatch writes (w) and touches at all (a), as start/length in
 * 64 bytes, under the number its pprofcs line will have. For tools/analysis/cdep.py. */
static void
g2_trace_dep(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader *shader,
             const struct panvk_dispatch_info *info, uint32_t id)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_descriptor_state *ds = &cmdbuf->state.compute.desc_state;
   const struct panvk_g2_mem_info *m = &shader->desc_info.g2_mem;
   struct g2_ranges w = {0}, a = {0};
   char text[860];
   int n = 0;

   /* A few frames in a row, now and then: the log is only so long. */
   if (!panvk_g2_recording() ||
       (!panvk_g2_profile_pid && id % 8192 >= 1500))
      return;

   if (cmdbuf->state.g2_meta_compute) {
      w.all = a.all = !cmdbuf->state.g2_xfer_known;
      if (cmdbuf->state.g2_xfer_known) {
         g2_ranges_add(&w, cmdbuf->state.g2_xfer_w[0], cmdbuf->state.g2_xfer_w[1]);
         g2_ranges_add(&a, cmdbuf->state.g2_xfer_r[0], cmdbuf->state.g2_xfer_r[1]);
      }
   } else {
      g2_track_add_shader(&w, &a, ds, m);
      if (!g2_track_image_reads(dev, &cmdbuf->g2_view_cache, &a, ds, m))
         a.all = true;
      for (uint32_t k = 0; k < m->simg_count; k++) {
         uint64_t lo, hi;

         if (!g2_track_desc_view(dev, &cmdbuf->g2_view_cache, ds, m->simg[k].set,
                                 m->simg[k].index, &lo, &hi)) {
            a.all = true;
            w.all |= m->simg[k].write;
         } else {
            g2_ranges_add(m->simg[k].write ? &w : &a, lo, hi);
         }
      }
      if (info->indirect.buffer_dev_addr)
         g2_ranges_add(&a, info->indirect.buffer_dev_addr, info->indirect.buffer_dev_addr + 12);
   }
   for (unsigned i = 0; i < 2; i++) {
      const struct g2_ranges *r = i ? &a : &w;

      n += snprintf(text + n, sizeof(text) - n, "%s=%s", i ? " a" : "w", r->all ? "all" : "");
      for (uint32_t k = 0; !r->all && k < r->count && n < (int)sizeof(text) - 32; k++)
         n += snprintf(text + n, sizeof(text) - n, "%" PRIx64 "/%" PRIx64 ",", r->r[k].lo >> 6,
                       DIV_ROUND_UP(r->r[k].hi, 64) - (r->r[k].lo >> 6));
   }
   panvk_g2_trace("cdep %u g=%d%d%d%d %s", id, m->valid,
                  m->unknown_r, m->unknown_w, m->global_r, text);
}
#endif

static ALWAYS_INLINE void
cmd_dispatch_record(struct panvk_cmd_buffer *cmdbuf, struct panvk_dispatch_info *info)
{
   const struct panvk_shader_variant *cs =
      panvk_shader_only_variant(cmdbuf->state.compute.shader);
   VkResult result;

   /* If there's no compute shader, we can skip the dispatch. */
   if (!panvk_priv_mem_check_alloc(cs->spd))
      return;

   panvk_g2_rec_stat(PANVK_G2_REC_DISPATCH);
#if PAN_ARCH == 15
   if (g2_skip_cs(cs))
      return;

   const bool g2_tracking = panvk_per_arch(g2_vt_track)();
   if (g2_tracking) {
      panvk_per_arch(g2_track_dispatch)(cmdbuf, cmdbuf->state.compute.shader);
      if (info->indirect.buffer_dev_addr)
         g2_ranges_add(&cmdbuf->state.g2_track.a[PANVK_SUBQUEUE_COMPUTE][1],
                       info->indirect.buffer_dev_addr, info->indirect.buffer_dev_addr + 12);
      if (cmdbuf->state.cond_render.enabled)
         g2_ranges_add(&cmdbuf->state.g2_track.a[PANVK_SUBQUEUE_COMPUTE][1],
                       cmdbuf->state.cond_render.addr, cmdbuf->state.cond_render.addr + 4);
   }
   panvk_per_arch(g2_cc_dispatch)(
      cmdbuf, cmdbuf->state.compute.shader, info->indirect.buffer_dev_addr,
      cmdbuf->state.cond_render.enabled ? cmdbuf->state.cond_render.addr : 0, cs->info.wls_size);
   __typeof__(cmdbuf->state.g2_ahead) *ahead = &cmdbuf->state.g2_ahead;
   ahead->active = panvk_per_arch(g2_ahead_on)(cmdbuf);
   ahead->valid = false;
   ahead->fill[0] = ahead->fill[1] = 0;
   ahead->args = info->indirect.buffer_dev_addr;
   ahead->cond = cmdbuf->state.cond_render.enabled ? cmdbuf->state.cond_render.addr : 0;
   if (panvk_g2_diagnostics && (cmdbuf->state.g2_lazy.mask[PANVK_SUBQUEUE_COMPUTE] &
                                BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT))) {
      const __typeof__(cmdbuf->state.g2_lazy) *lazy = &cmdbuf->state.g2_lazy;

      panvk_g2_rec_stat(PANVK_G2_REC_CSF +
                        (cs->info.reads_images ? 0
                         : lazy->cfs_w_before ? 1
                         : lazy->cfs_g_before ? 2
                         : cs->info.writes_global ? 3 : 4));
      if (cs->info.reads_images && !lazy->cfs_w_before && !lazy->cfs_g_before)
         panvk_g2_rec_stat(PANVK_G2_REC_CSF_TEX_CLEAN);
   }
   if (panvk_g2_diagnostics)
      panvk_g2_rec_stat(cs->info.writes_buffers ? PANVK_G2_REC_CS_WBUF
                        : cs->info.writes_global ? PANVK_G2_REC_CS_WIMG
                                                 : PANVK_G2_REC_CS_WNONE);
   if (cs->info.writes_buffers)
      cmdbuf->state.g2_lazy.cs_wbuf = true;
   /* What can this dispatch write that a promoted load reads? A transfer command says so
    * itself; a compute shader of the application only reaches such a buffer through a
    * storage binding or a device address. */
   const struct panvk_device *g2_dev = to_panvk_device(cmdbuf->vk.base.device);
   if (cmdbuf->state.g2_meta_compute
          ? cmdbuf->state.g2_xfer_dst != 1
          : (p_atomic_read(&g2_dev->g2_bda_buffer_seen) ||
             p_atomic_read(&g2_dev->g2_ubo_storage_seen)))
      cmdbuf->state.g2_vt_synced &= ~BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
#else
   cmdbuf->state.g2_vt_synced &= ~BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
#endif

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

   bool copy_tls;
   uint64_t tsd = panvk_per_arch(cmd_dispatch_prepare_tls)(
      cmdbuf, cs, &dim, indirect, &copy_tls);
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

#if PAN_ARCH == 15
   /* The promoted words are this dispatch's own copy of the bound uniform buffers; the FAU
    * pointer has to follow the freshly allocated buffer even when nothing else changed. */
   if (cs->fau.promo_count) {
      panvk_per_arch(g2_copy_compute_promoted)(cmdbuf, b, cs, push_uniforms);
      compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);
   }
#endif

   /* Copy the global TLS pointer and size to the per-job TSD. */
   if (copy_tls) {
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
#if PAN_ARCH == 15
   if (g2_tracking)
      cmdbuf->state.g2_track.compute_pos = panvk_per_arch(g2_compute_pos)(cmdbuf);
#endif
}

static ALWAYS_INLINE void
cmd_dispatch(struct panvk_cmd_buffer *cmdbuf, struct panvk_dispatch_info *info)
{
   cmd_dispatch_record(cmdbuf, info);
#if PAN_ARCH == 15
   cmdbuf->state.g2_cc.pass = false;
   cmdbuf->state.g2_ahead.active = false;
#endif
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

   if (unlikely(u_trace_enabled(cmdbuf->utrace.uts[PANVK_SUBQUEUE_COMPUTE].utctx)))
      panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_COMPUTE, cmdbuf,
                                             PANVK_INSTR_WORK_TYPE_DISPATCH);

   cmd_dispatch(cmdbuf, &info);

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct cs_async_op trace_op = cs_defer(dev->csf.sb.all_iters_mask, 0);
   if (likely(!u_trace_enabled(cmdbuf->utrace.uts[PANVK_SUBQUEUE_COMPUTE].utctx)))
      return;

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
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_COMPUTE, cmdbuf, PANVK_INSTR_WORK_TYPE_DISPATCH,
      &instr_info, trace_op);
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

   if (unlikely(u_trace_enabled(cmdbuf->utrace.uts[PANVK_SUBQUEUE_COMPUTE].utctx)))
      panvk_per_arch(panvk_instr_begin_work)(
         PANVK_SUBQUEUE_COMPUTE, cmdbuf, PANVK_INSTR_WORK_TYPE_DISPATCH_INDIRECT);

   cmd_dispatch(cmdbuf, &info);

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct cs_async_op trace_op = cs_defer(dev->csf.sb.all_iters_mask, 0);
   if (likely(!u_trace_enabled(cmdbuf->utrace.uts[PANVK_SUBQUEUE_COMPUTE].utctx)))
      return;

   struct panvk_instr_end_args instr_info = {.dispatch_indirect = {
                                                .buffer_gpu = buffer_gpu,
                                             }};
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_COMPUTE, cmdbuf, PANVK_INSTR_WORK_TYPE_DISPATCH_INDIRECT,
      &instr_info, trace_op);
}
