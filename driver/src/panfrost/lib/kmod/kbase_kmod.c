/*
 * Copyright 2026 XclipseTools
 * SPDX-License-Identifier: MIT
 *
 * kbase_kmod.c -- a pan_kmod backend for ARM's PROPRIETARY kbase kernel driver.
 *
 * WHY THIS EXISTS. pan_kmod ships two backends, panfrost_kmod (DRM panfrost) and panthor_kmod
 * (DRM panthor). Both talk to a DRM render node. A stock Samsung Exynos device has no /dev/dri
 * at all: its GPU is reached through ARM's kbase at /dev/mali0, which is world-openable
 * (crw-rw-rw-, SELinux gpu_device) and needs no root. So PanVK loads on such a device and then
 * enumerates zero physical devices -- correctly, because there is no DRM node to find.
 *
 * WHERE THE UAPI CAME FROM. Not from headers -- ARM's are not in this tree. Every ioctl number,
 * struct layout and semantic below was recovered by recording the VENDOR driver's own traffic
 * (an LD_PRELOAD spy around a real Vulkan workload) and diffing each payload before and after
 * the call, so input fields, output fields and padding separate themselves without anyone
 * deciding what a struct looks like. Three names in the public tables were WRONG for this DDK
 * and the traffic overruled them; they are marked below. See probe/mali/UAPI_NOTES.md.
 *
 * WHY THE MODEL FITS. kbase assigns the GPU VA at allocation time and offers no userspace VA
 * management -- and neither does DRM panfrost, whose backend refuses anything but
 * PAN_KMOD_VM_FLAG_AUTO_VA, one VM per device and whole-BO mappings. The two kernel drivers
 * agree on the shape that matters, so this backend mirrors panfrost_kmod's structure closely.
 */

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>
#include <unwind.h>

#include <pthread.h>
#include <time.h>

#include "drm-uapi/drm.h"
#include "drm-uapi/panthor_drm.h"
#include "util/cache_ops.h"
#include "util/macros.h"
#include "util/os_file.h"
#include "util/os_mman.h"
#include "util/simple_mtx.h"
#include "util/u_atomic.h"
#include "util/u_debug.h"
#include "util/u_sync_provider.h"

#include "pan_kmod_backend.h"
#include "kbase_kmod.h"
#include "kbase_gpuprops.h"
#include "util/bitscan.h"
#include "util/list.h"

extern const struct pan_kmod_ops kbase_kmod_ops;

DEBUG_GET_ONCE_BOOL_OPTION(kbase_g2_diagnostics, "PANVK_G2_DIAGNOSTICS", false)
/* Experiment knobs: bits OR-ed into / cleared from the flags of ordinary read-write BOs, and
 * the cache maintenance mode at the end of every submission (0 = clean+invalidate L2/LSC and
 * invalidate other, 1 = clean only, 2 = clean+invalidate without invalidating other). */
DEBUG_GET_ONCE_NUM_OPTION(kbase_mem_set, "PANVK_KBASE_MEM_SET", 0)
DEBUG_GET_ONCE_NUM_OPTION(kbase_mem_clr, "PANVK_KBASE_MEM_CLR", 0)
DEBUG_GET_ONCE_NUM_OPTION(kbase_flush_mode, "PANVK_KBASE_FLUSH_MODE", 0)
/* 1: a flush asked for ahead of a call (pan_kmod_kbase_cs_call::flush) carries the LATEST_FLUSH
 * value read at submission, so the GPU skips it when a clean+invalidate has started since,
 * the way panthor's job prologue flush does. 0: always flush. */
DEBUG_GET_ONCE_NUM_OPTION(kbase_flush_id, "PANVK_KBASE_FLUSH_ID", 1)
/* Memory group of ordinary GPU read-write BOs on CSF, see BASE_MEM_GROUP_ID_SHIFT. 0 turns it
 * off, -1 is 10 on v15 and off elsewhere: what a group means is up to the SoC's kernel. */
DEBUG_GET_ONCE_NUM_OPTION(kbase_mem_group, "PANVK_G2_MEM_GROUP", -1)
/* Memory group requested for dma-buf imports (swapchain images, exportable memory). 0 leaves
 * them in group 0; if kbase refuses the group, the import is retried without it. */
DEBUG_GET_ONCE_NUM_OPTION(kbase_import_group, "PANVK_G2_IMPORT_GROUP", 0)
/* This kernel reports a fence to the system frame governor (perf_actuator on_gpu_fence_signal,
 * which pairs it with the sync file the compositor got with the frame) only when the fence
 * command sets a private flag byte. Without that report the governor never takes the game over.
 * 1: a present gets a fence of its own with the flag set, as the vendor driver does (one per
 * frame). 2: every submission fence carries the flag (the governor then also sees fences no
 * frame was queued with). 0: none. */
DEBUG_GET_ONCE_NUM_OPTION(kbase_frame_fence, "PANVK_KBASE_FRAME_FENCE", 1)
/* PANVK_KBASE_FRAME_FENCE_DONE (default 0): with FRAME_FENCE 1, a present whose waits are all
 * finished already (or that waits on nothing: the game waited on the CPU before presenting) still
 * gets a flagged fence, signaled at once from a KCPU queue of its own, so the governor sees every
 * frame as with the vendor driver. Otherwise such a frame has no fence and the governor never
 * takes the game over. */
DEBUG_GET_ONCE_NUM_OPTION(kbase_frame_fence_done, "PANVK_KBASE_FRAME_FENCE_DONE", 0)

/* PANVK_KBASE_WAIT_POLL (default 0): a fence wait looks at the sync file of the submission
 * itself and sleeps in poll() on it. Otherwise it sleeps until the event thread has been woken
 * by that sync file, has run the completion and has signaled the object: two wakeups in a row
 * where one does. A game that submits and waits several times a frame pays that every time. */
DEBUG_GET_ONCE_NUM_OPTION(kbase_wait_poll, "PANVK_KBASE_WAIT_POLL", 0)
/* PANVK_KBASE_QUEUE_PRIO (debug.mesa.panvk.kbase.queue.prio), experiment, default 0: the priority (1-15)
 * of each queue inside its group, 4 bits per queue from bit 0: vertex/tiler, fragment, compute. 0 keeps
 * 1. 31 (0x1f) puts the vertex/tiler queue above the others. The vendor driver uses 8 for all. */
DEBUG_GET_ONCE_NUM_OPTION(kbase_queue_prio, "PANVK_KBASE_QUEUE_PRIO", 0)
/* PANVK_KBASE_GPU_WAIT (debug.mesa.panvk.kbase.gpu.wait): 1 has the GPU wait for the semaphores
 * another process or queue signals, 0 the thread that submits. A frame that goes through several
 * processes holds up each of them otherwise: an X server that copies a window cannot look after
 * its clients until the GPU has finished drawing that window. */
DEBUG_GET_ONCE_NUM_OPTION(kbase_gpu_wait, "PANVK_KBASE_GPU_WAIT", DETECT_OS_ANDROID ? 0 : 1)

static uint64_t kb_lat[PAN_KMOD_KBASE_LAT_COUNT];
static bool kb_awake_queue;
static uint64_t kb_own_wait_ns;

static inline void
kb_lat_add(enum pan_kmod_kbase_lat n, enum pan_kmod_kbase_lat sum, int max, uint64_t ns)
{
   __atomic_fetch_add(&kb_lat[n], 1, __ATOMIC_RELAXED);
   __atomic_fetch_add(&kb_lat[sum], ns, __ATOMIC_RELAXED);
   if (max >= 0 && ns > __atomic_load_n(&kb_lat[max], __ATOMIC_RELAXED))
      __atomic_store_n(&kb_lat[max], ns, __ATOMIC_RELAXED);
}

void
pan_kmod_kbase_lat_stats(uint64_t out[PAN_KMOD_KBASE_LAT_COUNT])
{
   for (unsigned i = 0; i < PAN_KMOD_KBASE_LAT_COUNT; i++)
      out[i] = __atomic_exchange_n(&kb_lat[i], 0, __ATOMIC_RELAXED);
}

/* ---- kbase UAPI, recovered by measurement ------------------------------------------------- */

#define KBASE_IOCTL_TYPE 0x80

struct kbase_ioctl_version_check {
   uint16_t major;
   uint16_t minor;
};

struct kbase_ioctl_set_flags {
   uint32_t create_flags;
};

struct kbase_ioctl_get_gpuprops {
   uint64_t buffer;
   uint32_t size;
   uint32_t flags;
};

union kbase_ioctl_mem_alloc {
   struct {
      uint64_t va_pages;
      uint64_t commit_pages;
      uint64_t extension;
      uint64_t flags;
   } in;
   struct {
      uint64_t flags;
      uint64_t gpu_va;
   } out;
};

struct kbase_ioctl_mem_free {
   uint64_t gpu_addr;
};

/* ioctl 38 appears in no table we had, and the vendor issues it exactly once with va_pages =
 * 0x100000. It reserves the EXECUTABLE VA zone, and that is not a reading of the number -- it is
 * an A/B: without the call, an allocation with the GPU_EX bit comes back as a SAME_VA cookie and
 * the kernel ORs 0x2000 into the returned flags; with it, the SAME request returns
 * 0x7f00001000, the exact address the vendor got, with the flags unchanged. */
struct kbase_ioctl_mem_exec_init {
   uint64_t va_pages;
};

/* nr 0/1/3/5 are as the public tables have them. nr 7 (MEM_FREE) never appeared in the captured
 * traffic -- the workload never freed anything -- so it was measured directly instead: it
 * SUCCEEDS on an exec-zone allocation and is refused, EINVAL, for every SAME_VA one, mapped or
 * not. That is not a bug in the number; it is the model. See probe/mali/maliva.c. */
#define KBASE_IOCTL_VERSION_CHECK _IOWR(KBASE_IOCTL_TYPE, 0, struct kbase_ioctl_version_check)
#define KBASE_IOCTL_CSF_VERSION_CHECK                                                             \
   _IOWR(KBASE_IOCTL_TYPE, 52, struct kbase_ioctl_version_check)
#define KBASE_IOCTL_SET_FLAGS     _IOW(KBASE_IOCTL_TYPE, 1, struct kbase_ioctl_set_flags)
#define KBASE_IOCTL_GET_GPUPROPS  _IOW(KBASE_IOCTL_TYPE, 3, struct kbase_ioctl_get_gpuprops)
#define KBASE_IOCTL_MEM_ALLOC     _IOWR(KBASE_IOCTL_TYPE, 5, union kbase_ioctl_mem_alloc)
#define KBASE_IOCTL_MEM_FREE      _IOW(KBASE_IOCTL_TYPE, 7, struct kbase_ioctl_mem_free)
#define KBASE_IOCTL_MEM_EXEC_INIT _IOW(KBASE_IOCTL_TYPE, 38, struct kbase_ioctl_mem_exec_init)

/* nr 6: the pages behind the region that starts at gpu_addr, EINVAL when none does. */
union kbase_ioctl_mem_query {
   struct {
      uint64_t gpu_addr;
      uint64_t query;
   } in;
   struct {
      uint64_t value;
   } out;
};
#define KBASE_IOCTL_MEM_QUERY      _IOWR(KBASE_IOCTL_TYPE, 6, union kbase_ioctl_mem_query)
#define KBASE_MEM_QUERY_COMMIT_SIZE 1

struct kbase_ioctl_mem_jit_init {
   uint64_t va_pages;
   uint8_t max_allocations;
   uint8_t trim_level;
   uint8_t group_id;
   uint8_t padding[5];
   uint64_t phys_pages;
};
#define KBASE_IOCTL_MEM_JIT_INIT _IOW(KBASE_IOCTL_TYPE, 14, struct kbase_ioctl_mem_jit_init)
/* 4 GB of VA for the kernel's own allocations on a CSF context (csfheap.c used this). */
#define KBASE_CSF_JIT_VA_PAGES (1ull << 20)

/* nr 22, a dma-buf (UMM) import: phandle points at the fd. The shape is kbase's public one; the
 * vendor could not be spied importing (its ICD loads in the sphal namespace, out of LD_PRELOAD's
 * reach), so what settles it is probe/mali/vkanb.c reading the rendered pixels back through the
 * dma-buf. Like MEM_ALLOC, a SAME_VA import returns a cookie, and the anchor mapping of that
 * cookie is the GPU VA. */
union kbase_ioctl_mem_import {
   struct {
      uint64_t flags;
      uint64_t phandle;
      uint32_t type;
      uint32_t padding;
   } in;
   struct {
      uint64_t flags;
      uint64_t gpu_va;
      uint64_t va_pages;
   } out;
};
#define KBASE_IOCTL_MEM_IMPORT _IOWR(KBASE_IOCTL_TYPE, 22, union kbase_ioctl_mem_import)
#define BASE_MEM_IMPORT_TYPE_UMM 2
/* Pages of the process itself: phandle points at this. The GPU side is not coherent with the CPU
 * here, so kbase only records the range at import; the pages are pinned and mapped on the GPU by
 * STICKY_RESOURCE_MAP, until STICKY_RESOURCE_UNMAP or the end of the context. */
#define BASE_MEM_IMPORT_TYPE_USER_BUFFER 3
struct base_mem_import_user_buffer {
   uint64_t ptr;
   uint64_t length;
};
struct kbase_ioctl_sticky_resource {
   uint64_t count;
   uint64_t address; /* count u64 GPU VAs */
};
#define KBASE_IOCTL_STICKY_RESOURCE_MAP                                                            \
   _IOW(KBASE_IOCTL_TYPE, 29, struct kbase_ioctl_sticky_resource)
#define KBASE_IOCTL_STICKY_RESOURCE_UNMAP                                                          \
   _IOW(KBASE_IOCTL_TYPE, 30, struct kbase_ioctl_sticky_resource)
#define BASE_MEM_SAME_VA         (1ull << 13)
/* What a SAME_VA import reports back instead of SAME_VA: gpu_va is a cookie to mmap. Measured,
 * the returned flags are 0x500f for a request of 0x200f. */
#define BASE_MEM_NEED_MMAP       (1ull << 14)

/* kbase reserves low mmap page offsets for special handles. */
#define BASE_MEM_MAP_TRACKING_HANDLE (3ull << 12)

/* Allocation flags, taken VERBATIM from what the vendor driver was observed to pass. The
 * individual bit meanings are not fully decoded, and inventing a combination would be a guess
 * where a measurement is available: 0x204f is what it used for ordinary read/write buffers and
 * 0x17 for the executable ones. */
#define KBASE_MEM_FLAGS_RW   (0x204full | BASE_MEM_COHERENT_LOCAL)
#define KBASE_MEM_FLAGS_EXEC 0x17ull

/* Bit 11, which the vendor also passes (its other captured shape is 0x380f). Without it the
 * GPU's own units are not coherent with one another on this memory: the tiler did not see what
 * an earlier tiler job left in the shared tiler context, so of several draws in one render pass
 * only the LAST rasterised -- measured, two direct draws, one survived; with this bit both do.
 * The same incoherence is what the CACHE_FLUSH jobs in the draw path were working around.
 * (CACHED_CPU, bit 12, the vendor's other difference, made every draw vanish: nothing here
 * syncs CPU caches.) */
#define BASE_MEM_COHERENT_LOCAL (1ull << 11)

/* Bit 12: the CPU mapping is cacheable. The GPU does not snoop CPU caches here, so the CPU side
 * needs explicit cache maintenance (PAN_KMOD_BO_FLAG_WB_MMAP). */
#define BASE_MEM_CACHED_CPU (1ull << 12)

/* PAN_KMOD_BO_FLAG_ALLOC_ON_FAULT, the tiler heap, the indirect varying buffer and the tess
 * heap: 336 MB between them, all of it committed at vkCreateDevice when this flag was ignored
 * (measured, MemAvailable fell 331 MB; the vendor's device costs 3). GROW_ON_GPF commits
 * KBASE_GROW_INITIAL_PAGES and lets a GPU fault commit the rest KBASE_GROW_STEP_PAGES at a time,
 * which is what the DRM drivers' heap BOs do. */
#define BASE_MEM_GROW_ON_GPF     (1ull << 9)
#define KBASE_GROW_INITIAL_PAGES 256ull
#define KBASE_GROW_STEP_PAGES    512ull

/* What the vendor reserves. Also the only shape the exec zone accepts: adding GPU_WR to
 * KBASE_MEM_FLAGS_EXEC is refused with ENOMEM, and so is dropping GPU_RD -- the zone is for
 * shader code and nothing else. */
#define KBASE_EXEC_ZONE_PAGES 0x100000ull

/* CSF only: the r44p1 UAPI's bits 19 and 21. */
#define BASE_MEM_CSF_EVENT            (1ull << 19)
#define BASE_MEM_UNCACHED_GPU         (1ull << 21)

/* Bits 22-25: the memory group, which the kernel's memory group manager turns into page
 * attributes; on the XRing O3 it decides how the system level cache treats the pages. The vendor
 * driver puts its images and transfer destination buffers in group 10 (0x280280f) and storage
 * buffers in group 12, and leaves CPU-cached memory, the tiler heap and shader code in group 0. */
#define BASE_MEM_GROUP_ID_SHIFT 22
#define BASE_MEM_GROUP_ID_MASK  (0xfull << BASE_MEM_GROUP_ID_SHIFT)

struct kbase_sub;
struct kbase_csf_dev;

/* Submission state of a device, see "asynchronous submission". */
struct kbase_queue {
   pthread_mutex_t lock;
   pthread_cond_t cond;              /* atom numbers freed, submissions completed */
   struct kbase_sub *owner[256];     /* by atom number, NULL when free */
   bool is_fence[256];
   unsigned free_atoms;              /* of the numbers 1..255 */
   uint8_t last_atom;                /* the newest atom in flight, 0 if none */
   uint64_t next_seq;
   /* Submissions whose callback has not run yet. A fence-only submission (a present) completes on
    * a soft atom, which can report after a later submission's GPU atoms: completion is tracked per
    * submission, not as a high-water mark. */
   uint64_t open_seq[256];
   unsigned nr_open_seq;
   unsigned in_flight;               /* submissions */
   pthread_t thread;
   bool thread_started, stop, fence_warned;
};

struct kbase_kmod_dev {
   struct pan_kmod_dev base;
   struct kbase_kmod_vm *vm;
   uint32_t next_handle;
   struct kbase_queue queue;
   /* enum kbase_atom_layout, measured when the context is created. */
   int atom_layout;
   /* CSF: queue groups instead of job atoms (kbase UAPI 1.x). */
   bool csf;
   struct drm_panthor_csif_info csif;
   struct kbase_csf_dev *csfq;
};

static void kbase_queue_init(struct kbase_queue *q);
static int kbase_probe_atom_layout_fd(int fd);
static void kbase_queue_finish(struct kbase_kmod_dev *kdev);
static bool kbase_csf_dev_init(struct kbase_kmod_dev *kdev);
static void kbase_csf_dev_finish(struct kbase_kmod_dev *kdev);

struct kbase_kmod_bo {
   struct pan_kmod_bo base;
   uint64_t gpu_va;
   /* The mapping that FIXES gpu_va for an ordinary (SAME_VA) allocation, and whose lifetime is
    * the allocation's. NULL for an executable one, whose address comes from the kernel. */
   void *anchor;
   bool exec;
   /* Pages of the process (kbase_kmod_bo_import_host_ptr), NULL otherwise: the anchor only reserves the GPU VA. */
   void *user_pages;
   /* The dma-buf behind an exportable or imported BO, owned by the BO, so it can be handed out
    * again (kbase memory of its own has none). -1 when there is none. */
   int dmabuf;
   /* PANVK_G2_MEM_LEDGER: the kind + 1 it is counted as, 0 when it is not, and its place in
    * kb_mem.grow. */
   uint8_t mem_kind;
   struct list_head mem_link;
};

struct kbase_kmod_vm {
   struct pan_kmod_vm base;
};

/* ---- memory ledger ---------------------------------------------------------------------------
 *
 * PANVK_G2_MEM_LEDGER, diagnostics: every page this backend gets from kbase, for the whole process.
 * With the option off nothing is counted and nothing is locked. */

DEBUG_GET_ONCE_NUM_OPTION(kbase_mem_ledger, "PANVK_G2_MEM_LEDGER", 0)

struct kbase_mem_heap {
   struct list_head link;
   struct pan_kmod_dev *dev;
   uint64_t ctx_va, first_chunk;
   uint32_t chunk_size;
};

static struct {
   simple_mtx_t lock;
   struct pan_kmod_kbase_mem kind[PAN_KMOD_KBASE_MEM_KINDS];
   /* GROW and TILER as of the last report. */
   uint64_t grown;
   uint64_t peak;
   struct list_head grow;  /* kbase_kmod_bo */
   struct list_head heaps; /* kbase_mem_heap */
} kb_mem = {
   .lock = SIMPLE_MTX_INITIALIZER,
   .grow = {&kb_mem.grow, &kb_mem.grow},
   .heaps = {&kb_mem.heaps, &kb_mem.heaps},
};

int64_t
pan_kmod_kbase_mem_ledger(void)
{
   return debug_get_option_kbase_mem_ledger();
}

static void
kbase_mem_update_peak(void)
{
   const uint64_t now = kb_mem.kind[PAN_KMOD_KBASE_MEM_BUFFER].bytes +
                        kb_mem.kind[PAN_KMOD_KBASE_MEM_EXEC].bytes +
                        kb_mem.kind[PAN_KMOD_KBASE_MEM_QUEUE].bytes + kb_mem.grown;
   kb_mem.peak = MAX2(kb_mem.peak, now);
}

static void
kbase_mem_count(enum pan_kmod_kbase_mem_kind kind, uint64_t bytes, bool add)
{
   if (likely(!pan_kmod_kbase_mem_ledger()))
      return;
   simple_mtx_lock(&kb_mem.lock);
   struct pan_kmod_kbase_mem *k = &kb_mem.kind[kind];
   k->bytes += add ? bytes : -bytes;
   k->reserved += add ? bytes : -bytes;
   k->count += add ? 1 : -1;
   kbase_mem_update_peak();
   simple_mtx_unlock(&kb_mem.lock);
}

/* After pan_kmod_bo_init. */
static void
kbase_mem_count_bo(struct kbase_kmod_bo *bo, enum pan_kmod_kbase_mem_kind kind)
{
   if (likely(!pan_kmod_kbase_mem_ledger()))
      return;
   bo->mem_kind = kind + 1;
   if (kind != PAN_KMOD_KBASE_MEM_GROW) {
      kbase_mem_count(kind, bo->base.size, true);
      return;
   }
   simple_mtx_lock(&kb_mem.lock);
   list_addtail(&bo->mem_link, &kb_mem.grow);
   simple_mtx_unlock(&kb_mem.lock);
}

static void
kbase_mem_uncount_bo(struct kbase_kmod_bo *bo)
{
   if (likely(!bo->mem_kind))
      return;
   if (bo->mem_kind - 1 != PAN_KMOD_KBASE_MEM_GROW) {
      kbase_mem_count(bo->mem_kind - 1, bo->base.size, false);
      return;
   }
   simple_mtx_lock(&kb_mem.lock);
   list_del(&bo->mem_link);
   simple_mtx_unlock(&kb_mem.lock);
}

static uint64_t
kbase_mem_query_commit(struct pan_kmod_dev *dev, uint64_t va)
{
   union kbase_ioctl_mem_query q = {.in = {.gpu_addr = va, .query = KBASE_MEM_QUERY_COMMIT_SIZE}};
   return pan_kmod_ioctl(dev->fd, KBASE_IOCTL_MEM_QUERY, &q) ? 0 : q.out.value * 4096;
}

/* The kernel adds chunks to a tiler heap on its own and the CPU cannot read the list it keeps. But
 * they come from one zone of its choice, aligned to their size where that is 2 MB, so they are found by
 * asking around the first one, until KBASE_MEM_CHUNK_GAP addresses in a row have none. Two heaps in one
 * device share the zone: seen[] keeps a chunk from being counted for both. A lower bound. */
#define KBASE_MEM_CHUNK_GAP  64
#define KBASE_MEM_CHUNK_SEEN 4096

static unsigned
kbase_mem_find_chunks(const struct kbase_mem_heap *h, uint64_t *seen, unsigned nr_seen)
{
   for (int dir = -1; dir <= 1; dir += 2) {
      uint64_t va = dir < 0 ? h->first_chunk : h->first_chunk + h->chunk_size;
      for (unsigned gap = 0; gap < KBASE_MEM_CHUNK_GAP && va >= h->chunk_size;
           va += dir * (int64_t)h->chunk_size) {
         bool known = false;
         for (unsigned i = 0; i < nr_seen && !known; i++)
            known = seen[i] == va;
         if (known) {
            gap = 0;
         } else if (kbase_mem_query_commit(h->dev, va) == h->chunk_size) {
            gap = 0;
            if (nr_seen == KBASE_MEM_CHUNK_SEEN)
               return nr_seen;
            seen[nr_seen++] = va;
         } else {
            gap++;
         }
      }
   }
   return nr_seen;
}

void
pan_kmod_kbase_mem_stats(struct pan_kmod_kbase_mem out[PAN_KMOD_KBASE_MEM_KINDS], uint64_t *peak)
{
   simple_mtx_lock(&kb_mem.lock);
   struct pan_kmod_kbase_mem grow = {0}, tiler = {0};
   list_for_each_entry(struct kbase_kmod_bo, bo, &kb_mem.grow, mem_link) {
      grow.bytes += kbase_mem_query_commit(bo->base.dev, bo->gpu_va);
      grow.reserved += bo->base.size;
      grow.count++;
   }
   uint64_t *seen = list_is_empty(&kb_mem.heaps) ? NULL : malloc(KBASE_MEM_CHUNK_SEEN * sizeof(*seen));
   if (seen) {
      const struct pan_kmod_dev *dev = NULL;
      unsigned nr_seen = 0;
      list_for_each_entry(struct kbase_mem_heap, h, &kb_mem.heaps, link) {
         /* Another device has addresses of its own. Its heaps follow one another in the list unless
          * devices make queues in turns, which none does. */
         if (h->dev != dev)
            nr_seen = 0;
         dev = h->dev;
         const unsigned before = nr_seen;
         nr_seen = kbase_mem_find_chunks(h, seen, nr_seen);
         tiler.bytes += (uint64_t)(nr_seen - before) * h->chunk_size;
         tiler.count += nr_seen - before;
      }
      tiler.reserved = tiler.bytes;
      free(seen);
   }
   kb_mem.kind[PAN_KMOD_KBASE_MEM_GROW] = grow;
   kb_mem.kind[PAN_KMOD_KBASE_MEM_TILER] = tiler;
   kb_mem.grown = grow.bytes + tiler.bytes;
   kbase_mem_update_peak();
   memcpy(out, kb_mem.kind, sizeof(kb_mem.kind));
   *peak = kb_mem.peak;
   simple_mtx_unlock(&kb_mem.lock);
}

static bool
kbase_kmod_query_props(int fd, struct pan_kmod_dev_props *props)
{
   struct kbase_ioctl_get_gpuprops req = {0};

   /* size=0 asks how big the stream is; the return value IS the byte count. */
   const int need = pan_kmod_ioctl(fd, KBASE_IOCTL_GET_GPUPROPS, &req);
   if (need <= 0) {
      mesa_loge("kbase: GET_GPUPROPS size query failed (ret=%d, err=%d) -- not a kbase node?",
                need, errno);
      return false;
   }

   uint8_t *buf = calloc(1, need);
   if (!buf)
      return false;

   req.buffer = (uint64_t)(uintptr_t)buf;
   req.size = need;
   if (pan_kmod_ioctl(fd, KBASE_IOCTL_GET_GPUPROPS, &req) < 0) {
      mesa_loge("kbase: GET_GPUPROPS read failed (err=%d)", errno);
      free(buf);
      return false;
   }

#define P(name, dflt) kbase_gpuprop_get(buf, need, KBASE_GPUPROP_##name, (dflt))

   props->gpu_id = kbase_gpuprops_gpu_id(buf, need);
   if (!props->gpu_id) {
      mesa_loge("kbase: missing or invalid GPU ID");
      free(buf);
      return false;
   }
   props->gpu_variant = 0;

   props->shader_present = P(RAW_SHADER_PRESENT, 1);
   props->tiler_features = P(RAW_TILER_FEATURES, 0x809);
   props->mem_features = P(RAW_MEM_FEATURES, 0);
   props->mmu_features = P(RAW_MMU_FEATURES, 0x2830);
   props->l2_features = P(RAW_L2_FEATURES, 0);

   props->texture_features[0] = P(TEXTURE_FEATURES_0, 0);
   /* PROBE ONLY: OR extra compressed-format bits into what the GPU reports, to ask the texture
    * unit directly whether it decodes a format its feature register leaves out
    * (probe/mali/malibcn.c). */
   const char *texfeat_or = getenv("PANVK_TEXFEAT0_OR");
   if (texfeat_or)
      props->texture_features[0] |= (uint32_t)strtoul(texfeat_or, NULL, 0);
   props->texture_features[1] = P(TEXTURE_FEATURES_1, 0);
   props->texture_features[2] = P(TEXTURE_FEATURES_2, 0);
   props->texture_features[3] = 0;

   props->max_threads_per_core = P(MAX_THREADS, 768);
   props->max_threads_per_wg = P(MAX_WORKGROUP_SIZE, props->max_threads_per_core);
   props->max_tasks_per_core = MAX2(P(MAX_TASK_QUEUE, 0), 1);
   props->num_registers_per_core = P(MAX_REGISTERS, 0x6000);

   /* THREAD_TLS_ALLOC: how many thread-storage slots the hardware indexes per core, which is
    * not the thread count. The Mali-G52 in the Galaxy A31 reports 1024 slots for 768 threads;
    * sized for 768, the stack of a thread in a slot past it ran off the end of the allocation,
    * and any spilling kernel (the batch patch job spills 456 bytes) faulted the whole atom at
    * random, depending on which slots the threads landed in. kbase exposes it as TLS_ALLOC (84);
    * pan_kmod's contract falls back to max_threads_per_core when it is 0. */
   props->max_tls_instance_per_core = P(TLS_ALLOC, 0) ?: props->max_threads_per_core;

   /* CSF parts (v10 and later) as panthor reports them: the variant is the low byte of
    * CORE_FEATURES (the G720 table entry is variant 4, and CORE_FEATURES reads 0x50000004), the
    * thread limits come from THREAD_FEATURES, there is no THREAD_TLS_ALLOC, and AFBC is no longer
    * optional. kbase's own MAX_REGISTERS/MAX_TASK_QUEUE decode that register differently on these
    * parts (1024 and 4 where panthor's decode gives 65536 and 16). */
   if (PAN_ARCH_MAJOR(props->gpu_id) >= 10) {
      const uint32_t thread_features = P(RAW_THREAD_FEATURES, 0);
      props->gpu_variant = P(RAW_CORE_FEATURES, 0) & 0xff;
      props->gpu_features = P(RAW_GPU_FEATURES, 0);
      if (thread_features) {
         props->num_registers_per_core = thread_features & 0x3fffff;
         props->max_tasks_per_core = MAX2(thread_features >> 24, 1);
      }
      props->max_tls_instance_per_core = props->max_threads_per_core;
      props->afbc_features = 0;
   }

   /* The Mali-G2 kernel reports a 256-thread workgroup limit, but the GPU runs 1024-thread
    * workgroups with shared memory and barriers (the vendor driver exposes 1024), and 81920
    * registers per core leave 80 per thread at 1024, above the 64 a shader can use. S2Arm drops
    * programs above the limit. Dispatches stay split as for the reported value. */
   if (PAN_ARCH_MAJOR(props->gpu_id) >= 15 && props->max_threads_per_core >= 2048 &&
       props->max_threads_per_wg < 1024) {
      props->tuned_threads_per_wg = props->max_threads_per_wg;
      props->max_threads_per_wg = 1024;
   }

   /* Matching panfrost_kmod: Mali MMUs take 4K and 2M pages. Coherency is left off
    * because nothing observed says this SoC is IO-coherent, and claiming it would
    * silently drop cache maintenance. */
   props->pgsize_bitmap = PAN_PGSIZE_4K | PAN_PGSIZE_2M;
   props->is_io_coherent = false;
   props->can_import_host_ptr = PAN_ARCH_MAJOR(props->gpu_id) >= 10;

   /* CPU-cached mappings, which the vendor driver also hands out (its 0x380f allocations carry
    * CACHED_CPU). Not coherent with the GPU -- RAW_COHERENCY_MODE reads COHERENCY_NONE on the
    * S10e -- so they back PanVK's HOST_CACHED, non-HOST_COHERENT memory type, whose flushes and
    * invalidates PanVK does from userspace (DC CVAC / DC CIVAC). Without such a type every CPU
    * read of GPU output went through an uncached mapping. */
   props->supported_bo_flags |= PAN_KMOD_BO_FLAG_WB_MMAP;

   /* Without this the mask is zero, every queue priority is refused, and vkCreateDevice
    * fails with VK_ERROR_NOT_PERMITTED -- which reads as a permissions problem rather
    * than a field nobody filled in. CSF queue groups also take low and high, high being what
    * compositors ask for; the kernel has the last word when the group is created. The JM backend
    * does not hook up anything but medium. */
   props->allowed_group_priorities_mask = PAN_KMOD_GROUP_ALLOW_PRIORITY_MEDIUM;
   if (PAN_ARCH_MAJOR(props->gpu_id) >= 10)
      props->allowed_group_priorities_mask |=
         PAN_KMOD_GROUP_ALLOW_PRIORITY_LOW | PAN_KMOD_GROUP_ALLOW_PRIORITY_HIGH;

#if defined(__aarch64__)
   /* The GPU's SYSTEM_TIMESTAMP (what a WRITE_VALUE job stores) is the SoC's system counter, the
    * one the CPU reads as CNTVCT_EL0, so its frequency is CNTFRQ_EL0 and the current value can
    * be read without the kernel. */
   uint64_t freq;
   __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
   if (freq) {
      props->gpu_can_query_timestamp = true;
      props->timestamp_device_coherent = true;
      props->timestamp_frequency = freq;
      props->timestamp_cycles_to_ns_factor = 1000000000.0 / freq;
   }
#endif

#undef P

   free(buf);
   return true;
}

static struct pan_kmod_dev *
kbase_kmod_dev_create(int fd, uint32_t flags, const struct pan_kmod_allocator *allocator)
{
   struct kbase_kmod_dev *kbase_dev = pan_kmod_alloc(allocator, sizeof(*kbase_dev));
   if (!kbase_dev) {
      mesa_loge("kbase: out of memory");
      return NULL;
   }
   memset(kbase_dev, 0, sizeof(*kbase_dev));

   /* The handshake, in the order the vendor driver performs it. VERSION_CHECK VALIDATES rather
    * than reports: the payload comes back unchanged, so a mismatched pair is refused by the
    * kernel rather than negotiated down. 11.31 is what the r32p1 DDK asks for on the reference
    * device.
    *
    * IT IS PER-OPEN, NOT PER-FD. PanVK builds its logical device by dup()ing the physical
    * device's fd, so this function runs a second time on a context that already exists, and
    * kbase refuses the handshake there with EPERM. Failing on that would mean no logical device
    * could ever be created. So the handshake is attempted and, if refused, we simply do not
    * repeat SET_FLAGS: the real gate is whether the node answers GET_GPUPROPS below, which a
    * working kbase context does however it was set up and a non-kbase node never does. */
   /* A CSF kbase (UAPI 1.x) moved the handshake to number 52; its number 0 is a dummy that
    * refuses, and once refused no handshake succeeds on that file. So 52 goes first. A JM kbase
    * refuses 52 with EPERM before the handshake without changing anything, or, where 52 is its
    * handshake too, answers with its own major (11), which the context then simply runs at. */
   struct kbase_ioctl_version_check vc = {.major = 1, .minor = 21};
   bool fresh_context = pan_kmod_ioctl(fd, KBASE_IOCTL_CSF_VERSION_CHECK, &vc) == 0;
   if (!fresh_context) {
      vc = (struct kbase_ioctl_version_check){.major = 11, .minor = 31};
      fresh_context = pan_kmod_ioctl(fd, KBASE_IOCTL_VERSION_CHECK, &vc) == 0;
   }

   if (fresh_context) {
      struct kbase_ioctl_set_flags sf = {.create_flags = 0};
      if (pan_kmod_ioctl(fd, KBASE_IOCTL_SET_FLAGS, &sf)) {
         mesa_loge("kbase: SET_FLAGS failed (err=%d)", errno);
         goto err_free_dev;
      }

      /* THE ORDER IS SET_FLAGS FIRST, THEN THE TRACKING PAGE, and it is not cosmetic. Mapping
       * it first is refused with EPERM and leaves the context half initialised, after which
       * EVERY MEM_ALLOC fails with EINVAL -- including a single page with the exact flags the
       * vendor uses successfully. That is what the failure looks like, so it invites blaming the
       * allocation flags rather than the setup. This is the vendor's own order, read off the
       * captured trace. */
      if (mmap(NULL, 4096, PROT_NONE, MAP_SHARED, fd, BASE_MEM_MAP_TRACKING_HANDLE) ==
          MAP_FAILED) {
         mesa_loge("kbase: failed to map the tracking page (err=%d)", errno);
         goto err_free_dev;
      }

      /* Reserve the executable VA zone. Without this, an allocation asking for GPU_EX is
       * silently downgraded to SAME_VA and returns a cookie instead of an address -- silently,
       * because nothing fails: the allocation succeeds and only the address is wrong. Not fatal
       * if the kernel refuses it; shader BOs then just live in the ordinary zone. */
      struct kbase_ioctl_mem_exec_init ei = {.va_pages = KBASE_EXEC_ZONE_PAGES};

      /* CSF: the kernel's own allocations for this context (tiler heap contexts and chunks)
       * come from the CUSTOM_VA zone, which a 64-bit context only has once JIT is initialised:
       * kbase carves it out of SAME_VA then. Without it CS_TILER_HEAP_INIT is ENOMEM for any
       * parameters (probe/mali/csfheap.c). It must come before the first allocation. */
      if (vc.major == 1) {
         struct kbase_ioctl_mem_jit_init jit = {
            .va_pages = KBASE_CSF_JIT_VA_PAGES,
            .max_allocations = 255,
            .phys_pages = KBASE_CSF_JIT_VA_PAGES,
         };
         if (pan_kmod_ioctl(fd, KBASE_IOCTL_MEM_JIT_INIT, &jit))
            mesa_logw("kbase: MEM_JIT_INIT failed (err=%d); no tiler heap", errno);
      }
      if (pan_kmod_ioctl(fd, KBASE_IOCTL_MEM_EXEC_INIT, &ei))
         mesa_logw("kbase: MEM_EXEC_INIT failed (err=%d); executable BOs will be SAME_VA", errno);
   }

   const struct pan_kmod_driver drv_info = {
      .version = {.major = vc.major, .minor = vc.minor},
   };
   if (pan_kmod_dev_init(&kbase_dev->base, fd, flags, &drv_info, allocator, &kbase_kmod_ops,
                         pan_kmod_kbase_sync_provider())) {
      mesa_loge("kbase: out of memory");
      goto err_free_dev;
   }

   if (!kbase_kmod_query_props(fd, &kbase_dev->base.props)) {
      pan_kmod_dev_cleanup(&kbase_dev->base);
      goto err_free_dev;
   }

   const struct pan_kmod_dev_props *props = &kbase_dev->base.props;
   if (!pan_get_model(props->gpu_id, props->gpu_variant,
                      util_bitcount64(props->shader_present), props->gpu_features)) {
      mesa_loge("kbase: unsupported GPU ID %#" PRIx64
                " (architecture v%u, variant %#x)",
                props->gpu_id, pan_arch(props->gpu_id), props->gpu_variant);
      pan_kmod_dev_cleanup(&kbase_dev->base);
      goto err_free_dev;
   }

   if (fresh_context)
      mesa_logi("kbase: UAPI %u.%u, GPU ID %#" PRIx64 " variant %#x, shader cores %#" PRIx64,
                vc.major, vc.minor, props->gpu_id, props->gpu_variant, props->shader_present);

   kbase_dev->next_handle = 1;
   kbase_queue_init(&kbase_dev->queue);

   /* A dup()ed fd of an existing context answers neither handshake, so CSF is decided by the
    * GPU: v10 and later are CSF parts. */
   kbase_dev->csf = PAN_ARCH_MAJOR(kbase_dev->base.props.gpu_id) >= 10;
   if (kbase_dev->csf) {
      if (!kbase_csf_dev_init(kbase_dev)) {
         kbase_queue_finish(kbase_dev);
         pan_kmod_dev_cleanup(&kbase_dev->base);
         goto err_free_dev;
      }
   } else {
      kbase_dev->atom_layout = kbase_probe_atom_layout_fd(fd);
   }
   return &kbase_dev->base;

err_free_dev:
   pan_kmod_free(allocator, kbase_dev);
   return NULL;
}

static void
kbase_kmod_dev_destroy(struct pan_kmod_dev *dev)
{
   struct kbase_kmod_dev *kbase_dev = container_of(dev, struct kbase_kmod_dev, base);

   kbase_csf_dev_finish(kbase_dev);
   kbase_queue_finish(kbase_dev);
   pan_kmod_dev_cleanup(dev);
   pan_kmod_free(dev->allocator, kbase_dev);
}

static struct pan_kmod_va_range
kbase_kmod_dev_query_user_va_range(const struct pan_kmod_dev *dev)
{
   /* kbase hands out the VA itself, so this only has to describe the space those addresses live
    * in. MMU_FEATURES carries the VA width in its low byte (0x30 = 48 bits on the reference
    * part). The first 4 GB are left alone: kbase uses low addresses for its own special
    * mappings, and the tracking page sits at 3 << 12. */
   const unsigned va_bits = MMU_FEATURES_VA_BITS(dev->props.mmu_features);

   return (struct pan_kmod_va_range){
      .start = 4ull * 1024 * 1024 * 1024,
      .size = (1ull << va_bits) - (4ull * 1024 * 1024 * 1024),
   };
}

/* ---- buffer objects ------------------------------------------------------------------------
 *
 * THE MEMORY MODEL IS NOT WHAT A FIRST READING OF THE TRAFFIC SUGGESTS, and the first version
 * of this backend got it wrong in a way nothing could catch until something was submitted.
 *
 * MEM_ALLOC's out.gpu_va is NOT always an address. Three vendor records:
 *
 *     flags 0x204f -> 0x41000     flags 0x380f -> 0x41000     (185 pages, and 1 page)
 *     flags 0x17   -> 0x0000007f00001000
 *
 * A value that repeats across allocations of different sizes is not an address. 0x41000 is a
 * COOKIE. The measurement that settles it is MEM_QUERY (probe/mali/maliva.c): the kernel does
 * not recognise 0x41000 as a region, and DOES recognise the address the subsequent mmap
 * returned. So for an ordinary allocation:
 *
 *     the GPU VA is the address mmap GIVES BACK, not the value MEM_ALLOC returned.
 *
 * kbase forces BASE_MEM_SAME_VA on for 64-bit clients -- it ORs 0x2000 into the flags it returns
 * even when we did not ask for it -- and a SAME_VA region's GPU address is its CPU address. The
 * one exception is the odd record above, and it is the only one with the GPU_EX bit:
 * executable allocations come from a separate zone with real addresses. That zone does not exist
 * until ioctl 38 reserves it, which is why the vendor calls it exactly once at startup and why,
 * without it, even flags 0x17 comes back as a cookie. Measured as an A/B.
 *
 * Consequences, each of them measured rather than reasoned:
 *
 *   - An ANCHOR mapping is taken at allocation time. It is what fixes the GPU VA, and it must
 *     outlive every mapping PanVK makes, because for a SAME_VA region munmap IS the free --
 *     MEM_FREE refuses it (EINVAL) in every form. Without the anchor, vkUnmapMemory would
 *     destroy the allocation.
 *   - A SAME_VA region can be mapped AGAIN at offset = its own address; the second mapping lands
 *     at a different CPU address and reads the same memory. That is what lets
 *     bo_get_mmap_offset keep working for PanVK on top of the anchor.
 *   - An EXEC region is the mirror image: MEM_FREE works on it, a second mmap does not (ENOMEM),
 *     and GPU_WR alongside GPU_EX is refused outright, so the zone is for shader code only.
 *
 * pan_kmod still wants a u32 handle to key its BO table on, so one is synthesised per device.
 */

static uint64_t kbase_import_dmabuf(struct pan_kmod_dev *dev, int fd, off_t size,
                                    void **anchor_out);

/* <linux/dma-heap.h> */
struct kbase_dma_heap_allocation_data {
   uint64_t len;
   uint32_t fd;
   uint32_t fd_flags;
   uint64_t heap_flags;
};
#define KBASE_DMA_HEAP_IOCTL_ALLOC _IOWR('H', 0x0, struct kbase_dma_heap_allocation_data)

static struct pan_kmod_bo *
kbase_alloc_exportable(struct pan_kmod_dev *dev, struct kbase_kmod_bo *bo, uint64_t pages,
                       uint32_t flags)
{
   struct kbase_kmod_dev *kbase_dev = container_of(dev, struct kbase_kmod_dev, base);

   /* The GPU is not IO-coherent here, and PanVK maps exported memory without WB_MMAP, as
    * host-coherent: the uncached system heap matches that. Apps may open it (appdomain has
    * dmabuf_system_heap_device). */
   const char *heap = (flags & PAN_KMOD_BO_FLAG_WB_MMAP) ? "/dev/dma_heap/system"
                                                         : "/dev/dma_heap/system-uncached";
   int heap_fd = open(heap, O_RDONLY | O_CLOEXEC);
   if (heap_fd < 0) {
      mesa_loge("kbase: opening %s for exportable memory failed (err=%d)", heap, errno);
      pan_kmod_dev_free(dev, bo);
      return NULL;
   }

   struct kbase_dma_heap_allocation_data data = {
      .len = pages * 4096,
      .fd_flags = O_RDWR | O_CLOEXEC,
   };
   int ret = ioctl(heap_fd, KBASE_DMA_HEAP_IOCTL_ALLOC, &data);
   close(heap_fd);
   if (ret) {
      mesa_loge("kbase: %s: allocating %" PRIu64 " pages failed (err=%d)", heap, pages, errno);
      pan_kmod_dev_free(dev, bo);
      return NULL;
   }

   void *anchor;
   const uint64_t got = kbase_import_dmabuf(dev, data.fd, pages * 4096, &anchor);
   if (!got) {
      close(data.fd);
      pan_kmod_dev_free(dev, bo);
      return NULL;
   }

   bo->exec = false;
   bo->anchor = anchor;
   bo->gpu_va = (uint64_t)(uintptr_t)anchor;
   bo->dmabuf = data.fd;
   pan_kmod_bo_init(&bo->base, dev, NULL, got * 4096, flags & ~PAN_KMOD_BO_FLAG_WB_MMAP,
                    p_atomic_inc_return(&kbase_dev->next_handle));
   kbase_mem_count_bo(bo, PAN_KMOD_KBASE_MEM_EXPORT);
   return &bo->base;
}

/* A cookie that was never mapped: the region behind it would stay until the context closes. */
static void
kbase_drop_cookie(struct pan_kmod_dev *dev, uint64_t cookie)
{
   struct kbase_ioctl_mem_free req = {.gpu_addr = cookie};
   if (pan_kmod_ioctl(dev->fd, KBASE_IOCTL_MEM_FREE, &req))
      mesa_loge("kbase: MEM_FREE of the cookie 0x%" PRIx64 " failed (err=%d)", cookie, errno);
}

static _Unwind_Reason_Code
kbase_report_frame(struct _Unwind_Context *ctx, void *data)
{
   unsigned *n = data;
   const uintptr_t pc = _Unwind_GetIP(ctx);
   Dl_info info;

   if (pc && dladdr((void *)pc, &info) && info.dli_fname) {
      const char *name = strrchr(info.dli_fname, '/');
      mesa_loge("kbase:   #%u 0x%" PRIxPTR " %s", *n, pc - (uintptr_t)info.dli_fbase,
                name ? name + 1 : info.dli_fname);
   }
   return ++*n < 24 ? _URC_NO_REASON : _URC_END_OF_STACK;
}

/* Once, when a mapping fails: usually the process has all the mappings it may have (65530), and
 * by the time anybody looks they are gone again. Says what they are and who asked for one more. */
static void
kbase_report_mappings(void)
{
   static int done;
   if (p_atomic_xchg(&done, 1))
      return;

   /* GPU mappings by size (4 KiB, 16, 64, 256, 1 MiB, more), then everything else. */
   unsigned gpu[6] = {0}, total = 0, anon = 0, file = 0;
   char line[512];
   FILE *f = fopen("/proc/self/maps", "re");
   if (!f)
      return;
   while (fgets(line, sizeof(line), f)) {
      uint64_t start, end;
      if (sscanf(line, "%" SCNx64 "-%" SCNx64, &start, &end) != 2)
         continue;
      total++;
      if (strstr(line, "/dev/mali")) {
         const uint64_t kib = (end - start) >> 10;
         gpu[kib <= 4 ? 0 : kib <= 16 ? 1 : kib <= 64 ? 2 : kib <= 256 ? 3 : kib <= 1024 ? 4 : 5]++;
      } else if (strchr(line, '/')) {
         file++;
      } else {
         anon++;
      }
   }
   fclose(f);
   mesa_loge("kbase: %u mappings: GPU %u up to 4 KiB, %u to 16, %u to 64, %u to 256, %u to 1024, "
             "%u larger; %u without a file, %u of files. Asked for by:",
             total, gpu[0], gpu[1], gpu[2], gpu[3], gpu[4], gpu[5], anon, file);
   unsigned n = 0;
   _Unwind_Backtrace(kbase_report_frame, &n);
}

static struct pan_kmod_bo *
kbase_kmod_bo_alloc(struct pan_kmod_dev *dev, struct pan_kmod_vm *exclusive_vm, uint64_t size,
                    uint32_t flags)
{
   struct kbase_kmod_dev *kbase_dev = container_of(dev, struct kbase_kmod_dev, base);

   /* Nothing in the captured traffic shows how to ask for a GPU-uncached mapping on the JM
    * kernels, and guessing a flag bit there would be silently wrong rather than loudly. Refuse, as
    * panfrost_kmod does. The CSF UAPI has it (BASE_MEM_UNCACHED_GPU). */
   if ((flags & PAN_KMOD_BO_FLAG_GPU_UNCACHED) && !kbase_dev->csf)
      return NULL;

   const bool exec = flags & PAN_KMOD_BO_FLAG_EXECUTABLE;
   const bool grow = !exec && (flags & PAN_KMOD_BO_FLAG_ALLOC_ON_FAULT);

   struct kbase_kmod_bo *bo = pan_kmod_dev_alloc(dev, sizeof(*bo));
   if (!bo)
      return NULL;
   bo->dmabuf = -1;

   const uint64_t pages = DIV_ROUND_UP(size, 4096);

   /* PanVK allocates exportable memory without an exclusive VM. kbase cannot export its own
    * memory, so that memory comes from a dma-buf heap and is imported like any dma-buf. */
   if (!exclusive_vm && !exec)
      return kbase_alloc_exportable(dev, bo, pages, flags);

   union kbase_ioctl_mem_alloc req = {
      .in = {
         .va_pages = pages,
         .commit_pages = grow ? MIN2(pages, KBASE_GROW_INITIAL_PAGES) : pages,
         .extension = grow ? KBASE_GROW_STEP_PAGES : 0,
         .flags = exec ? KBASE_MEM_FLAGS_EXEC
                       : KBASE_MEM_FLAGS_RW | (grow ? BASE_MEM_GROW_ON_GPF : 0) |
                            ((flags & PAN_KMOD_BO_FLAG_WB_MMAP) ? BASE_MEM_CACHED_CPU : 0),
      },
   };

   if (!exec) {
      req.in.flags |= (uint64_t)debug_get_option_kbase_mem_set();
      req.in.flags &= ~(uint64_t)debug_get_option_kbase_mem_clr();
   }

   /* Not CSF_EVENT memory, although a queue descheduled while waiting on a sync object is
    * only resumed by kbase re-reading that object through the permanent kernel mapping such
    * memory has: kbase makes CSF_EVENT memory GPU-uncached on a system that is not fully
    * coherent, and the tiler does not work out of it (a draw rasterised nothing, every
    * descriptor and the vertex data in it; a plain BO draws). PanVK's waits are on queues of the
    * same group, one of which is making progress, so the group is not idle while they wait. */
   if (kbase_dev->csf && !exec && (flags & PAN_KMOD_BO_FLAG_GPU_UNCACHED))
      req.in.flags |= BASE_MEM_UNCACHED_GPU;

   /* Sync objects: CSF_EVENT, in exactly the shape csfring allocated its seqnos with (kbase adds
    * CACHED_CPU and COHERENT_SYSTEM itself, and refuses the vendor's RW shape with the flag). */
   if (kbase_dev->csf && !exec && !grow && (flags & PAN_KMOD_BO_FLAG_KBASE_SYNC))
      req.in.flags = 0xfull | BASE_MEM_SAME_VA | BASE_MEM_CSF_EVENT;

   const int64_t group_option = debug_get_option_kbase_mem_group();
   const uint64_t group = group_option >= 0 ? group_option & 0xf
                          : PAN_ARCH_MAJOR(dev->props.gpu_id) == 15 ? 10 : 0;
   const bool grouped = kbase_dev->csf && !exec && !grow && group &&
                        !(flags & (PAN_KMOD_BO_FLAG_WB_MMAP | PAN_KMOD_BO_FLAG_GPU_UNCACHED |
                                   PAN_KMOD_BO_FLAG_KBASE_SYNC)) &&
                        !(req.in.flags & BASE_MEM_GROUP_ID_MASK);
   if (grouped) {
      union kbase_ioctl_mem_alloc grouped_req = req;
      grouped_req.in.flags |= group << BASE_MEM_GROUP_ID_SHIFT;
      if (!pan_kmod_ioctl(dev->fd, KBASE_IOCTL_MEM_ALLOC, &grouped_req)) {
         req = grouped_req;
         goto allocated;
      }
   }

   if (pan_kmod_ioctl(dev->fd, KBASE_IOCTL_MEM_ALLOC, &req)) {
      mesa_loge("kbase: MEM_ALLOC of %" PRIu64 " pages, flags 0x%" PRIx64 ", failed (err=%d)",
                pages, (uint64_t)req.in.flags, errno);
      pan_kmod_dev_free(dev, bo);
      return NULL;
   }

allocated:
   bo->exec = exec;
   bo->anchor = NULL;

   if (exec) {
      /* The exec zone hands back the address itself. Leave the mapping to whoever wants one:
       * this zone allows only a single mmap, so taking an anchor here would spend it. */
      bo->gpu_va = req.out.gpu_va;
   } else {
      /* req.out.gpu_va is a cookie. Spend it on the anchor, and the address that comes back is
       * the GPU VA. The anchor is never unmapped before bo_free, because unmapping it frees the
       * allocation. */
      void *anchor = mmap(NULL, pages * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, dev->fd,
                          (off_t)req.out.gpu_va);
      if (anchor == MAP_FAILED) {
         mesa_loge("kbase: could not map the anchor for cookie 0x%" PRIx64 " (err=%d)",
                   (uint64_t)req.out.gpu_va, errno);
         kbase_report_mappings();
         kbase_drop_cookie(dev, req.out.gpu_va);
         pan_kmod_dev_free(dev, bo);
         return NULL;
      }
      bo->anchor = anchor;
      bo->gpu_va = (uint64_t)(uintptr_t)anchor;
   }

   pan_kmod_bo_init(&bo->base, dev, exclusive_vm, pages * 4096, flags,
                    p_atomic_inc_return(&kbase_dev->next_handle));
   kbase_mem_count_bo(bo, exec   ? PAN_KMOD_KBASE_MEM_EXEC
                          : grow ? PAN_KMOD_KBASE_MEM_GROW
                                 : PAN_KMOD_KBASE_MEM_BUFFER);
   return &bo->base;
}

/* Pins an imported range of process memory and maps it on the GPU, or undoes that. */
static bool
kbase_sticky_resource(struct pan_kmod_dev *dev, uint64_t gpu_va, bool map)
{
   struct kbase_ioctl_sticky_resource req = {
      .count = 1,
      .address = (uint64_t)(uintptr_t)&gpu_va,
   };
   if (!pan_kmod_ioctl(dev->fd,
                       map ? KBASE_IOCTL_STICKY_RESOURCE_MAP : KBASE_IOCTL_STICKY_RESOURCE_UNMAP,
                       &req))
      return true;
   mesa_loge("kbase: STICKY_RESOURCE_%s(0x%" PRIx64 ") failed (err=%d)", map ? "MAP" : "UNMAP",
             gpu_va, errno);
   return false;
}

static void
kbase_kmod_bo_free(struct pan_kmod_bo *bo)
{
   struct kbase_kmod_bo *kbase_bo = container_of(bo, struct kbase_kmod_bo, base);

   kbase_mem_uncount_bo(kbase_bo);
   if (kbase_bo->exec) {
      struct kbase_ioctl_mem_free req = {.gpu_addr = kbase_bo->gpu_va};
      if (pan_kmod_ioctl(bo->dev->fd, KBASE_IOCTL_MEM_FREE, &req))
         mesa_loge("kbase: MEM_FREE(0x%" PRIx64 ") failed (err=%d)", kbase_bo->gpu_va, errno);
   } else if (kbase_bo->anchor) {
      if (kbase_bo->user_pages) {
         /* kbase ends the DMA mapping with a sync for the CPU, which throws away what the CPU caches hold of these
          * pages. The memory stays the application's: write it back first. */
         util_flush_range(kbase_bo->user_pages, bo->size);
         kbase_sticky_resource(bo->dev, kbase_bo->gpu_va, false);
      }
      /* Dropping the anchor IS the free for a SAME_VA region. MEM_FREE refuses these. */
      if (munmap(kbase_bo->anchor, bo->size))
         mesa_loge("kbase: releasing the anchor at %p failed (err=%d)", kbase_bo->anchor, errno);

   }
   if (kbase_bo->dmabuf >= 0)
      close(kbase_bo->dmabuf);

   pan_kmod_dev_free(bo->dev, kbase_bo);
}

static void *
kbase_kmod_bo_mmap(struct pan_kmod_bo *bo, int prot, int flags, void *host_addr)
{
   /* Both zones map at offset = the BO's GPU VA. For an exec BO that is the address the kernel
    * returned; for an ordinary one it is the anchor's address, and mapping it again yields a
    * second CPU view of the same memory. */
   const struct kbase_kmod_bo *kbase_bo = container_of(bo, struct kbase_kmod_bo, base);

   /* The process has these pages mapped already; the anchor is no CPU view of them. */
   if (kbase_bo->user_pages)
      return MAP_FAILED;

   /* A BO backed by a dma-buf is mapped through the dma-buf itself: kbase refuses MAP_FIXED
    * and address hints on its own mappings, the dma-buf does not (VK_EXT_map_memory_placed). */
   if (kbase_bo->dmabuf >= 0)
      return os_mmap(host_addr, bo->size, prot, flags, kbase_bo->dmabuf, 0);

   void *host = os_mmap(host_addr, bo->size, prot, flags, bo->dev->fd, (off_t)kbase_bo->gpu_va);
   if (host == MAP_FAILED) {
      const int err = errno;
      kbase_report_mappings();
      errno = err;
   }
   return host;
}

/* The view of the BO that the process has anyway, NULL when it has none the CPU may use. It lives as
 * long as the BO and must not be unmapped. A process may have 65530 mappings, and a game with tens
 * of thousands of small objects gets near that: driver memory needs no second view. */
void *
pan_kmod_kbase_bo_host(const struct pan_kmod_bo *bo)
{
   if (!pan_kmod_dev_is_kbase(bo->dev) || (bo->flags & PAN_KMOD_BO_FLAG_NO_MMAP))
      return NULL;

   const struct kbase_kmod_bo *kbase_bo = container_of(bo, struct kbase_kmod_bo, base);
   return kbase_bo->user_pages || kbase_bo->dmabuf >= 0 ? NULL : kbase_bo->anchor;
}

static int
kbase_kmod_bo_export(struct pan_kmod_bo *bo)
{
   /* kbase memory of its own has no dma-buf to hand out: only a BO that was allocated from a
    * dma-buf heap (exportable memory) or imported has one. */
   const int dmabuf = container_of(bo, struct kbase_kmod_bo, base)->dmabuf;
   if (dmabuf < 0) {
      mesa_loge("kbase: bo_export of memory that was not allocated exportable");
      return -1;
   }
   int fd = os_dupfd_cloexec(dmabuf);
   if (fd >= 0)
      bo->flags |= PAN_KMOD_BO_FLAG_EXPORTED;
   return fd;
}

static bool
kbase_kmod_bo_wait(struct pan_kmod_bo *bo, int64_t timeout_ns, bool for_read_only_access)
{
   /* NOT IMPLEMENTED, and deliberately reported rather than faked as success. kbase expresses
    * completion through job atoms and its own fence fds, not through a per-BO wait, so this
    * needs the submission path before it can mean anything. Returning true here would turn a
    * missing sync into silent corruption. */
   mesa_loge("kbase: bo_wait is not implemented yet");
   return false;
}

/* Imports a dma-buf as a SAME_VA region and maps its anchor. Returns the size in pages, or 0. */
static uint64_t
kbase_import_dmabuf(struct pan_kmod_dev *dev, int fd, off_t size, void **anchor_out)
{
   /* The vendor driver's flags. COHERENT_LOCAL decides how the GPU's page table marks the
    * pages: inner shareable. Every driver that maps the same buffer must agree on it. SurfaceFlinger
    * composes with the vendor driver, and when both read one screen buffer at the same time and we had
    * mapped it without the flag, the GPU raised GPU_SHAREABILITY_FAULT (0x88) and was reset. */
   int dmabuf = fd;
   union kbase_ioctl_mem_import req = {
      .in = {
         .flags = 0xfull | BASE_MEM_COHERENT_LOCAL,
         .phandle = (uint64_t)(uintptr_t)&dmabuf,
         .type = BASE_MEM_IMPORT_TYPE_UMM,
      },
   };
   const uint64_t group = debug_get_option_kbase_import_group() & 0xf;
   bool imported = false;
   if (group) {
      union kbase_ioctl_mem_import grouped_req = req;
      grouped_req.in.flags |= group << BASE_MEM_GROUP_ID_SHIFT;
      if (!pan_kmod_ioctl(dev->fd, KBASE_IOCTL_MEM_IMPORT, &grouped_req)) {
         req = grouped_req;
         imported = true;
      } else if (debug_get_option_kbase_g2_diagnostics()) {
         mesa_logw("kbase: MEM_IMPORT with memory group %" PRIu64 " failed (err=%d), "
                   "importing without it", group, errno);
      }
   }
   if (!imported && pan_kmod_ioctl(dev->fd, KBASE_IOCTL_MEM_IMPORT, &req)) {
      mesa_loge("kbase: MEM_IMPORT of dma-buf fd %d failed (err=%d)", fd, errno);
      return 0;
   }

   const uint64_t pages = req.out.va_pages;
   if (!(req.out.flags & (BASE_MEM_SAME_VA | BASE_MEM_NEED_MMAP)) || pages * 4096 < size) {
      mesa_loge("kbase: MEM_IMPORT returned flags 0x%" PRIx64 ", %" PRIu64 " pages for %" PRIu64
                " bytes; only a SAME_VA import is handled",
                (uint64_t)req.out.flags, pages, size);
      return 0;
   }

   void *anchor = mmap(NULL, pages * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, dev->fd,
                       (off_t)req.out.gpu_va);
   if (anchor == MAP_FAILED) {
      mesa_loge("kbase: could not map the imported cookie 0x%" PRIx64 " (err=%d)",
                (uint64_t)req.out.gpu_va, errno);
      return 0;
   }

   *anchor_out = anchor;
   return pages;
}

/* Called with dev->handle_to_bo.lock held. kbase has no handle namespace a dma-buf maps back
 * to, so every import is a new BO, registered under a handle of ours. */
static struct pan_kmod_bo *
kbase_kmod_bo_import(struct pan_kmod_dev *dev, int fd)
{
   struct kbase_kmod_dev *kbase_dev = container_of(dev, struct kbase_kmod_dev, base);

   const off_t size = lseek(fd, 0, SEEK_END);
   if (size <= 0) {
      mesa_loge("kbase: invalid dmabuf size");
      return NULL;
   }

   struct kbase_kmod_bo *bo = pan_kmod_dev_alloc(dev, sizeof(*bo));
   if (!bo)
      return NULL;

   void *anchor;
   const uint64_t pages = kbase_import_dmabuf(dev, fd, size, &anchor);
   if (!pages) {
      pan_kmod_dev_free(dev, bo);
      return NULL;
   }

   bo->exec = false;
   bo->anchor = anchor;
   bo->gpu_va = (uint64_t)(uintptr_t)anchor;
   /* Kept so the memory can be exported again (exportFromImportedHandleTypes). */
   bo->dmabuf = os_dupfd_cloexec(fd);
   pan_kmod_bo_init(&bo->base, dev, NULL, pages * 4096, PAN_KMOD_BO_FLAG_IMPORTED,
                    p_atomic_inc_return(&kbase_dev->next_handle));
   kbase_mem_count_bo(bo, PAN_KMOD_KBASE_MEM_IMPORT);

   struct pan_kmod_bo **slot = util_sparse_array_get(&dev->handle_to_bo.array, bo->base.handle);
   if (bo->dmabuf < 0 || !slot) {
      kbase_kmod_bo_free(&bo->base);
      return NULL;
   }
   *slot = &bo->base;
   return &bo->base;
}

/* VK_EXT_external_memory_host. The CPU keeps using its own mapping of the pages, which is cached,
 * and the GPU does not snoop it: cache maintenance is the application's, or goes through the
 * WB_MMAP flag (pan_kmod_queue_bo_map_sync) when the memory object is mapped. */
static struct pan_kmod_bo *
kbase_kmod_bo_import_host_ptr(struct pan_kmod_dev *dev, void *ptr, uint64_t size)
{
   struct kbase_kmod_dev *kbase_dev = container_of(dev, struct kbase_kmod_dev, base);

   if (!size || ((uintptr_t)ptr & 4095) || (size & 4095)) {
      mesa_loge("kbase: host memory %p, %" PRIu64 " bytes is not page aligned", ptr, size);
      return NULL;
   }

   struct kbase_kmod_bo *bo = pan_kmod_dev_alloc(dev, sizeof(*bo));
   if (!bo)
      return NULL;

   struct base_mem_import_user_buffer range = {.ptr = (uintptr_t)ptr, .length = size};
   union kbase_ioctl_mem_import req = {
      .in = {
         .flags = 0xfull | BASE_MEM_COHERENT_LOCAL | BASE_MEM_CACHED_CPU,
         .phandle = (uint64_t)(uintptr_t)&range,
         .type = BASE_MEM_IMPORT_TYPE_USER_BUFFER,
      },
   };
   if (pan_kmod_ioctl(dev->fd, KBASE_IOCTL_MEM_IMPORT, &req)) {
      mesa_loge("kbase: MEM_IMPORT of %" PRIu64 " bytes at %p failed (err=%d)", size, ptr, errno);
      goto err_free;
   }
   if (!(req.out.flags & BASE_MEM_NEED_MMAP) || req.out.va_pages * 4096 < size) {
      mesa_loge("kbase: MEM_IMPORT of host memory returned flags 0x%" PRIx64 ", %" PRIu64
                " pages", (uint64_t)req.out.flags, (uint64_t)req.out.va_pages);
      goto err_free;
   }

   size = req.out.va_pages * 4096;
   void *anchor = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, dev->fd,
                       (off_t)req.out.gpu_va);
   if (anchor == MAP_FAILED) {
      mesa_loge("kbase: could not map the host memory cookie 0x%" PRIx64 " (err=%d)",
                (uint64_t)req.out.gpu_va, errno);
      kbase_drop_cookie(dev, req.out.gpu_va);
      goto err_free;
   }

   if (!kbase_sticky_resource(dev, (uintptr_t)anchor, true)) {
      munmap(anchor, size);
      goto err_free;
   }

   bo->exec = false;
   bo->user_pages = ptr;
   bo->anchor = anchor;
   bo->gpu_va = (uint64_t)(uintptr_t)anchor;
   bo->dmabuf = -1;
   pan_kmod_bo_init(&bo->base, dev, NULL, size, PAN_KMOD_BO_FLAG_WB_MMAP,
                    p_atomic_inc_return(&kbase_dev->next_handle));
   kbase_mem_count_bo(bo, PAN_KMOD_KBASE_MEM_HOST);
   return &bo->base;

err_free:
   pan_kmod_dev_free(dev, bo);
   return NULL;
}

/* ---- address space -------------------------------------------------------------------------
 *
 * kbase gives a context exactly one GPU address space and assigns every VA itself at allocation
 * time, so there is nothing to create and nothing to bind. That is not a compromise forced by
 * this backend: DRM panfrost behaves the same way, and panfrost_kmod likewise refuses anything
 * but PAN_KMOD_VM_FLAG_AUTO_VA, one VM per device, and whole-BO mappings. */

static struct pan_kmod_vm *
kbase_kmod_vm_create(struct pan_kmod_dev *dev, uint32_t flags, uint64_t va_start,
                     uint64_t va_range)
{
   struct kbase_kmod_dev *kbase_dev = container_of(dev, struct kbase_kmod_dev, base);

   if (kbase_dev->vm) {
      mesa_loge("kbase: only one VM per device is supported");
      return NULL;
   }

   if (!(flags & PAN_KMOD_VM_FLAG_AUTO_VA)) {
      mesa_loge("kbase: only PAN_KMOD_VM_FLAG_AUTO_VA is supported -- the kernel owns the VA");
      return NULL;
   }

   struct kbase_kmod_vm *vm = pan_kmod_dev_alloc(dev, sizeof(*vm));
   if (!vm)
      return NULL;

   pan_kmod_vm_init(&vm->base, dev, 0, flags);
   kbase_dev->vm = vm;
   return &vm->base;
}

static void
kbase_kmod_vm_destroy(struct pan_kmod_vm *vm)
{
   struct kbase_kmod_dev *kbase_dev = container_of(vm->dev, struct kbase_kmod_dev, base);
   struct kbase_kmod_vm *kbase_vm = container_of(vm, struct kbase_kmod_vm, base);

   kbase_dev->vm = NULL;
   pan_kmod_vm_cleanup(vm);
   pan_kmod_dev_free(vm->dev, kbase_vm);
}

static int
kbase_kmod_vm_bind(struct pan_kmod_vm *vm, enum pan_kmod_vm_op_mode mode,
                   struct pan_kmod_vm_op *ops, uint32_t op_count)
{
   if (mode != PAN_KMOD_VM_OP_MODE_IMMEDIATE &&
       mode != PAN_KMOD_VM_OP_MODE_DEFER_TO_NEXT_IDLE_POINT) {
      mesa_loge("kbase: unsupported vm_bind mode %d", mode);
      return -1;
   }

   for (uint32_t i = 0; i < op_count; i++) {
      if (ops[i].type == PAN_KMOD_VM_OP_TYPE_MAP) {
         if (ops[i].va.start != PAN_KMOD_VM_MAP_AUTO_VA) {
            mesa_loge("kbase: only auto-VA mapping is possible -- the kernel picks the address");
            return -1;
         }
         /* The mapping already exists: MEM_ALLOC created it and returned its VA. Report that
          * address back so the caller learns where the kernel put it. */
         struct kbase_kmod_bo *bo = container_of(ops[i].map.bo, struct kbase_kmod_bo, base);
         ops[i].va.start = bo->gpu_va;
      } else if (ops[i].type != PAN_KMOD_VM_OP_TYPE_UNMAP) {
         mesa_loge("kbase: unsupported vm_bind op %d", ops[i].type);
         return -1;
      }
      /* UNMAP is a no-op: the mapping goes away with the allocation, in bo_free. */
   }

   return 0;
}

/* ---- sync objects ----------------------------------------------------------------------------
 *
 * kbase has no syncobjs, and the DRM syncobj ioctls panvk used to issue on the kbase fd only
 * worked on the Exynos kernel because it returns success for DRM ioctls it does not implement
 * (see "THE TRAP" below): every wait "succeeded" at once and nothing was ever signaled. A
 * MediaTek kbase (Galaxy A31, Mali-G52) rejects them, so panvk found no device there at all.
 *
 * So the objects live in this process: binary, in one process-wide table indexed by handle, with
 * waits on a condition variable (CLOCK_MONOTONIC, DRM's absolute timeouts and -ETIME). A GPU
 * signal is done by the kmod's event thread when the submission that carries it completes
 * (pan_kmod_kbase_submit_async); until then the object is SUBMITTED, which is what a DRM
 * syncobj holding an unsignaled fence is, and satisfies WAIT_AVAILABLE. A submitted object can
 * hold a sync file from a kbase fence-trigger atom that signals with the GPU work: that is what
 * an export hands to the compositor, so presenting never waits for the GPU. */

enum ks_state {
   KS_FREE = 0,
   KS_UNSIGNALED,
   KS_SIGNALED,
   KS_SUBMITTED,
};

struct ks_obj {
   uint8_t state;
   /* KS_SUBMITTED from an import: nothing here signals it, the sync file below does. */
   bool external;
   int fd; /* KS_SUBMITTED: a sync file signaling with it, or -1 */
   /* KS_SUBMITTED by a CSF submission: its group and seqno, so a later submission on the same
    * group can wait for it on the GPU (pan_kmod_kbase_sync_csf_split). */
   const void *csf_group;
   uint64_t csf_seq;
   /* Diagnostics: when the event thread signaled it, 0 otherwise. */
   uint64_t signal_ns;
   /* Changes with every state change, so a completion can tell that the object it was to
    * signal has since been reset, re-submitted or recycled (ks_gen_next). */
   uint64_t gen;
};

static pthread_mutex_t ks_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ks_cond;
static pthread_once_t ks_once = PTHREAD_ONCE_INIT;
static struct ks_obj *ks_objs;
static uint32_t ks_cap, ks_hint;
static uint64_t ks_gen_next;

/* The runtime (vk_drm_syncobj.c) tells a timeout from an error by errno == ETIME, the way
 * libdrm's wrappers leave it: every failure here sets errno too. Without it, a fence that was
 * merely not signaled yet read as a lost device -- which never happened while every submission
 * blocked, and killed Minecraft once they stopped blocking. */
static int
ks_ret(int ret)
{
   if (ret < 0)
      errno = -ret;
   return ret;
}

static void
ks_init(void)
{
   pthread_condattr_t a;
   pthread_condattr_init(&a);
   pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
   pthread_cond_init(&ks_cond, &a);
   pthread_condattr_destroy(&a);
}

static struct ks_obj *
ks_get(uint32_t h)
{
   return h && h <= ks_cap && ks_objs[h - 1].state != KS_FREE ? &ks_objs[h - 1] : NULL;
}

static void
ks_set_state(struct ks_obj *o, uint8_t state, int fd)
{
   if (o->fd >= 0)
      close(o->fd);
   o->state = state;
   o->external = false;
   o->fd = fd;
   o->csf_group = NULL;
   o->signal_ns = 0;
   o->gen = ++ks_gen_next;
}

static uint64_t ks_now(void);
static void kb_woke(void);

/* Whether waits are timed: for the diagnostics and for pan_kmod_kbase_own_wait_ns(). */
static inline bool
ks_timed(void)
{
   return debug_get_option_kbase_g2_diagnostics() ||
          __atomic_load_n(&kb_awake_queue, __ATOMIC_RELAXED);
}

static int
ks_create(struct util_sync_provider *p, uint32_t flags, uint32_t *handle)
{
   pthread_mutex_lock(&ks_lock);
   uint32_t i = ks_hint;
   while (i < ks_cap && ks_objs[i].state != KS_FREE)
      i++;
   if (i >= ks_cap) {
      for (i = 0; i < ks_cap && ks_objs[i].state != KS_FREE; i++)
         ;
   }
   if (i >= ks_cap) {
      const uint32_t cap = ks_cap ? ks_cap * 2 : 256;
      struct ks_obj *o = realloc(ks_objs, cap * sizeof(*o));
      if (!o) {
         pthread_mutex_unlock(&ks_lock);
         return ks_ret(-ENOMEM);
      }
      for (uint32_t k = ks_cap; k < cap; k++)
         o[k] = (struct ks_obj){.state = KS_FREE, .fd = -1};
      i = ks_cap;
      ks_objs = o;
      ks_cap = cap;
   }
   ks_objs[i] = (struct ks_obj){
      .state = (flags & DRM_SYNCOBJ_CREATE_SIGNALED) ? KS_SIGNALED : KS_UNSIGNALED,
      .fd = -1,
      .gen = ++ks_gen_next};
   ks_hint = i + 1;
   *handle = i + 1;
   pthread_mutex_unlock(&ks_lock);
   return 0;
}

static int
ks_destroy(struct util_sync_provider *p, uint32_t handle)
{
   pthread_mutex_lock(&ks_lock);
   struct ks_obj *o = ks_get(handle);
   if (o) {
      ks_set_state(o, KS_FREE, -1);
      ks_hint = MIN2(ks_hint, handle - 1);
   }
   pthread_mutex_unlock(&ks_lock);
   return ks_ret(o ? 0 : -EINVAL);
}

static int
ks_set(const uint32_t *handles, uint32_t count, uint8_t state)
{
   int ret = 0;
   pthread_mutex_lock(&ks_lock);
   for (uint32_t i = 0; i < count; i++) {
      struct ks_obj *o = ks_get(handles[i]);
      if (o)
         ks_set_state(o, state, -1);
      else
         ret = -EINVAL;
   }
   pthread_cond_broadcast(&ks_cond);
   pthread_mutex_unlock(&ks_lock);
   return ret;
}

static int
ks_signal(struct util_sync_provider *p, const uint32_t *handles, uint32_t count)
{
   return ks_ret(ks_set(handles, count, KS_SIGNALED));
}

static int
ks_reset(struct util_sync_provider *p, const uint32_t *handles, uint32_t count)
{
   return ks_ret(ks_set(handles, count, KS_UNSIGNALED));
}

void
pan_kmod_kbase_sync_submitted(const uint32_t *handles, unsigned count, uint64_t *gens)
{
   pthread_once(&ks_once, ks_init);
   if (!count)
      return;

   pthread_mutex_lock(&ks_lock);
   for (uint32_t i = 0; i < count; i++) {
      struct ks_obj *o = ks_get(handles[i]);
      if (o)
         ks_set_state(o, KS_SUBMITTED, -1);
      if (gens)
         gens[i] = o ? o->gen : 0;
   }
   pthread_cond_broadcast(&ks_cond);
   pthread_mutex_unlock(&ks_lock);
}

void
pan_kmod_kbase_sync_signal_submitted(const uint32_t *handles, const uint64_t *gens,
                                     unsigned count)
{
   pthread_mutex_lock(&ks_lock);
   for (uint32_t i = 0; i < count; i++) {
      struct ks_obj *o = ks_get(handles[i]);
      /* Not ours any more: the application reset it, a later submission signals it, or the
       * handle now names another object. A syncobj would have dropped our fence the same way. */
      if (o && o->gen == gens[i]) {
         ks_set_state(o, KS_SIGNALED, -1);
         if (ks_timed())
            o->signal_ns = ks_now();
      }
   }
   pthread_cond_broadcast(&ks_cond);
   pthread_mutex_unlock(&ks_lock);
}

void
pan_kmod_kbase_sync_attach_fd(const uint32_t *handles, unsigned count, int fd)
{
   if (fd < 0)
      return;
   pthread_mutex_lock(&ks_lock);
   for (uint32_t i = 0; i < count; i++) {
      struct ks_obj *o = ks_get(handles[i]);
      /* Only if still submitted: the event thread may have signaled it already. */
      if (o && o->state == KS_SUBMITTED && o->fd < 0)
         o->fd = dup(fd);
   }
   pthread_mutex_unlock(&ks_lock);
}

void
pan_kmod_kbase_sync_attach_csf(const uint32_t *handles, unsigned count, const void *group,
                               uint64_t seq)
{
   pthread_mutex_lock(&ks_lock);
   for (unsigned i = 0; i < count; i++) {
      struct ks_obj *o = ks_get(handles[i]);
      if (o && o->state == KS_SUBMITTED && !o->external) {
         o->csf_group = group;
         o->csf_seq = seq;
      }
   }
   pthread_mutex_unlock(&ks_lock);
}

uint64_t
pan_kmod_kbase_sync_csf_seq(const uint32_t *handles, unsigned count, const void *group)
{
   uint64_t seq = 0;
   pthread_mutex_lock(&ks_lock);
   for (unsigned i = 0; i < count; i++) {
      const struct ks_obj *o = ks_get(handles[i]);
      if (o && o->state == KS_SUBMITTED && o->csf_group == group)
         seq = MAX2(seq, o->csf_seq);
   }
   pthread_mutex_unlock(&ks_lock);
   return seq;
}

unsigned
pan_kmod_kbase_sync_csf_split(uint32_t *handles, unsigned count, const void *group, uint64_t *seq)
{
   unsigned others = 0;
   *seq = 0;
   pthread_mutex_lock(&ks_lock);
   for (unsigned i = 0; i < count; i++) {
      const struct ks_obj *o = ks_get(handles[i]);
      if (o && o->state == KS_SIGNALED)
         continue;
      if (o && o->state == KS_SUBMITTED && o->csf_group == group)
         *seq = MAX2(*seq, o->csf_seq);
      else
         handles[others++] = handles[i];
   }
   pthread_mutex_unlock(&ks_lock);
   return others;
}

struct ks_sync_merge_data {
   char name[32];
   int32_t fd2;
   int32_t fence;
   uint32_t flags;
   uint32_t pad;
};
#define KS_SYNC_IOC_MERGE _IOWR('>', 3, struct ks_sync_merge_data)

struct ks_sync_fence_info {
   char obj_name[32];
   char driver_name[32];
   int32_t status;
   uint32_t flags;
   uint64_t timestamp_ns;
};
struct ks_sync_file_info {
   char name[32];
   int32_t status;
   uint32_t flags;
   uint32_t num_fences;
   uint32_t pad;
   uint64_t sync_fence_info;
};
#define KS_SYNC_IOC_FILE_INFO _IOWR('>', 4, struct ks_sync_file_info)

int
pan_kmod_kbase_sync_merged_fd(const uint32_t *handles, unsigned count)
{
   int fd = -1;
   pthread_mutex_lock(&ks_lock);
   for (unsigned i = 0; i < count; i++) {
      struct ks_obj *o = ks_get(handles[i]);
      if (o && o->state == KS_SIGNALED)
         continue;
      if (!o || o->state != KS_SUBMITTED || o->fd < 0) {
         if (fd >= 0)
            close(fd);
         fd = -2;
         break;
      }
      if (fd < 0) {
         fd = dup(o->fd);
      } else {
         struct ks_sync_merge_data m = {.name = "panvk", .fd2 = o->fd};
         const int r = ioctl(fd, KS_SYNC_IOC_MERGE, &m);
         close(fd);
         fd = r ? -2 : m.fence;
      }
      if (fd < 0) {
         fd = -2;
         break;
      }
   }
   pthread_mutex_unlock(&ks_lock);
   return fd;
}

int
pan_kmod_kbase_sync_merge(int fd1, int fd2)
{
   struct ks_sync_merge_data m = {.name = "panvk", .fd2 = fd2};
   return ioctl(fd1, KS_SYNC_IOC_MERGE, &m) ? -1 : m.fence;
}

static uint64_t
ks_now(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

void (*pan_kmod_kbase_wait_hook)(uint64_t from_ns, uint64_t to_ns, int ret);

uint64_t
pan_kmod_kbase_own_wait_ns(void)
{
   return __atomic_load_n(&kb_own_wait_ns, __ATOMIC_RELAXED);
}

/* Called with ks_lock held. WAIT_AVAILABLE is satisfied by a submitted object, everything else
 * waits for it to be signaled; WAIT_FOR_SUBMIT needs nothing extra, an unsubmitted object just
 * keeps the wait going. */
static int
ks_wait_locked(uint32_t *handles, unsigned n, int64_t timeout_nsec, unsigned flags,
               uint32_t *first_signaled)
{
   const bool all = flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
   const bool available = flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;
   const bool diag = debug_get_option_kbase_g2_diagnostics();
   const bool timed = ks_timed();
   const bool wait_poll = debug_get_option_kbase_wait_poll() & 1;
   uint64_t slept_from = 0;

   for (;;) {
      unsigned done = 0, first = UINT32_MAX;
      unsigned nr_external = 0;
      bool saw = false;
      uint64_t signal_ns = 0;
      struct pollfd own[8];
      unsigned nr_own = 0;
      for (unsigned i = 0; i < n; i++) {
         struct ks_obj *o = ks_get(handles[i]);
         if (!o)
            return -EINVAL;
         if (o->state == KS_SUBMITTED && o->external) {
            struct pollfd pfd = {.fd = o->fd, .events = POLLIN};
            if (o->fd < 0 || poll(&pfd, 1, 0) > 0) {
               ks_set_state(o, KS_SIGNALED, -1);
            } else {
               nr_external++;
               if (nr_own < ARRAY_SIZE(own))
                  own[nr_own++] = pfd;
            }
         } else if (wait_poll && !available && o->state == KS_SUBMITTED && o->fd >= 0) {
            /* The sync file of our own submission: signaled there means finished, whether
             * the event thread has got to it or not. Its completion finds the generation
             * changed and leaves the object alone. */
            struct pollfd pfd = {.fd = o->fd, .events = POLLIN};
            if (poll(&pfd, 1, 0) > 0) {
               ks_set_state(o, KS_SIGNALED, -1);
               if (timed)
                  o->signal_ns = ks_now();
               saw = true;
            } else if (nr_own < ARRAY_SIZE(own)) {
               own[nr_own++] = pfd;
            }
         }
         if (o->state == KS_SIGNALED || (available && o->state == KS_SUBMITTED)) {
            done++;
            first = MIN2(first, i);
            signal_ns = MAX2(signal_ns, o->signal_ns);
         }
      }
      if (saw) {
         pthread_cond_broadcast(&ks_cond);
         if (diag)
            __atomic_fetch_add(&kb_lat[PAN_KMOD_KBASE_LAT_POLLHITS], 1, __ATOMIC_RELAXED);
      }
      if (all ? done == n : done > 0) {
         if (first_signaled)
            *first_signaled = first == UINT32_MAX ? 0 : first;
         if (slept_from) {
            const uint64_t now = ks_now();
            if (signal_ns >= slept_from)
               __atomic_fetch_add(&kb_own_wait_ns, now - slept_from, __ATOMIC_RELAXED);
            if (!diag)
               return 0;
            kb_woke();
            kb_lat_add(PAN_KMOD_KBASE_LAT_WAITS, PAN_KMOD_KBASE_LAT_WAIT_NS, -1,
                       now - slept_from);
            if (signal_ns >= slept_from && now >= signal_ns)
               kb_lat_add(PAN_KMOD_KBASE_LAT_HOPS, PAN_KMOD_KBASE_LAT_HOP_NS,
                          PAN_KMOD_KBASE_LAT_HOP_MAX, now - signal_ns);
         }
         return 0;
      }
      if (timeout_nsec != INT64_MAX && (uint64_t)timeout_nsec <= ks_now())
         return -ETIME;
      if (timed && !slept_from)
         slept_from = ks_now();
      if (nr_own && (!nr_external || nr_own == n - done)) {
         /* Sleep on the sync files, without the lock. Whatever else can end the wait (a
          * signal from the application, a reset) is picked up within two milliseconds. With
          * imported ones, only when nothing but sync files is left to wait for: those signal
          * without telling anyone, and every process a frame passes through waits for one. */
         int ms = 2;
         if (timeout_nsec != INT64_MAX) {
            const uint64_t now = ks_now();
            const uint64_t left = (uint64_t)timeout_nsec > now ? (uint64_t)timeout_nsec - now : 0;
            ms = MIN2((left + 999999ull) / 1000000ull, 2);
         }
         for (unsigned i = 0; i < nr_own; i++)
            own[i].fd = dup(own[i].fd);
         pthread_mutex_unlock(&ks_lock);
         poll(own, nr_own, ms);
         for (unsigned i = 0; i < nr_own; i++) {
            if (own[i].fd >= 0)
               close(own[i].fd);
         }
         pthread_mutex_lock(&ks_lock);
         continue;
      }
      if (nr_external) {
         /* An imported sync file signals without telling anyone: look again in a millisecond. */
         const uint64_t next = MIN2((uint64_t)timeout_nsec, ks_now() + 1000000ull);
         const struct timespec ts = {.tv_sec = next / 1000000000ull, .tv_nsec = next % 1000000000ull};
         pthread_cond_timedwait(&ks_cond, &ks_lock, &ts);
      } else if (timeout_nsec == INT64_MAX) {
         pthread_cond_wait(&ks_cond, &ks_lock);
      } else {
         const struct timespec ts = {.tv_sec = timeout_nsec / 1000000000ll,
                                     .tv_nsec = timeout_nsec % 1000000000ll};
         pthread_cond_timedwait(&ks_cond, &ks_lock, &ts);
      }
   }
}

static int
ks_wait(struct util_sync_provider *p, uint32_t *handles, unsigned n, int64_t timeout_nsec,
        unsigned flags, uint32_t *first_signaled)
{
   const uint64_t from = pan_kmod_kbase_wait_hook ? ks_now() : 0;
   pthread_mutex_lock(&ks_lock);
   const int ret = ks_wait_locked(handles, n, timeout_nsec, flags, first_signaled);
   pthread_mutex_unlock(&ks_lock);
   if (from) {
      const uint64_t to = ks_now();
      if (to - from > 50000)
         pan_kmod_kbase_wait_hook(from, to, ret);
   }
   return ks_ret(ret);
}

/* Binary objects only (panvk drops the timeline feature before v10), but the runtime takes this
 * path for every VK_SYNC_WAIT_PENDING wait because only it carries WAIT_AVAILABLE. */
static int
ks_timeline_wait(struct util_sync_provider *p, uint32_t *handles, uint64_t *points,
                 unsigned n, int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
   return ks_wait(p, handles, n, timeout_nsec, flags, first_signaled);
}

static int
ks_query(struct util_sync_provider *p, uint32_t *handles, uint64_t *points, uint32_t count,
         uint32_t flags)
{
   return ks_ret(-ENOSYS);
}

static int
ks_transfer(struct util_sync_provider *p, uint32_t dst, uint64_t dst_point, uint32_t src,
            uint64_t src_point, uint32_t flags)
{
   pthread_mutex_lock(&ks_lock);
   struct ks_obj *d = ks_get(dst), *s = ks_get(src);
   if (d && s && d != s) {
      ks_set_state(d, s->state, s->fd >= 0 ? dup(s->fd) : -1);
      d->external = s->external;
      pthread_cond_broadcast(&ks_cond);
   }
   pthread_mutex_unlock(&ks_lock);
   return ks_ret(d && s ? 0 : -EINVAL);
}

static int
ks_export_sync_file(struct util_sync_provider *p, uint32_t handle, int *out_fd)
{
   const uint64_t deadline = ks_now() + 10ull * 1000000000ull;
   pthread_mutex_lock(&ks_lock);
   /* Wait for the signal operation to be submitted (normally it is already). */
   int ret = ks_wait_locked(&handle, 1, deadline, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, NULL);
   struct ks_obj *o = ret ? NULL : ks_get(handle);
   if (o && o->state == KS_SUBMITTED) {
      if (o->fd >= 0) {
         /* The GPU is still at it: hand out the fence-trigger sync file. */
         *out_fd = dup(o->fd);
         pthread_mutex_unlock(&ks_lock);
         return *out_fd >= 0 ? 0 : ks_ret(-errno);
      }
      /* Submitted without a sync file: all that is left is to wait for the GPU. */
      ret = ks_wait_locked(&handle, 1, deadline, 0, NULL);
   }
   pthread_mutex_unlock(&ks_lock);
   if (ret) {
      mesa_loge("kbase: sync file export of an object never signaled (%d)", ret);
      return ks_ret(ret);
   }
   *out_fd = -1;
   return 0;
}

/* Not a CPU wait: the object stays pending on a copy of the sync file, and a wait on it polls
 * that. Waiting here held vkAcquireNextImageKHR until the compositor released the buffer, and a
 * present (vkQueueSignalReleaseImageANDROID imports the frame's own fence) until the GPU had
 * finished the frame. A submission waiting on such an object still waits on the CPU, but by then
 * the compositor has normally long released the buffer. */
static int
ks_import_sync_file(struct util_sync_provider *p, uint32_t handle, int fd)
{
   struct pollfd pfd = {.fd = fd, .events = POLLIN};
   if (fd < 0 || poll(&pfd, 1, 0) > 0)
      return ks_signal(p, &handle, 1);
   const int copy = dup(fd);
   if (copy < 0)
      return ks_ret(-errno);
   pthread_mutex_lock(&ks_lock);
   struct ks_obj *o = ks_get(handle);
   if (o) {
      ks_set_state(o, KS_SUBMITTED, copy);
      o->external = true;
      pthread_cond_broadcast(&ks_cond);
   } else {
      close(copy);
   }
   pthread_mutex_unlock(&ks_lock);
   return ks_ret(o ? 0 : -EINVAL);
}

static int
ks_no_fd(struct util_sync_provider *p, uint32_t handle, int *out_fd)
{
   return ks_ret(-ENOSYS);
}

static int
ks_no_handle(struct util_sync_provider *p, int fd, uint32_t *handle)
{
   return ks_ret(-ENOSYS);
}

static void
ks_finalize(struct util_sync_provider *p)
{
   free(p);
}

static struct util_sync_provider *
ks_clone(struct util_sync_provider *p)
{
   return pan_kmod_kbase_sync_provider();
}

struct util_sync_provider *
pan_kmod_kbase_sync_provider(void)
{
   pthread_once(&ks_once, ks_init);

   struct util_sync_provider *p = calloc(1, sizeof(*p));
   if (!p)
      return NULL;

   *p = (struct util_sync_provider){
      .create = ks_create,
      .destroy = ks_destroy,
      .handle_to_fd = ks_no_fd,
      .fd_to_handle = ks_no_handle,
      .import_sync_file = ks_import_sync_file,
      .export_sync_file = ks_export_sync_file,
      .wait = ks_wait,
      .timeline_wait = ks_timeline_wait,
      .query = ks_query,
      .reset = ks_reset,
      .signal = ks_signal,
      .transfer = ks_transfer,
      .finalize = ks_finalize,
      .clone = ks_clone,
   };
   return p;
}

/* ---- job submission -------------------------------------------------------------------------
 *
 * THE TRAP THAT MAKES THIS SECTION NECESSARY. This kernel returns SUCCESS for DRM ioctls it
 * does not implement. Measured, on our own driver, with the spy attached:
 *
 *    [IOCTL] fd=7 NON-KBASE type=0x64 nr=64  size=48 -> 0     DRM_IOCTL_PANFROST_SUBMIT
 *    [IOCTL] fd=7 NON-KBASE type=0x64 nr=191 size=8  -> 0     DRM_IOCTL_SYNCOBJ_CREATE
 *    [IOCTL] fd=7 NON-KBASE type=0x64 nr=195 size=40 -> 0     DRM_IOCTL_SYNCOBJ_WAIT
 *
 * So the unported JM path did not fail -- it reported success, every syncobj wait returned
 * immediately, and vkQueueSubmit and vkQueueWaitIdle both said rc=0 over a GPU that had been
 * asked for nothing at all. The only reason it was not mistaken for a working driver is that
 * the readback was verified. Nothing here may rely on an ioctl return alone.
 *
 * WHAT SUBMISSION LOOKS LIKE, read off the vendor rendering a triangle (probe/mali/glprobe2.c):
 * one JOB_SUBMIT carrying an array of 64-byte atoms, and completion reported by READING the
 * device fd -- 24-byte records, not a fence. The atom layout below is pinned by an unusually
 * strong check: the two udata words we put in an atom came back BYTE-IDENTICAL in that atom's
 * completion event, which fixes both structures at once against the same evidence.
 */

struct kbase_ioctl_job_submit {
   uint64_t addr;
   uint32_t nr_atoms;
   uint32_t stride;
};

struct kbase_jd_dependency {
   uint8_t atom_id;
   uint8_t dependency_type;
};

/* The atom, as the code below fills it: base_jd_atom_v2's fields. What goes to the kernel is 64
 * bytes either way, laid out as kbase_kmod_dev::atom_layout says (kbase_pack_atoms). */
struct kbase_jd_atom {
   uint64_t jc;
   uint64_t udata[2];
   uint64_t extres_list;
   uint16_t nr_extres;
   uint8_t jit_id[2];
   struct kbase_jd_dependency pre_dep[2];
   uint8_t atom_number;
   int8_t prio;
   uint8_t device_nr;
   uint8_t jobslot;
   uint32_t core_req;
};
static_assert(sizeof(struct kbase_jd_atom) == 48, "base_jd_atom_v2 up to renderpass_id");

/* kbase picks the atom layout by the stride alone, and 64 bytes means two different things:
 *  - ARM's kbase: base_jd_atom, a u64 seq_nr and then the v2 fields, renderpass_id, padding[7].
 *    The vendor driver sends this on the Exynos 9820 (captured).
 *  - MediaTek's kbase with CONFIG_MALI_MTK_GPU_BM_JM: base_jd_atom_v2 grows a u32 frame_nr at
 *    the end, which makes IT 64 bytes, so a 64-byte atom is read as v2 with no seq_nr. A
 *    seq_nr-first atom was then read 8 bytes off (Galaxy Tab A11, Helio G99): the event echoed
 *    the jc as udata[0], every atom number read as 0, and the second atom of a submit waited
 *    forever in JOB_SUBMIT for "atom 0" to be free. 48 (the old v2 layout) is refused there.
 * Which one a kernel uses is measured once per context (kbase_probe_atom_layout). */
enum kbase_atom_layout {
   KBASE_ATOM_SEQ_NR_FIRST = 0,
   KBASE_ATOM_V2_FRAME_NR,
};
#define KBASE_ATOM_STRIDE 64

static void
kbase_pack_atoms(enum kbase_atom_layout layout, const struct kbase_jd_atom *in, unsigned n,
                 uint8_t *out)
{
   memset(out, 0, (size_t)n * KBASE_ATOM_STRIDE);
   for (unsigned i = 0; i < n; i++) {
      /* seq_nr stays 0: the kernel only uses it for its own tracing. */
      uint8_t *dst = out + (size_t)i * KBASE_ATOM_STRIDE;
      memcpy(layout == KBASE_ATOM_SEQ_NR_FIRST ? dst + 8 : dst, &in[i], sizeof(in[i]));
   }
}



/* 24 bytes, and the read that returned two of them for a two-atom frame returned exactly 48. */
struct kbase_jd_event {
   uint32_t event_code;
   uint8_t atom_number;
   uint8_t padding[3];
   uint64_t udata[2];
};
static_assert(sizeof(struct kbase_jd_event) == 24, "two events came back as 48 bytes");

#define KBASE_IOCTL_JOB_SUBMIT _IOW(KBASE_IOCTL_TYPE, 2, struct kbase_ioctl_job_submit)

/* The only event code seen, on every atom that completed correctly. Anything else is reported
 * rather than interpreted: a table of fault codes we have not observed would be a guess, and the
 * number itself is what a reader needs. */
#define KBASE_JD_EVENT_DONE 1

bool
pan_kmod_dev_is_kbase(const struct pan_kmod_dev *dev)
{
   return dev->ops == &kbase_kmod_ops;
}

/* ---- asynchronous submission ------------------------------------------------------------
 *
 * Submitting used to mean waiting: the caller read the device fd until every atom it had sent
 * reported. So the app's thread sat idle while the GPU drew each frame, and the next frame's
 * recording could only start after it -- measured in Minecraft on the S10e, about 13 ms of CPU
 * and 30 ms of GPU per frame, one after the other.
 *
 * Now one thread per device reads the events, and a submission returns once the kernel has its
 * atoms. Atom numbers (1..255, unique among the atoms in flight) come from one allocator. Each
 * submission runs after everything submitted before it: its first atom waits (ORDER, so a fault
 * does not spread) on the newest atom still in flight. When a completion callback is given, it
 * runs on the event thread once every atom of the submission has reported, before
 * pan_kmod_kbase_wait_seq sees it complete.
 *
 * A fence-trigger soft atom (BASE_JD_REQ_SOFT_FENCE_TRIGGER, mali_kbase_softjobs.c) waiting on
 * the submission's last atom gives a sync file at submit time that signals with the work. The
 * kernel runs soft atoms from a worker, measurably later than the GPU atom they wait on, so the
 * fence atom is kept out of everything else: the submission completes, and the next one starts,
 * on its last GPU atom. It is tracked on its own, only to free its number. */

#define KBASE_JD_DEP_ORDER              2u
#define KBASE_JD_REQ_SOFT_FENCE_TRIGGER 0x202u /* BASE_JD_REQ_SOFT_JOB | 0x2 */
#define KBASE_ATOM_TAG                  0x50414e564bull /* "PANVK", comes back in the event */
#define KBASE_ATOM_PROBE_TAG            0x45424f5250ull /* "PROBE" */

/* Which 64-byte atom layout this kernel reads (see enum kbase_atom_layout): one dependency-only
 * atom (no job chain, nothing reaches the GPU) is submitted seq_nr-first, and the completion
 * event says how it was read. udata comes back verbatim from wherever the kernel took it: in
 * place if the layout matched, shifted by the 8 bytes of seq_nr if the kernel read it as v2
 * (udata[0] is then the jc, 0, and udata[1] the tag). Runs before the event thread exists. */
static enum kbase_atom_layout
kbase_probe_atom_layout(int fd)
{
   struct kbase_jd_atom a = {
      .udata = {KBASE_ATOM_PROBE_TAG, 0},
      .atom_number = 1,
      /* core_req 0: BASE_JD_REQ_DEP, an atom that only orders others. */
   };
   uint8_t packed[KBASE_ATOM_STRIDE];
   kbase_pack_atoms(KBASE_ATOM_SEQ_NR_FIRST, &a, 1, packed);
   struct kbase_ioctl_job_submit req = {
      .addr = (uintptr_t)packed, .nr_atoms = 1, .stride = KBASE_ATOM_STRIDE};
   if (pan_kmod_ioctl(fd, KBASE_IOCTL_JOB_SUBMIT, &req)) {
      mesa_logw("kbase: atom layout probe refused (err=%d), assuming seq_nr first", errno);
      return KBASE_ATOM_SEQ_NR_FIRST;
   }

   for (unsigned tries = 0; tries < 20; tries++) {
      struct pollfd pfd = {.fd = fd, .events = POLLIN};
      if (poll(&pfd, 1, 50) <= 0)
         continue;
      struct kbase_jd_event ev[4];
      const ssize_t n = read(fd, ev, sizeof(ev));
      for (ssize_t i = 0; n > 0 && i < n / (ssize_t)sizeof(ev[0]); i++) {
         if (ev[i].udata[0] == KBASE_ATOM_PROBE_TAG)
            return KBASE_ATOM_SEQ_NR_FIRST;
         if (ev[i].udata[1] == KBASE_ATOM_PROBE_TAG)
            return KBASE_ATOM_V2_FRAME_NR;
      }
   }
   mesa_logw("kbase: no event for the atom layout probe, assuming seq_nr first");
   return KBASE_ATOM_SEQ_NR_FIRST;
}

static int
kbase_probe_atom_layout_fd(int fd)
{
   return kbase_probe_atom_layout(fd);
}


struct kbase_sub {
   uint64_t seq;
   unsigned pending;
   bool ok;
   pan_kmod_kbase_done_cb done;
   void *data;
};

static struct kbase_queue *
kbase_queue(struct pan_kmod_dev *dev)
{
   return &container_of(dev, struct kbase_kmod_dev, base)->queue;
}

static void *
kbase_event_thread(void *arg)
{
   struct kbase_kmod_dev *kdev = arg;
   struct kbase_queue *q = &kdev->queue;

   for (;;) {
      pthread_mutex_lock(&q->lock);
      const bool stop = q->stop && !q->in_flight;
      pthread_mutex_unlock(&q->lock);
      if (stop)
         break;

      struct pollfd pfd = {.fd = kdev->base.fd, .events = POLLIN};
      if (poll(&pfd, 1, 100) <= 0)
         continue;

      struct kbase_jd_event ev[16];
      const ssize_t n = read(kdev->base.fd, ev, sizeof(ev));
      if (n <= 0 || n % sizeof(struct kbase_jd_event)) {
         if (n < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
         mesa_loge("kbase: event read returned %zd, which is not a whole number of records", n);
         continue;
      }

      struct kbase_sub *finished[16];
      unsigned nr_finished = 0;

      pthread_mutex_lock(&q->lock);
      for (unsigned i = 0; i < n / sizeof(struct kbase_jd_event); i++) {
         if (ev[i].udata[0] != KBASE_ATOM_TAG)
            continue; /* not one of ours */
         const uint8_t an = ev[i].atom_number;
         struct kbase_sub *sub = q->owner[an];
         if (!sub) {
            mesa_loge("kbase: event for atom %u, which is not in flight", an);
            continue;
         }
         q->owner[an] = NULL;
         q->free_atoms++;
         if (q->last_atom == an)
            q->last_atom = 0;
         if (ev[i].event_code != KBASE_JD_EVENT_DONE) {
            if (q->is_fence[an] && !sub->done) {
               if (!q->fence_warned) {
                  mesa_loge("kbase: fence-trigger atom finished with event code %u; presents "
                            "will wait for the GPU", ev[i].event_code);
                  q->fence_warned = true;
               }
            } else {
               mesa_loge("kbase: atom %u finished with event code %u, not DONE", an,
                         ev[i].event_code);
               sub->ok = false;
            }
         }
         q->is_fence[an] = false;
         if (--sub->pending == 0)
            finished[nr_finished++] = sub;
      }
      pthread_cond_broadcast(&q->cond);
      pthread_mutex_unlock(&q->lock);

      for (unsigned i = 0; i < nr_finished; i++) {
         struct kbase_sub *sub = finished[i];
         if (sub->done)
            sub->done(sub->data, sub->ok);
         pthread_mutex_lock(&q->lock);
         /* seq 0: a fence atom of its own, not a submission. */
         for (unsigned k = 0; sub->seq && k < q->nr_open_seq; k++) {
            if (q->open_seq[k] == sub->seq) {
               q->open_seq[k] = q->open_seq[--q->nr_open_seq];
               break;
            }
         }
         q->in_flight--;
         pthread_cond_broadcast(&q->cond);
         pthread_mutex_unlock(&q->lock);
         free(sub);
      }
   }
   return NULL;
}

static void
kbase_queue_init(struct kbase_queue *q)
{
   pthread_mutex_init(&q->lock, NULL);
   /* CLOCK_MONOTONIC, for pan_kmod_kbase_wait_seq_timeout. */
   pthread_condattr_t attr;
   pthread_condattr_init(&attr);
   pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
   pthread_cond_init(&q->cond, &attr);
   pthread_condattr_destroy(&attr);
   q->free_atoms = 255;
   q->next_seq = 1;
}

static void
kbase_queue_finish(struct kbase_kmod_dev *kdev)
{
   struct kbase_queue *q = &kdev->queue;

   pthread_mutex_lock(&q->lock);
   q->stop = true;
   const bool started = q->thread_started;
   pthread_mutex_unlock(&q->lock);
   if (started)
      pthread_join(q->thread, NULL);
   pthread_cond_destroy(&q->cond);
   pthread_mutex_destroy(&q->lock);
}

uint64_t
pan_kmod_kbase_submit_async(struct pan_kmod_dev *dev, const struct pan_kmod_kbase_atom *atoms,
                            unsigned nr_atoms, int *fence_fd, pan_kmod_kbase_done_cb done,
                            void *data)
{
   struct kbase_kmod_dev *kdev = container_of(dev, struct kbase_kmod_dev, base);
   struct kbase_queue *q = &kdev->queue;

   if (fence_fd)
      *fence_fd = -1;

   if (nr_atoms > PAN_KMOD_KBASE_MAX_ATOMS) {
      mesa_loge("kbase: %u atoms in one submit is more than this path handles", nr_atoms);
      return 0;
   }

   pthread_mutex_lock(&q->lock);

   if (!q->thread_started) {
      if (pthread_create(&q->thread, NULL, kbase_event_thread, kdev)) {
         pthread_mutex_unlock(&q->lock);
         mesa_loge("kbase: could not start the event thread");
         return 0;
      }
      q->thread_started = true;
   }

   const uint64_t seq = q->next_seq++;
   const bool fence = fence_fd && (nr_atoms || q->last_atom);
   const unsigned need = nr_atoms + fence;

   if (!need) {
      /* Nothing to run and nothing on the GPU: complete once earlier submissions have run their
       * callbacks, so completion stays in order. */
      while (q->nr_open_seq)
         pthread_cond_wait(&q->cond, &q->lock);
      pthread_mutex_unlock(&q->lock);
      if (done)
         done(data, true);
      return seq;
   }

   while (q->free_atoms < need)
      pthread_cond_wait(&q->cond, &q->lock);


   /* With GPU atoms, the fence atom gets a record of its own (seq 0, no callback); a fence
    * alone is the submission and completes with it. */
   const bool split = fence && nr_atoms;
   struct kbase_sub *sub = calloc(1, sizeof(*sub));
   struct kbase_sub *fsub = split ? calloc(1, sizeof(*fsub)) : NULL;
   if (!sub || (split && !fsub)) {
      free(sub);
      free(fsub);
      pthread_mutex_unlock(&q->lock);
      return 0;
   }
   *sub = (struct kbase_sub){.seq = seq, .pending = split ? nr_atoms : need, .ok = true,
                             .done = done, .data = data};
   if (split)
      *fsub = (struct kbase_sub){.pending = 1, .ok = true};

   uint8_t real[PAN_KMOD_KBASE_MAX_ATOMS + 1];
   uint8_t rel_to_real[256] = {0};
   unsigned next = 1;
   for (unsigned i = 0; i < need; i++) {
      while (q->owner[next])
         next++;
      assert(next <= 255);
      real[i] = next;
      q->owner[next] = split && i == nr_atoms ? fsub : sub;
      q->is_fence[next] = fence && i == nr_atoms;
      next++;
   }
   for (unsigned i = 0; i < nr_atoms; i++)
      rel_to_real[atoms[i].atom_number] = real[i];

   struct kbase_jd_atom jd[PAN_KMOD_KBASE_MAX_ATOMS + 1];
   memset(jd, 0, need * sizeof(jd[0]));
   for (unsigned i = 0; i < nr_atoms; i++) {
      assert(atoms[i].atom_number != 0);
      jd[i].jc = atoms[i].jc;
      jd[i].core_req = atoms[i].core_req;
      jd[i].atom_number = real[i];
      /* udata is opaque to the kernel and comes back verbatim in the completion event: the tag
       * tells our events from anyone else's on the context. */
      jd[i].udata[0] = KBASE_ATOM_TAG;
      jd[i].udata[1] = seq;
      if (atoms[i].dep_atom) {
         jd[i].pre_dep[0].atom_id = rel_to_real[atoms[i].dep_atom];
         jd[i].pre_dep[0].dependency_type = KBASE_JD_DEP_DATA;
      } else if (q->last_atom) {
         jd[i].pre_dep[0].atom_id = q->last_atom;
         jd[i].pre_dep[0].dependency_type = KBASE_JD_DEP_ORDER;
      }
   }

   /* The kernel reads the struct at submit time and writes the sync file's fd back into it. */
   struct {
      int fd;
      int stream_fd;
   } base_fence = {-1, -1};
   if (fence) {
      struct kbase_jd_atom *f = &jd[nr_atoms];
      f->jc = (uintptr_t)&base_fence;
      f->core_req = KBASE_JD_REQ_SOFT_FENCE_TRIGGER;
      f->atom_number = real[nr_atoms];
      f->udata[0] = KBASE_ATOM_TAG;
      f->udata[1] = seq;
      f->pre_dep[0].atom_id = nr_atoms ? real[nr_atoms - 1] : q->last_atom;
      f->pre_dep[0].dependency_type = KBASE_JD_DEP_ORDER;
   }

   uint8_t packed[(PAN_KMOD_KBASE_MAX_ATOMS + 1) * KBASE_ATOM_STRIDE];
   kbase_pack_atoms(kdev->atom_layout, jd, need, packed);
   struct kbase_ioctl_job_submit req = {
      .addr = (uintptr_t)packed,
      .nr_atoms = need,
      .stride = KBASE_ATOM_STRIDE,
   };

   if (pan_kmod_ioctl(dev->fd, KBASE_IOCTL_JOB_SUBMIT, &req)) {
      mesa_loge("kbase: JOB_SUBMIT of %u atoms failed (err=%d)", need, errno);
      for (unsigned i = 0; i < need; i++) {
         q->owner[real[i]] = NULL;
         q->is_fence[real[i]] = false;
      }
      pthread_mutex_unlock(&q->lock);
      free(sub);
      free(fsub);
      return 0;
   }

   q->free_atoms -= need;
   /* What the next submission waits on: the last GPU atom, not a fence atom. */
   /* A fence alone leaves it on the GPU atom the fence waits for. */
   if (nr_atoms)
      q->last_atom = real[nr_atoms - 1];
   q->in_flight += split ? 2 : 1;
   q->open_seq[q->nr_open_seq++] = seq;
   pthread_mutex_unlock(&q->lock);

   if (fence_fd)
      *fence_fd = base_fence.fd;
   return seq;
}

void
pan_kmod_kbase_wait_seq(struct pan_kmod_dev *dev, uint64_t seq)
{
   struct kbase_queue *q = kbase_queue(dev);

   pthread_mutex_lock(&q->lock);
   if (!seq)
      seq = q->next_seq - 1;
   for (;;) {
      bool open = false;
      for (unsigned k = 0; k < q->nr_open_seq && !open; k++)
         open = q->open_seq[k] <= seq;
      if (!open)
         break;
      pthread_cond_wait(&q->cond, &q->lock);
   }
   pthread_mutex_unlock(&q->lock);
}

bool
pan_kmod_kbase_wait_seq_timeout(struct pan_kmod_dev *dev, uint64_t seq, int64_t abs_timeout_ns)
{
   struct kbase_queue *q = kbase_queue(dev);

   if (!seq)
      return true;

   bool done = false;
   pthread_mutex_lock(&q->lock);
   for (;;) {
      bool open = false;
      for (unsigned k = 0; k < q->nr_open_seq && !open; k++)
         open = q->open_seq[k] <= seq;
      if (!open) {
         done = true;
         break;
      }
      if (abs_timeout_ns == INT64_MAX) {
         pthread_cond_wait(&q->cond, &q->lock);
         continue;
      }
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      const int64_t now_ns = (int64_t)now.tv_sec * 1000000000ll + now.tv_nsec;
      if (now_ns >= abs_timeout_ns)
         break;
      const struct timespec until = {.tv_sec = abs_timeout_ns / 1000000000ll,
                                     .tv_nsec = abs_timeout_ns % 1000000000ll};
      pthread_cond_timedwait(&q->cond, &q->lock, &until);
   }
   pthread_mutex_unlock(&q->lock);
   return done;
}

static void
kbase_blocking_done(void *data, bool ok)
{
   *(bool *)data = ok;
}

bool
pan_kmod_kbase_submit(struct pan_kmod_dev *dev, const struct pan_kmod_kbase_atom *atoms,
                      unsigned nr_atoms)
{
   bool ok = true;
   const uint64_t seq =
      pan_kmod_kbase_submit_async(dev, atoms, nr_atoms, NULL, kbase_blocking_done, &ok);
   if (!seq)
      return false;
   pan_kmod_kbase_wait_seq(dev, seq);
   return ok;
}

#define BASE_MEM_PROT_GPU_RD (1ull << 2)
#define BASE_MEM_PROT_GPU_WR (1ull << 3)
#define BASE_MEM_PROT_CPU_RD (1ull << 0)

/* ---- repeated mappings -------------------------------------------------------------------------
 *
 * PanVK's CSF descriptor ring is one BO mapped twice back to back, so an allocation that runs
 * off the end continues at the start. kbase picks every VA itself, but MEM_ALIAS builds one new
 * region out of pieces of existing native allocations: count entries of the same BO, a stride
 * of the BO's size apart, is exactly that layout. On a 64-bit context the alias is SAME_VA, so
 * its cookie is mapped like any allocation, and the mapping's address is the GPU VA. The caller
 * wants it aligned (the ring is addressed with 32-bit wraparound), and kbase picks the address
 * itself (MAP_FIXED and hints are refused), but it aligns any SAME_VA mapping of 2 MB or more to
 * 2 MB. So the BO is repeated until the alias is at least 2 MB: the extra repeats are never
 * addressed, and an aligned 2 MB range never crosses a 4 GB boundary. */

union kbase_ioctl_mem_alias {
   struct {
      uint64_t flags;
      uint64_t stride;
      uint64_t nents;
      uint64_t aliasing_info;
   } in;
   struct {
      uint64_t flags;
      uint64_t gpu_va;
      uint64_t va_pages;
   } out;
};
#define KBASE_IOCTL_MEM_ALIAS _IOWR(KBASE_IOCTL_TYPE, 21, union kbase_ioctl_mem_alias)
#define KBASE_SAME_VA_LARGE_ALIGN (2ull * 1024 * 1024)

struct kbase_mem_aliasing_info {
   uint64_t handle; /* the aliased region's GPU VA */
   uint64_t offset; /* pages */
   uint64_t length; /* pages */
};

static unsigned
kbase_repeat_count(uint64_t bo_size, unsigned count)
{
   return MAX2(count, DIV_ROUND_UP(KBASE_SAME_VA_LARGE_ALIGN, bo_size));
}

uint64_t
pan_kmod_kbase_bo_map_repeated(struct pan_kmod_bo *bo, unsigned count, uint64_t align)
{
   struct kbase_kmod_bo *kbo = container_of(bo, struct kbase_kmod_bo, base);
   const uint64_t pages = bo->size / 4096;
   const unsigned n = kbase_repeat_count(bo->size, count);
   struct kbase_mem_aliasing_info ai[8];

   if (n > ARRAY_SIZE(ai) || kbo->exec || align > KBASE_SAME_VA_LARGE_ALIGN)
      return 0;
   for (unsigned i = 0; i < n; i++)
      ai[i] = (struct kbase_mem_aliasing_info){.handle = kbo->gpu_va, .length = pages};

   /* COHERENT_LOCAL as the aliased BO has it: kbase refuses an alias whose coherency differs
    * from what it aliases. */
   union kbase_ioctl_mem_alias req = {
      .in = {
         .flags = BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_PROT_CPU_RD |
                  BASE_MEM_COHERENT_LOCAL,
         .stride = pages,
         .nents = n,
         .aliasing_info = (uint64_t)(uintptr_t)ai,
      },
   };
   if (pan_kmod_ioctl(bo->dev->fd, KBASE_IOCTL_MEM_ALIAS, &req)) {
      mesa_loge("kbase: MEM_ALIAS of %u x %" PRIu64 " pages failed (err=%d)", n, pages, errno);
      return 0;
   }

   const uint64_t size = pages * n * 4096;
   void *p = mmap(NULL, size, PROT_READ, MAP_SHARED, bo->dev->fd, (off_t)req.out.gpu_va);
   if (p == MAP_FAILED) {
      mesa_loge("kbase: mapping the alias cookie 0x%" PRIx64 " failed (err=%d)",
                (uint64_t)req.out.gpu_va, errno);
      return 0;
   }
   if ((uintptr_t)p & (align - 1)) {
      mesa_loge("kbase: the alias landed at %p, not aligned to 0x%" PRIx64, p, align);
      munmap(p, size);
      return 0;
   }
   return (uint64_t)(uintptr_t)p;
}

void
pan_kmod_kbase_unmap_repeated(struct pan_kmod_bo *bo, uint64_t va, unsigned count)
{
   /* As for any SAME_VA region, dropping the mapping frees the alias. */
   munmap((void *)(uintptr_t)va, bo->size * kbase_repeat_count(bo->size, count));
}

/* ---- CSF -------------------------------------------------------------------------------------
 *
 * Valhall 2nd gen and later have no job manager: work is a command stream that the GPU's
 * firmware runs from a ring buffer. kbase (UAPI 1.x, r44p1 on the Dimensity 9300) exposes that
 * as queue GROUPS of up to eight queues, each queue a ring in our own memory plus two pages the
 * firmware and we share (CS_INSERT/CS_EXTRACT_INIT in, CS_EXTRACT/CS_ACTIVE out), and a KICK
 * ioctl that has the kernel scheduler put the group on a slot. Everything panthor's kernel does
 * between a GROUP_SUBMIT and the ring is done here instead, measured first with
 * probe/mali/csfhello.c and probe/mali/csfring.c:
 *
 *   per call:  MOVE32 flush_id (LATEST_FLUSH read at submission, 0 with PANVK_KBASE_FLUSH_ID=0);
 *              FLUSH_CACHE2 clean+invalidate; MOVE48/MOVE32 stream; WAIT; CALL
 *   at the end of a submission, on every queue in it:
 *              FLUSH_CACHE2 clean; WAIT all; SYNC_ADD64 (system scope) on the queue's seqno;
 *              ERROR_BARRIER
 *
 * The clean before the signal is not optional: without it the seqno (in uncached CSF_EVENT
 * memory) is visible before what the stream wrote, which csfring measured as a round whose
 * signal arrived with the previous round's data. The ring code uses the last four CS registers,
 * which are the ones a CS builder leaves to the kernel (unpreserved_cs_reg_count).
 *
 * Completion: the firmware raises an event per sync update and kbase turns it into POLLIN on
 * the context's fd (one per round in csfring), so one thread per device polls, drains the
 * notifications (a GPU_QUEUE_GROUP_ERROR marks its group faulted) and completes, in order, the
 * submissions whose queues have all reached their seqno targets. */

struct kbase_ioctl_cs_get_glb_iface {
   union {
      struct {
         uint32_t max_group_num;
         uint32_t max_total_stream_num;
         uint64_t groups_ptr;
         uint64_t streams_ptr;
      } in;
      struct {
         uint32_t glb_version;
         uint32_t features;
         uint32_t group_num;
         uint32_t prfcnt_size;
         uint32_t total_stream_num;
         uint32_t instr_features;
      } out;
   };
};

struct kbase_cs_group_control {
   uint32_t features, stream_num, suspend_size, padding;
};

struct kbase_cs_stream_control {
   uint32_t features, padding;
};

union kbase_ioctl_cs_queue_group_create {
   struct {
      uint64_t tiler_mask;
      uint64_t fragment_mask;
      uint64_t compute_mask;
      uint8_t cs_min;
      uint8_t priority;
      uint8_t tiler_max;
      uint8_t fragment_max;
      uint8_t compute_max;
      uint8_t csi_handlers;
      uint16_t reserved;
      uint64_t dvs_buf;
      uint64_t neural_mask;
      uint8_t comp_pri_threshold;
      uint8_t comp_pri_ratio;
      uint8_t padding[62];
   } in;
   struct {
      uint8_t group_handle;
      uint8_t padding[3];
      uint32_t group_uid;
   } out;
};

/* The layout of UAPI 1.18, which later kernels keep under the same number. The one above is not the
 * same everywhere: the XRing O1's kernel has a field more in the middle, 120 bytes in all, and
 * answers ENOTTY to 112. */
union kbase_ioctl_cs_queue_group_create_1_18 {
   struct {
      uint64_t tiler_mask;
      uint64_t fragment_mask;
      uint64_t compute_mask;
      uint8_t cs_min;
      uint8_t priority;
      uint8_t tiler_max;
      uint8_t fragment_max;
      uint8_t compute_max;
      uint8_t csi_handlers;
      uint8_t padding[2];
      uint64_t dvs_buf;
   } in;
   struct {
      uint8_t group_handle;
      uint8_t padding[3];
      uint32_t group_uid;
   } out;
};

static_assert(sizeof(union kbase_ioctl_cs_queue_group_create_1_18) == 40,
              "kbase_ioctl_cs_queue_group_create_1_18");
static_assert(sizeof(union kbase_ioctl_cs_queue_group_create) == 112,
              "kbase_ioctl_cs_queue_group_create");
static_assert(offsetof(union kbase_ioctl_cs_queue_group_create,
                       in.comp_pri_threshold) == 48, "comp_pri_threshold");
static_assert(offsetof(union kbase_ioctl_cs_queue_group_create,
                       in.comp_pri_ratio) == 49, "comp_pri_ratio");

struct kbase_ioctl_cs_queue_group_term {
   uint8_t group_handle;
   uint8_t padding[7];
};

struct kbase_ioctl_cs_queue_register {
   uint64_t buffer_gpu_addr;
   uint32_t buffer_size;
   uint8_t priority;
   uint8_t padding[3];
};

union kbase_ioctl_cs_queue_bind {
   struct {
      uint64_t buffer_gpu_addr;
      uint8_t group_handle;
      uint8_t csi_index;
      uint8_t padding[6];
   } in;
   struct {
      uint64_t mmap_handle;
   } out;
};

struct kbase_ioctl_cs_queue_addr {
   uint64_t buffer_gpu_addr;
};

union kbase_ioctl_cs_tiler_heap_init {
   struct {
      uint32_t chunk_size;
      uint32_t initial_chunks;
      uint32_t max_chunks;
      uint16_t target_in_flight;
      uint8_t group_id;
      uint8_t padding;
      uint64_t buf_desc_va;
   } in;
   struct {
      uint64_t gpu_heap_va;
      uint64_t first_chunk_va;
   } out;
};

struct kbase_ioctl_cs_tiler_heap_term {
   uint64_t gpu_heap_va;
};

#define KBASE_IOCTL_CS_QUEUE_REGISTER                                                             \
   _IOW(KBASE_IOCTL_TYPE, 36, struct kbase_ioctl_cs_queue_register)
#define KBASE_IOCTL_CS_QUEUE_KICK _IOW(KBASE_IOCTL_TYPE, 37, struct kbase_ioctl_cs_queue_addr)
#define KBASE_IOCTL_CS_QUEUE_BIND _IOWR(KBASE_IOCTL_TYPE, 39, union kbase_ioctl_cs_queue_bind)
#define KBASE_IOCTL_CS_QUEUE_TERMINATE                                                            \
   _IOW(KBASE_IOCTL_TYPE, 41, struct kbase_ioctl_cs_queue_addr)
#define KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE                                                      \
   _IOW(KBASE_IOCTL_TYPE, 43, struct kbase_ioctl_cs_queue_group_term)
#define KBASE_IOCTL_CS_EVENT_SIGNAL _IO(KBASE_IOCTL_TYPE, 44)
#define KBASE_IOCTL_CS_TILER_HEAP_INIT                                                            \
   _IOWR(KBASE_IOCTL_TYPE, 48, union kbase_ioctl_cs_tiler_heap_init)
#define KBASE_IOCTL_CS_TILER_HEAP_TERM                                                            \
   _IOW(KBASE_IOCTL_TYPE, 49, struct kbase_ioctl_cs_tiler_heap_term)
#define KBASE_IOCTL_CS_GET_GLB_IFACE                                                              \
   _IOWR(KBASE_IOCTL_TYPE, 51, struct kbase_ioctl_cs_get_glb_iface)
#define KBASE_IOCTL_CS_QUEUE_GROUP_CREATE                                                         \
   _IOWR(KBASE_IOCTL_TYPE, 58, union kbase_ioctl_cs_queue_group_create)
#define KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18                                                    \
   _IOWR(KBASE_IOCTL_TYPE, 58, union kbase_ioctl_cs_queue_group_create_1_18)

/* BASE_CSF_NOTIFICATION_*: what a read() of the context's fd returns, 64 bytes each. */
#define KBASE_CSF_NOTIFICATION_SIZE              64
#define KBASE_CSF_NOTIFICATION_GPU_QUEUE_GROUP_ERROR 1

/* CS opcodes and fields (genxml v12, "CS ..."). */
#define CS_OP_MOVE48        1u
#define CS_OP_MOVE32        2u
#define CS_OP_WAIT          3u
#define CS_OP_CALL          32u
#define CS_OP_FLUSH_CACHE2  36u
#define CS_OP_STORE_STATE   40u /* state 0: the system counter */
#define CS_OP_ERROR_BARRIER 47u
#define CS_OP_SYNC_ADD64    51u
#define CS_OP_SYNC_WAIT64   53u
/* Only the keep-awake loop (kbase_csf_awake_program) uses these. */
#define CS_OP_ARITH_IMM32    16u
#define CS_OP_ARITH_REG32    18u
#define CS_OP_LOAD_MULTIPLE  20u
#define CS_OP_STORE_MULTIPLE 21u
#define CS_OP_BRANCH         22u

#define KBASE_CSF_RING_SIZE (64 * 1024)
#define KBASE_CSF_MAX_SUBS  256

struct kbase_csf_ring {
   uint64_t va;
   uint64_t *cpu;
   void *io;
   volatile uint64_t *input;        /* [0] CS_INSERT, [1] CS_EXTRACT_INIT */
   volatile const uint64_t *output; /* [0] CS_EXTRACT, [1] CS_ACTIVE */
   uint64_t insert;                 /* bytes written, never wrapped */
   uint64_t signals;                /* SYNC_ADD64s emitted */
};

struct kbase_csf_sub {
   uint64_t seq;
   uint32_t mask;
   int fence_fd;
   uint64_t target[PAN_KMOD_KBASE_CSF_MAX_QUEUES];
   pan_kmod_kbase_done_cb done;
   void *data;
   /* Diagnostics: the queues that stamped their start, the slot the stamps are in (from 1), and
    * the system counter when the submission was handed over and at the last wakeup before. */
   uint32_t stamped, slot;
   uint64_t kick, wake;
};

struct pan_kmod_kbase_csf_group {
   struct kbase_kmod_dev *kdev;
   struct list_head link;
   uint8_t handle;
   unsigned nr_queues;
   struct kbase_csf_ring ring[PAN_KMOD_KBASE_CSF_MAX_QUEUES];
   /* One u64 seqno per queue, 64 bytes apart, in CSF_EVENT memory. */
   uint64_t seq_va;
   volatile uint64_t *seqno;
   /* v15 deferred vertex shading scratch handed to the firmware at group creation. */
   void *dvs;
   /* Submissions in flight, oldest first. */
   struct kbase_csf_sub subs[KBASE_CSF_MAX_SUBS];
   unsigned first_sub, nr_subs;
   uint64_t next_seq, done_seq;
   /* Diagnostics: when the GPU was done with everything completed so far. */
   uint64_t gap_end;
   /* The KCPU queue that turns foreign sync files into values of a seqno of its own, the last
    * value asked for, and the one the next submission has to wait for (0: none). */
   bool kcpu_wait_created;
   uint8_t kcpu_wait_id;
   uint64_t foreign_next, foreign_wait;
   bool faulted;
   /* Doorbells: whether one was rung for what is pending, the oldest pending submission when the
    * event thread last looked, and since when. */
   bool rang;
   uint64_t watch_seq, watch_since;
   uint64_t test_lost_at; /* KBASE_CSF_TEST_LOST: when to act as if kbase reported an error */
   /* pan_kmod_kbase_csf_keep_awake_queue: the extra queue's index (0: none), the loop it calls,
    * the system counter's rate, the generation of the last handed-over submission and the
    * statistics word as last read. */
   unsigned awake_q;
   void *awake_cpu;
   uint64_t awake_va, awake_hz, awake_prev;
   uint32_t awake_gen;
};

/* The device the frame fences are made on: the one whose CSF queue was created last. */
static struct kbase_csf_dev *ks_frame_csf;

struct kbase_csf_dev {
   pthread_mutex_t lock;
   pthread_cond_t cond;
   int wake_fd;
   struct list_head groups;
   pthread_t thread;
   bool thread_started, stop;
   /* The KCPU queue the submission fences come from (pan_kmod_kbase_csf_fence_fd). */
   bool kcpu_created;
   uint8_t kcpu_id;
   /* A second KCPU queue for frame fences of finished work: nothing pending waits ahead. */
   bool kcpu_done_created;
   uint8_t kcpu_done_id;
   struct kbase_kmod_dev *kdev;
   /* The USER register page (LATEST_FLUSH at offset 0), mapped on first use. */
   bool user_reg_tried;
   volatile const uint32_t *user_reg;
};

static void
kbase_csf_wake(struct kbase_csf_dev *c)
{
   const uint64_t value = 1;
   ssize_t ret;
   do {
      ret = write(c->wake_fd, &value, sizeof(value));
   } while (ret < 0 && errno == EINTR);
}

/* KCPU queues (UAPI 1.x): the kernel runs their commands in order, so a CQS wait on the seqno
 * objects our rings signal, followed by a fence signal, gives a sync file that signals when the
 * GPU is done with a submission, with no CPU wait. */
struct kbase_ioctl_kcpu_queue_new {
   uint8_t id;
   uint8_t padding[7];
};
struct kbase_ioctl_kcpu_queue_delete {
   uint8_t id;
   uint8_t padding[7];
};
struct kbase_ioctl_kcpu_queue_enqueue {
   uint64_t addr;
   uint32_t nr_commands;
   uint8_t id;
   uint8_t padding[3];
};
#define KBASE_IOCTL_KCPU_QUEUE_CREATE _IOR(KBASE_IOCTL_TYPE, 45, struct kbase_ioctl_kcpu_queue_new)
#define KBASE_IOCTL_KCPU_QUEUE_DELETE _IOW(KBASE_IOCTL_TYPE, 46, struct kbase_ioctl_kcpu_queue_delete)
#define KBASE_IOCTL_KCPU_QUEUE_ENQUEUE                                                              _IOW(KBASE_IOCTL_TYPE, 47, struct kbase_ioctl_kcpu_queue_enqueue)
#define BASE_KCPU_COMMAND_TYPE_FENCE_SIGNAL        0
#define BASE_KCPU_COMMAND_TYPE_FENCE_WAIT          1
#define BASE_KCPU_COMMAND_TYPE_CQS_WAIT_OPERATION  4
#define BASE_KCPU_COMMAND_TYPE_CQS_SET_OPERATION   5
#define BASE_KCPU_COMMAND_TYPE_ERROR_BARRIER       12
struct base_cqs_wait_operation_info {
   uint64_t addr;
   uint64_t val;
   uint8_t operation; /* 1: wait while *addr <= val */
   uint8_t data_type; /* 1: u64 */
   uint8_t padding[6];
};
struct base_cqs_set_operation_info {
   uint64_t addr;
   uint64_t val;
   uint8_t operation; /* 1: *addr = val */
   uint8_t data_type; /* 1: u64 */
   uint8_t padding[6];
};
struct base_kcpu_command {
   uint8_t type;
   uint8_t padding[7];
   union {
      struct {
         uint64_t fence; /* struct base_fence * */
      } fence;
      struct {
         uint64_t objs;
         uint32_t nr_objs;
         uint32_t inherit_err_flags;
      } cqs_wait_operation;
      struct {
         uint64_t objs;
         uint32_t nr_objs;
         uint32_t padding;
      } cqs_set_operation;
      uint64_t pad[2];
   } info;
};
struct base_fence {
   struct {
      int fd;
      int stream_fd;
      bool fence_signal;
      uint8_t pad[7];
   } basep;
   uint8_t reserved[48];
};

static uint64_t
cs_ins(unsigned op, uint64_t bits)
{
   return ((uint64_t)op << 56) | bits;
}

bool
pan_kmod_kbase_is_csf(const struct pan_kmod_dev *dev)
{
   return pan_kmod_dev_is_kbase(dev) &&
          container_of(dev, struct kbase_kmod_dev, base)->csf;
}

const struct drm_panthor_csif_info *
pan_kmod_kbase_csif_props(const struct pan_kmod_dev *dev)
{
   return &container_of(dev, struct kbase_kmod_dev, base)->csif;
}

static bool
kbase_csf_dev_init(struct kbase_kmod_dev *kdev)
{
   /* More than the firmware has is refused (EINVAL with 32 groups; csfring asks for 16). */
   struct kbase_cs_group_control groups[16];
   struct kbase_cs_stream_control streams[128];
   struct kbase_ioctl_cs_get_glb_iface req = {
      .in = {
         .max_group_num = ARRAY_SIZE(groups),
         .max_total_stream_num = ARRAY_SIZE(streams),
         .groups_ptr = (uint64_t)(uintptr_t)groups,
         .streams_ptr = (uint64_t)(uintptr_t)streams,
      },
   };
   if (pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_CS_GET_GLB_IFACE, &req) || !req.out.group_num) {
      mesa_loge("kbase: CS_GET_GLB_IFACE failed (err=%d)", errno);
      return false;
   }

   /* CS_FEATURES: work registers - 1 in bits 0..7, scoreboards in 8..15 (0x7107f on the G720:
    * 128 registers, 16 scoreboards). Four unpreserved registers, as panthor's firmware
    * interface reports. */
   const uint32_t cs_features = streams[0].features;
   kdev->csif = (struct drm_panthor_csif_info){
      .csg_slot_count = req.out.group_num,
      .cs_slot_count = groups[0].stream_num,
      .cs_reg_count = (cs_features & 0xff) + 1,
      .scoreboard_slot_count = (cs_features >> 8) & 0xff,
      .unpreserved_cs_reg_count = 4,
   };

   struct kbase_csf_dev *c = calloc(1, sizeof(*c));
   if (!c)
      return false;
   c->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
   if (c->wake_fd < 0) {
      free(c);
      return false;
   }
   pthread_mutex_init(&c->lock, NULL);
   pthread_condattr_t attr;
   pthread_condattr_init(&attr);
   pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
   pthread_cond_init(&c->cond, &attr);
   pthread_condattr_destroy(&attr);
   list_inithead(&c->groups);
   kdev->csfq = c;
   c->kdev = kdev;
   ks_frame_csf = c;
   return true;
}

static void
kbase_csf_dev_finish(struct kbase_kmod_dev *kdev)
{
   struct kbase_csf_dev *c = kdev->csfq;
   if (!c)
      return;

   pthread_mutex_lock(&c->lock);
   c->stop = true;
   const bool started = c->thread_started;
   pthread_mutex_unlock(&c->lock);
   kbase_csf_wake(c);
   if (started)
      pthread_join(c->thread, NULL);
   if (c->kcpu_created) {
      struct kbase_ioctl_kcpu_queue_delete del = {.id = c->kcpu_id};
      pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_KCPU_QUEUE_DELETE, &del);
   }
   if (ks_frame_csf == c)
      ks_frame_csf = NULL;
   if (c->kcpu_done_created) {
      struct kbase_ioctl_kcpu_queue_delete del = {.id = c->kcpu_done_id};
      pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_KCPU_QUEUE_DELETE, &del);
   }
   if (c->user_reg)
      munmap((void *)c->user_reg, 4096);
   pthread_cond_destroy(&c->cond);
   pthread_mutex_destroy(&c->lock);
   close(c->wake_fd);
   free(c);
   kdev->csfq = NULL;
}

/* kbase's mmap handle for the USER register page (BASEP_MEM_CSF_USER_REG_PAGE_HANDLE). */
#define KBASE_CSF_USER_REG_PAGE_HANDLE (47ull << 12)

/* LATEST_FLUSH, read after everything the caller wrote before it, or 0 (always flush). While
 * the GPU is off kbase maps a page holding 1 instead: its caches are empty then. */
static uint32_t
kbase_csf_flush_id(struct kbase_csf_dev *c)
{
   if (!debug_get_option_kbase_flush_id())
      return 0;
   pthread_mutex_lock(&c->lock);
   if (!c->user_reg_tried) {
      c->user_reg_tried = true;
      void *p = mmap(NULL, 4096, PROT_READ, MAP_SHARED, c->kdev->base.fd,
                     KBASE_CSF_USER_REG_PAGE_HANDLE);
      if (p != MAP_FAILED)
         c->user_reg = p;
      else
         mesa_logw("kbase: no USER register page (err=%d), flushes are never skipped", errno);
   }
   volatile const uint32_t *u = c->user_reg;
   pthread_mutex_unlock(&c->lock);
   if (!u)
      return 0;
#if defined(__aarch64__)
   __asm__ volatile("dsb sy" ::: "memory");
#else
   __sync_synchronize();
#endif
   return u[0];
}

/* SAME_VA memory for the rings and seqnos: the anchor mapping is the GPU VA and the free. */
static void *
kbase_csf_alloc(struct kbase_kmod_dev *kdev, uint64_t size, uint64_t flags, uint64_t *va)
{
   const uint64_t pages = DIV_ROUND_UP(size, 4096);
   union kbase_ioctl_mem_alloc req = {
      .in = {.va_pages = pages, .commit_pages = pages, .flags = flags},
   };
   if (pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_MEM_ALLOC, &req)) {
      mesa_loge("kbase: CSF MEM_ALLOC of %" PRIu64 " pages failed (err=%d)", pages, errno);
      return NULL;
   }
   void *p = mmap(NULL, pages * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, kdev->base.fd,
                  (off_t)req.out.gpu_va);
   if (p == MAP_FAILED) {
      mesa_loge("kbase: CSF mapping of cookie 0x%" PRIx64 " failed (err=%d)",
                (uint64_t)req.out.gpu_va, errno);
      return NULL;
   }
   *va = (uint64_t)(uintptr_t)p;
   kbase_mem_count(PAN_KMOD_KBASE_MEM_QUEUE, pages * 4096, true);
   return p;
}

static void
kbase_csf_free(void *p, uint64_t size)
{
   munmap(p, size);
   kbase_mem_count(PAN_KMOD_KBASE_MEM_QUEUE, size, false);
}

/* Diagnostics: the rings write the system counter around each submission, into what the seqnos
 * leave free of their page: per slot, a start and an end for each queue. */
#define KBASE_CSF_STAMP_SLOTS ((4096 / 8 - 64) / (2 * PAN_KMOD_KBASE_CSF_MAX_QUEUES))
#define KBASE_CSF_STAMP(slot, q, end)                                                              \
   (64 + ((slot) - 1) * 2 * PAN_KMOD_KBASE_CSF_MAX_QUEUES +                                        \
    ((end) ? PAN_KMOD_KBASE_CSF_MAX_QUEUES : 0) + (q))

/* Diagnostics, on the second page: per slot and queue, when the ring got to the submission
 * (before any of its waits) and when it was past the waits for the same group and for sync
 * files. The start stamp then comes after the waits for other queues and the flush. */
#define KBASE_CSF_SEQNO_SIZE 8192
#define KBASE_CSF_STAMP2(slot, q, waited)                                                          \
   (512 + ((slot) - 1) * 2 * PAN_KMOD_KBASE_CSF_MAX_QUEUES +                                       \
    ((waited) ? PAN_KMOD_KBASE_CSF_MAX_QUEUES : 0) + (q))

/* Where the foreign waits' seqno is, in u64s: past the queues' own, ahead of the stamps. */
#define KBASE_CSF_FOREIGN_SEQNO 40
/* The keep-awake loop's words: its timestamp scratch, the generation of the submission handed
 * over last (low 32 bits), and its statistics (low: ticks spun, high: loops run). */
#define KBASE_CSF_AWAKE_SEQNO 48

#define KBASE_CSF_AWAKE_LEN 24

static uint64_t
ka_reg32(unsigned sub, unsigned d, unsigned s0, unsigned s1)
{
   return cs_ins(CS_OP_ARITH_REG32, ((uint64_t)d << 48) | ((uint64_t)s0 << 40) |
                                       ((uint64_t)s1 << 32) | ((uint64_t)sub << 24));
}

static uint64_t
ka_addi(unsigned d, unsigned s, uint32_t imm)
{
   return cs_ins(CS_OP_ARITH_IMM32, ((uint64_t)d << 48) | ((uint64_t)s << 40) | imm);
}

static uint64_t
ka_branch(unsigned cond, unsigned reg, int off)
{
   return cs_ins(CS_OP_BRANCH, ((uint64_t)reg << 40) | ((uint64_t)cond << 28) |
                                  (uint16_t)(int16_t)off);
}

/* r4:r5 the KBASE_CSF_AWAKE_SEQNO words, r0 the ticks to stay, r6 at most this many rounds,
 * r7 the generation the loop belongs to: it ends early once a newer one is handed over. r12 and
 * r13 keep their values from one call to the next (ticks spun and loops run) and are stored as
 * the statistics word at the end. Branch targets are the next instruction plus the offset. */
static void
kbase_csf_awake_program(uint64_t *p)
{
   enum { SUB = 2, ADD = 1, UMIN = 0, LEQUAL = 0, EQUAL = 2, NEQUAL = 3, ALWAYS = 6 };
   const uint64_t st_ts = cs_ins(CS_OP_STORE_STATE, 4ull << 40);
   const uint64_t wait = cs_ins(CS_OP_WAIT, 0xffffull << 16);
#define KA_LD(d, off) cs_ins(CS_OP_LOAD_MULTIPLE, ((uint64_t)(d) << 48) | (4ull << 40) | (1ull << 16) | (off))
   unsigned n = 0;

   p[n++] = st_ts;                     /* 0: the start */
   p[n++] = wait;
   p[n++] = KA_LD(1, 0);
   p[n++] = wait;
   p[n++] = st_ts;                     /* 4: each round */
   p[n++] = wait;
   p[n++] = KA_LD(2, 0);
   p[n++] = KA_LD(10, 8);
   p[n++] = wait;
   p[n++] = ka_reg32(SUB, 3, 2, 1);    /* r3 = now - start */
   p[n++] = ka_reg32(UMIN, 3, 3, 0);
   p[n++] = ka_reg32(SUB, 3, 0, 3);    /* r3 = what is left, never below 0 */
   p[n++] = ka_reg32(SUB, 11, 10, 7);  /* r11 != 0: a newer submission is there */
   p[n++] = ka_addi(6, 6, UINT32_MAX); /* 13 */
   p[n++] = ka_branch(NEQUAL, 11, 3);  /* 14 -> 18 */
   p[n++] = ka_branch(EQUAL, 6, 2);    /* 15 -> 18 */
   p[n++] = ka_branch(EQUAL, 3, 1);    /* 16 -> 18 */
   p[n++] = ka_branch(ALWAYS, 0, -14); /* 17 -> 4 */
   p[n++] = ka_reg32(SUB, 3, 2, 1);    /* 18 */
   p[n++] = ka_reg32(ADD, 12, 12, 3);
   p[n++] = ka_addi(13, 13, 1);
   p[n++] = cs_ins(CS_OP_STORE_MULTIPLE, (12ull << 48) | (4ull << 40) | (3ull << 16) | 16);
   p[n++] = wait;
   p[n++] = 0;
#undef KA_LD
   (void)LEQUAL;
   assert(n == KBASE_CSF_AWAKE_LEN);
}

static uint64_t kb_last_wake;

static uint64_t
kb_counter(void)
{
#if defined(__aarch64__)
   uint64_t v;
   __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v) : : "memory");
   return v;
#else
   return 0;
#endif
}

/* Somebody who waited for the GPU runs again. */
static void
kb_woke(void)
{
   __atomic_store_n(&kb_last_wake, kb_counter(), __ATOMIC_RELAXED);
}

/* Under c->lock, for each submission in order: how long the GPU had nothing to do before it. */
static void
kbase_csf_gap(struct pan_kmod_kbase_csf_group *g, const struct kbase_csf_sub *s)
{
   uint64_t start = UINT64_MAX, end = 0;
   unsigned first = 0;

   if (!s->slot)
      return;
   u_foreach_bit(q, s->mask) {
      if (s->stamped & BITFIELD_BIT(q)) {
         const uint64_t t = g->seqno[KBASE_CSF_STAMP(s->slot, q, false)];
         if (t < start) {
            start = t;
            first = q;
         }
      }
      end = MAX2(end, g->seqno[KBASE_CSF_STAMP(s->slot, q, true)]);
   }
   if (!s->stamped || !start || start > end)
      return;

   /* The GPU's counter runs with the CPU's but from another origin. A submission starts right after
    * it was handed over when the GPU has nothing else, so the smallest difference is the offset. */
   static int64_t offset = INT64_MAX;
   offset = MIN2(offset, (int64_t)(start - s->kick));
   const uint64_t handed = s->kick + offset, woke = s->wake + offset;
   const double ns = g->kdev->base.props.timestamp_cycles_to_ns_factor;
   uint64_t v[PAN_KMOD_KBASE_LAT_COUNT] = {[PAN_KMOD_KBASE_GAP_SUBS] = 1};
   if (g->gap_end && start > g->gap_end) {
      const uint64_t kick = CLAMP(handed, g->gap_end, start), len = (start - g->gap_end) * ns;
      const unsigned h = len < 100000 ? 0 : len < 500000 ? 1 : len < 2000000 ? 2 : 3;

      v[PAN_KMOD_KBASE_GAP_COUNT] = 1;
      v[PAN_KMOD_KBASE_GAP_NS] = len;
      v[PAN_KMOD_KBASE_GAP_STARVED_NS] = (kick - g->gap_end) * ns;
      v[PAN_KMOD_KBASE_GAP_HIST + h] = 1;
      v[PAN_KMOD_KBASE_GAP_HIST + 4 + h] = len;
      /* Handed over, not started: until the ring of the queue that started first got there, then
       * its waits for the same group and sync files, then the rest (waits for other queues, the
       * flush). In GPU ticks, the first part from the hand-over as above. */
      const uint64_t arrived = g->seqno[KBASE_CSF_STAMP2(s->slot, first, false)];
      const uint64_t waited = g->seqno[KBASE_CSF_STAMP2(s->slot, first, true)];
      if (arrived && waited) {
         const uint64_t a = CLAMP(arrived, kick, start), w = CLAMP(waited, a, start);

         v[PAN_KMOD_KBASE_GAP_PICKUP_NS] = (a - kick) * ns;
         v[PAN_KMOD_KBASE_GAP_OWNWAIT_NS] = (w - a) * ns;
         v[PAN_KMOD_KBASE_GAP_PRE_NS] = (start - w) * ns;
      }
      v[PAN_KMOD_KBASE_GAP_LATE_HIST + h] = (start - kick) * ns;
      if (h == 3) {
         /* On CLOCK_MONOTONIC, to be matched with a scheduler trace. */
         const uint64_t now = kb_counter() + offset, mono = ks_now();

         mesa_logi("kbase gap: seq=%" PRIu64 " end=%" PRIu64 " kick=%" PRIu64 " start=%" PRIu64,
                   s->seq, mono - (uint64_t)((now - g->gap_end) * ns),
                   mono - (uint64_t)((now - handed) * ns), mono - (uint64_t)((now - start) * ns));
      }
      if (s->wake && woke > g->gap_end && woke <= kick) {
         v[PAN_KMOD_KBASE_GAP_WOKE] = 1;
         v[PAN_KMOD_KBASE_GAP_WAKE_NS] = (woke - g->gap_end) * ns;
         v[PAN_KMOD_KBASE_GAP_AFTER_NS] = (kick - woke) * ns;
      }
   }
   for (unsigned i = PAN_KMOD_KBASE_GAP_SUBS; i < PAN_KMOD_KBASE_LAT_COUNT; i++) {
      if (v[i])
         __atomic_fetch_add(&kb_lat[i], v[i], __ATOMIC_RELAXED);
   }
   g->gap_end = MAX2(g->gap_end, end);
}

/* Under c->lock: completes, in order, the leading submissions of g whose queues are all past
 * their targets (all of them if the group faulted). Returns them in out[] for the caller to run
 * outside the lock. */
static unsigned
kbase_csf_collect(struct pan_kmod_kbase_csf_group *g, struct kbase_csf_sub *out, unsigned max)
{
   unsigned n = 0;
   while (g->nr_subs && n < max) {
      struct kbase_csf_sub *s = &g->subs[g->first_sub];
      bool done = true;
      for (unsigned q = 0; q < g->nr_queues && done && !g->faulted; q++) {
         if (!(s->mask & BITFIELD_BIT(q)))
            continue;
         done = g->seqno[q * 8] >= s->target[q];
      }
      if (!done)
         break;
      out[n++] = *s;
      if (unlikely(s->slot) && !g->faulted)
         kbase_csf_gap(g, s);
      g->first_sub = (g->first_sub + 1) % KBASE_CSF_MAX_SUBS;
      g->nr_subs--;
   }
   return n;
}

/* KBASE_CSF_TEST_LOST=<n> (with the diagnostics on): the nth submission is written but never
 * handed to the GPU, and 200 ms later the group is treated as if kbase had reported a fatal
 * error on it. Nothing goes wrong on the GPU. -n: the same without releasing the fences, to see
 * what that changes. */
static int64_t
kbase_csf_test_lost(void)
{
   static int64_t n = INT64_MIN;
   if (n == INT64_MIN)
      n = debug_get_option_kbase_g2_diagnostics() ?
             debug_get_num_option("KBASE_CSF_TEST_LOST", 0) : 0;
   return n;
}

/* Under c->lock: kbase ended the group, so its rings will not run any further. Whoever waits for
 * the seqnos in the kernel has to be let go: the KCPU queue runs the fences of every group in
 * order, and one that never signals holds back the later ones, the compositor, and after about
 * ten seconds makes kbase reset the GPU for the whole system. */
static void
kbase_csf_group_lost(struct pan_kmod_kbase_csf_group *g)
{
   g->faulted = true;
   if (kbase_csf_test_lost() < 0)
      return;
   for (unsigned q = 0; q < g->nr_queues; q++)
      g->seqno[q * 8] = MAX2(g->seqno[q * 8], g->ring[q].signals);
   __sync_synchronize();
   if (pan_kmod_ioctl(g->kdev->base.fd, KBASE_IOCTL_CS_EVENT_SIGNAL, NULL))
      mesa_loge("kbase: CS_EVENT_SIGNAL failed (err=%d)", errno);
}

static bool kb_doorbell;
static int kb_idle_flush = 1;
static uint32_t kb_awake_us;

void
pan_kmod_kbase_csf_keep_awake_queue(bool want)
{
   __atomic_store_n(&kb_awake_queue, want, __ATOMIC_RELAXED);
}

void
pan_kmod_kbase_csf_keep_awake(uint32_t us)
{
   __atomic_store_n(&kb_awake_us, us, __ATOMIC_RELAXED);
}

void
pan_kmod_kbase_csf_idle_flush(int flush)
{
   __atomic_store_n(&kb_idle_flush, flush, __ATOMIC_RELAXED);
}

void
pan_kmod_kbase_csf_use_doorbell(bool use)
{
   __atomic_store_n(&kb_doorbell, use, __ATOMIC_RELAXED);
}

static void
kbase_csf_kick(struct pan_kmod_kbase_csf_group *g, unsigned q)
{
   struct kbase_ioctl_cs_queue_addr k = {.buffer_gpu_addr = g->ring[q].va};

   if (pan_kmod_ioctl(g->kdev->base.fd, KBASE_IOCTL_CS_QUEUE_KICK, &k))
      mesa_loge("kbase: CS_QUEUE_KICK of queue %u failed (err=%d)", q, errno);
}

/* CS_INSERT of these queues has moved. The ioctl hands that to a kernel thread, which takes the
 * scheduler's lock before the firmware hears of it. While the queue is on a slot (CS_ACTIVE) its
 * doorbell page reaches the firmware directly. Off the slot the kernel maps a page without effect
 * there and clears CS_ACTIVE, and only the ioctl brings the queue back. */
static void
kbase_csf_notify(struct pan_kmod_kbase_csf_group *g, uint32_t mask)
{
   const bool doorbell = __atomic_load_n(&kb_doorbell, __ATOMIC_RELAXED);
   unsigned rings = 0, kicks = 0;

   /* CS_INSERT has to be out before CS_ACTIVE is read: a queue that goes idle in between either
    * has the new work seen by the kernel or shows up as inactive here. */
#if defined(__aarch64__)
   __asm__ volatile("dsb sy" : : : "memory");
#else
   __sync_synchronize();
#endif
   u_foreach_bit(q, mask) {
      struct kbase_csf_ring *r = &g->ring[q];

      if (doorbell && (r->output[1] & 1)) {
         *(volatile uint32_t *)r->io = 1;
         rings++;
      } else {
         kbase_csf_kick(g, q);
         kicks++;
      }
   }
   if (rings)
      __atomic_store_n(&g->rang, true, __ATOMIC_RELAXED);
   __atomic_fetch_add(&kb_lat[PAN_KMOD_KBASE_LAT_RINGS], rings, __ATOMIC_RELAXED);
   __atomic_fetch_add(&kb_lat[PAN_KMOD_KBASE_LAT_KICKS], kicks, __ATOMIC_RELAXED);
}

/* Under c->lock, every few ms while something is pending: a queue that has left its slot with work
 * in its ring gets the ioctl, and so does one whose oldest submission has not moved for 10 ms. One
 * too many is harmless. */
static void
kbase_csf_rekick(struct pan_kmod_kbase_csf_group *g)
{
   if (!__atomic_load_n(&g->rang, __ATOMIC_RELAXED) || g->faulted || g->test_lost_at)
      return;
   if (!g->nr_subs) {
      g->watch_seq = 0;
      return;
   }

   const struct kbase_csf_sub *s = &g->subs[g->first_sub];
   const uint64_t now = ks_now();
   if (g->watch_seq != s->seq) {
      g->watch_seq = s->seq;
      g->watch_since = now;
      return;
   }
   const uint64_t age = now - g->watch_since;
   if (age < 1000000)
      return;
   bool kicked = false;
   u_foreach_bit(q, s->mask) {
      struct kbase_csf_ring *r = &g->ring[q];
      const bool idle = !(r->output[1] & 1);

      if (r->input[0] == r->output[0] || (!idle && age < 10000000))
         continue;
      kbase_csf_kick(g, q);
      kicked = true;
      if (idle)
         __atomic_fetch_add(&kb_lat[PAN_KMOD_KBASE_LAT_REKICKS], 1, __ATOMIC_RELAXED);
   }
   if (kicked)
      g->watch_since = now;
}

static void *
kbase_csf_thread(void *arg)
{
   struct kbase_kmod_dev *kdev = arg;
   struct kbase_csf_dev *c = kdev->csfq;
   /* KBASE_CSF_DEBUG=1: the state of every ring about once a second while work is pending. */
   const bool dbg = debug_get_option_kbase_g2_diagnostics() &&
      debug_get_bool_option("KBASE_CSF_DEBUG", false);
   unsigned polls = 0;

   for (;;) {
      struct pollfd pfds[18] = {
         {.fd = kdev->base.fd, .events = POLLIN},
         {.fd = c->wake_fd, .events = POLLIN},
      };
      unsigned nr_fds = 2;
      pthread_mutex_lock(&c->lock);
      /* covered: the oldest pending submission of every group has its sync file in the set.
       * Android keeps the short timeout. */
      bool busy = false, covered = !dbg && !DETECT_OS_ANDROID;
      list_for_each_entry(struct pan_kmod_kbase_csf_group, g, &c->groups, link) {
         if (!g->nr_subs)
            continue;
         busy = true;
         const int fd = g->subs[g->first_sub].fence_fd;
         if (fd >= 0 && nr_fds < ARRAY_SIZE(pfds))
            pfds[nr_fds++] = (struct pollfd){.fd = fd, .events = POLLIN};
         else
            covered = false;
      }
      const bool stop = c->stop && !busy;
      pthread_mutex_unlock(&c->lock);
      if (stop)
         break;

      /* The event is a wakeup, not the completion record: the seqnos are. It is one flag per
       * context, cleared by whoever reads it. Should one get lost, the sync file, which stays
       * signaled, makes up for it, and where there is none a short timeout. */
      const int ret = poll(pfds, nr_fds, busy && !covered ? 2 : 50);
      if (ret > 0 && (pfds[1].revents & POLLIN)) {
         uint64_t value;
         ssize_t got;
         do {
            got = read(c->wake_fd, &value, sizeof(value));
         } while (got < 0 && errno == EINTR);
      }
      if (ret > 0 && (pfds[0].revents & POLLIN)) {
         uint8_t notes[KBASE_CSF_NOTIFICATION_SIZE * 8];
         const ssize_t got = read(kdev->base.fd, notes, sizeof(notes));
         for (ssize_t o = 0; o + KBASE_CSF_NOTIFICATION_SIZE <= got;
              o += KBASE_CSF_NOTIFICATION_SIZE) {
            if (notes[o] != KBASE_CSF_NOTIFICATION_GPU_QUEUE_GROUP_ERROR)
               continue;
            /* struct base_csf_notification: the group handle at 8, then a
             * base_gpu_queue_group_error: error_type at 16, sideband at 24, status at 32 (the
             * exception type in its low byte), and for a queue error the CS index at 36. */
            static const char *const kinds[] = {"group fault", "queue fault",
                                                "progress timeout", "tiler heap out of memory"};
            const uint8_t handle = notes[o + 8], kind = notes[o + 16];
            uint64_t sideband;
            uint32_t status;
            memcpy(&sideband, &notes[o + 24], sizeof(sideband));
            memcpy(&status, &notes[o + 32], sizeof(status));
            mesa_loge("kbase: queue group %u: %s (type %u), status 0x%08x (exception 0x%02x), "
                      "sideband 0x%016" PRIx64 ", queue %u",
                      handle, kind < ARRAY_SIZE(kinds) ? kinds[kind] : "unknown", kind, status,
                      status & 0xff, sideband, kind == 1 ? notes[o + 36] : 0);
            pthread_mutex_lock(&c->lock);
            list_for_each_entry(struct pan_kmod_kbase_csf_group, g, &c->groups, link) {
               if (g->handle == handle)
                  kbase_csf_group_lost(g);
            }
            pthread_mutex_unlock(&c->lock);
         }
      }
      if (unlikely(kbase_csf_test_lost())) {
         pthread_mutex_lock(&c->lock);
         list_for_each_entry(struct pan_kmod_kbase_csf_group, g, &c->groups, link) {
            if (g->test_lost_at && !g->faulted && ks_now() > g->test_lost_at)
               kbase_csf_group_lost(g);
         }
         pthread_mutex_unlock(&c->lock);
      }

      if (dbg && busy && ++polls % 500 == 0) {
         pthread_mutex_lock(&c->lock);
         list_for_each_entry(struct pan_kmod_kbase_csf_group, g, &c->groups, link) {
            for (unsigned q = 0; q < g->nr_queues; q++) {
               mesa_logi("kbase csf: group %u queue %u: seqno %" PRIu64 "/%" PRIu64
                         " insert %" PRIu64 " extract %" PRIu64 " active %" PRIu64
                         " subs %u faulted %d error 0x%x",
                         g->handle, q, (uint64_t)g->seqno[q * 8], g->ring[q].signals,
                         g->ring[q].insert, (uint64_t)g->ring[q].output[0],
                         (uint64_t)g->ring[q].output[1], g->nr_subs, g->faulted,
                         ((volatile uint32_t *)&g->seqno[q * 8])[2]);
            }
         }
         pthread_mutex_unlock(&c->lock);
      }

      /* Collected under the lock, run outside it; done_seq moves only after the callbacks, so
       * a wait (and a group destroy) returns once the signals are in. */
      struct kbase_csf_sub fin[64];
      struct pan_kmod_kbase_csf_group *fin_group[64];
      bool fin_ok[64];
      unsigned n = 0;
      pthread_mutex_lock(&c->lock);
      list_for_each_entry(struct pan_kmod_kbase_csf_group, g, &c->groups, link) {
         const unsigned k = kbase_csf_collect(g, fin + n, ARRAY_SIZE(fin) - n);
         kbase_csf_rekick(g);
         if (dbg && k) {
            for (unsigned q = 0; q < g->nr_queues; q++)
               mesa_logi("kbase csf: group %u queue %u done to seqno %" PRIu64 ", error 0x%x",
                         g->handle, q, (uint64_t)g->seqno[q * 8],
                         ((volatile uint32_t *)&g->seqno[q * 8])[2]);
         }
         for (unsigned i = 0; i < k; i++) {
            fin_group[n + i] = g;
            fin_ok[n + i] = !g->faulted;
         }
         n += k;
      }
      pthread_mutex_unlock(&c->lock);

      for (unsigned i = 0; i < n; i++) {
         if (fin[i].fence_fd >= 0 && debug_get_option_kbase_g2_diagnostics()) {
            struct ks_sync_fence_info fi[4];
            struct ks_sync_file_info info = {.num_fences = ARRAY_SIZE(fi),
                                             .sync_fence_info = (uintptr_t)fi};
            if (!ioctl(fin[i].fence_fd, KS_SYNC_IOC_FILE_INFO, &info) && info.num_fences) {
               uint64_t at = 0;
               for (unsigned f = 0; f < MIN2(info.num_fences, ARRAY_SIZE(fi)); f++)
                  at = MAX2(at, fi[f].timestamp_ns);
               const uint64_t now = ks_now();
               if (at && now >= at)
                  kb_lat_add(PAN_KMOD_KBASE_LAT_EVTS, PAN_KMOD_KBASE_LAT_EVT_NS,
                             PAN_KMOD_KBASE_LAT_EVT_MAX, now - at);
            }
         }
         if (fin[i].fence_fd >= 0)
            close(fin[i].fence_fd);
         if (fin[i].done)
            fin[i].done(fin[i].data, fin_ok[i]);
      }
      if (n) {
         pthread_mutex_lock(&c->lock);
         for (unsigned i = 0; i < n; i++)
            fin_group[i]->done_seq = MAX2(fin_group[i]->done_seq, fin[i].seq);
         pthread_cond_broadcast(&c->cond);
         pthread_mutex_unlock(&c->lock);
      }
   }
   return NULL;
}

static void kbase_csf_emit(struct kbase_csf_ring *r, uint64_t ins);

#define KBASE_DVS_PAGES 97

struct pan_kmod_kbase_csf_group *
pan_kmod_kbase_csf_group_create(struct pan_kmod_dev *dev, unsigned nr_queues,
                                uint64_t compute_mask, uint64_t fragment_mask,
                                uint8_t max_compute, uint8_t max_fragment, uint8_t priority)
{
   struct kbase_kmod_dev *kdev = container_of(dev, struct kbase_kmod_dev, base);
   struct kbase_csf_dev *c = kdev->csfq;

   if (!c || nr_queues > PAN_KMOD_KBASE_CSF_MAX_QUEUES)
      return NULL;

   struct pan_kmod_kbase_csf_group *g = calloc(1, sizeof(*g));
   if (!g)
      return NULL;
   g->kdev = kdev;
   g->nr_queues = nr_queues;
   g->next_seq = 1;
   if (__atomic_load_n(&kb_awake_queue, __ATOMIC_RELAXED) &&
       nr_queues < PAN_KMOD_KBASE_CSF_MAX_QUEUES && dev->props.timestamp_frequency) {
      g->awake_cpu = kbase_csf_alloc(kdev, 4096, 0xfull | BASE_MEM_SAME_VA | BASE_MEM_UNCACHED_GPU,
                                     &g->awake_va);
      if (g->awake_cpu) {
         kbase_csf_awake_program(g->awake_cpu);
         g->awake_q = nr_queues;
         g->awake_hz = dev->props.timestamp_frequency;
      } else {
         mesa_loge("kbase: no memory for the keep-awake loop, going without");
      }
   }
   const unsigned nr_rings = nr_queues + (g->awake_q ? 1 : 0);

   g->seqno = kbase_csf_alloc(kdev, KBASE_CSF_SEQNO_SIZE, 0xfull | BASE_MEM_SAME_VA | BASE_MEM_CSF_EVENT,
                              &g->seq_va);
   if (!g->seqno)
      goto err_free;
   for (unsigned q = 0; q < nr_queues; q++)
      g->seqno[q * 8] = 0;
   g->seqno[KBASE_CSF_FOREIGN_SEQNO] = 0;
   for (unsigned i = 0; i < 3; i++)
      g->seqno[KBASE_CSF_AWAKE_SEQNO + i] = 0;

   union kbase_ioctl_cs_queue_group_create gc = {
      .in = {
         .tiler_mask = 1,
         .fragment_mask = fragment_mask,
         .compute_mask = compute_mask,
         .cs_min = nr_rings,
         .priority = priority,
         .tiler_max = 1,
         .fragment_max = max_fragment,
         .compute_max = max_compute,
      },
   };
   if (PAN_ARCH_MAJOR(dev->props.gpu_id) == 15) {
      gc.in.comp_pri_threshold = MIN2(max_compute, 4);
      gc.in.comp_pri_ratio = 3;

      /* The vendor driver's shape: 97 pages, flags 0xd, CPU read-only, size
       * code 6 in the low bits. Without it RUN_IDVS2 in deferred mode faults. */
      union kbase_ioctl_mem_alloc dreq = {
         .in = {.va_pages = KBASE_DVS_PAGES, .commit_pages = KBASE_DVS_PAGES, .flags = 0xd},
      };
      if (!pan_kmod_ioctl(dev->fd, KBASE_IOCTL_MEM_ALLOC, &dreq)) {
         void *p = mmap(NULL, KBASE_DVS_PAGES * 4096, PROT_READ, MAP_SHARED, dev->fd,
                        (off_t)dreq.out.gpu_va);
         if (p != MAP_FAILED) {
            g->dvs = p;
            kbase_mem_count(PAN_KMOD_KBASE_MEM_QUEUE, KBASE_DVS_PAGES * 4096, true);
            gc.in.dvs_buf = (uint64_t)(uintptr_t)p | 6;
         }
      }
   }
   int ret;
   if (PAN_ARCH_MAJOR(dev->props.gpu_id) == 15) {
      ret = pan_kmod_ioctl(dev->fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE, &gc);
      g->handle = gc.out.group_handle;
   } else {
      /* Nothing that only the newer layout has is set here. */
      union kbase_ioctl_cs_queue_group_create_1_18 old = {
         .in = {
            .tiler_mask = gc.in.tiler_mask,
            .fragment_mask = gc.in.fragment_mask,
            .compute_mask = gc.in.compute_mask,
            .cs_min = gc.in.cs_min,
            .priority = gc.in.priority,
            .tiler_max = gc.in.tiler_max,
            .fragment_max = gc.in.fragment_max,
            .compute_max = gc.in.compute_max,
         },
      };
      ret = pan_kmod_ioctl(dev->fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18, &old);
      g->handle = old.out.group_handle;
   }
   if (ret) {
      mesa_loge("kbase: CS_QUEUE_GROUP_CREATE failed (err=%d)", errno);
      goto err_free_seq;
   }

   for (unsigned q = 0; q < nr_rings; q++) {
      struct kbase_csf_ring *r = &g->ring[q];
      /* GPU-uncached, as panthor maps its rings: the CPU writes them while the GPU runs them,
       * so no ring line may be served stale from the GPU's L2. See also the cache line padding
       * in pan_kmod_kbase_csf_submit. */
      r->cpu = kbase_csf_alloc(kdev, KBASE_CSF_RING_SIZE,
                               0xfull | BASE_MEM_SAME_VA | BASE_MEM_UNCACHED_GPU, &r->va);
      if (!r->cpu)
         goto err_term;
      memset(r->cpu, 0, KBASE_CSF_RING_SIZE);

      const uint8_t prio = (debug_get_option_kbase_queue_prio() >> (4 * q)) & 0xf;
      struct kbase_ioctl_cs_queue_register reg = {
         .buffer_gpu_addr = r->va,
         .buffer_size = KBASE_CSF_RING_SIZE,
         .priority = prio ? prio : 1,
      };
      union kbase_ioctl_cs_queue_bind bind = {
         .in = {.buffer_gpu_addr = r->va, .group_handle = g->handle, .csi_index = q},
      };
      if (pan_kmod_ioctl(dev->fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &reg) ||
          pan_kmod_ioctl(dev->fd, KBASE_IOCTL_CS_QUEUE_BIND, &bind)) {
         mesa_loge("kbase: queue %u register/bind failed (err=%d)", q, errno);
         goto err_term;
      }
      r->io = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, dev->fd,
                   (off_t)bind.out.mmap_handle);
      if (r->io == MAP_FAILED) {
         r->io = NULL;
         mesa_loge("kbase: queue %u user IO pages could not be mapped (err=%d)", q, errno);
         goto err_term;
      }
      /* Page 0 is the doorbell, 1 the input page, 2 the output page. */
      r->input = (volatile uint64_t *)((uint8_t *)r->io + 4096);
      r->output = (volatile const uint64_t *)((uint8_t *)r->io + 2 * 4096);
   }

   /* PanVK's streams assume every CS register starts at zero (its subqueue seqno registers
    * are compared against sync objects initialised to 1). Nothing guarantees that for a kbase
    * queue, so the first thing each ring does is zero them all. */
   for (unsigned q = 0; q < nr_rings; q++) {
      struct kbase_csf_ring *r = &g->ring[q];
      for (unsigned reg = 0; reg < kdev->csif.cs_reg_count; reg += 2)
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (uint64_t)reg << 48));
   }

   pthread_mutex_lock(&c->lock);
   list_addtail(&g->link, &c->groups);
   if (!c->thread_started) {
      if (pthread_create(&c->thread, NULL, kbase_csf_thread, kdev) == 0)
         c->thread_started = true;
      else
         mesa_loge("kbase: could not start the CSF event thread");
   }
   pthread_mutex_unlock(&c->lock);
   if (!c->thread_started) {
      pthread_mutex_lock(&c->lock);
      list_del(&g->link);
      pthread_mutex_unlock(&c->lock);
      goto err_term;
   }
   return g;

err_term:
   for (unsigned q = 0; q < nr_rings; q++) {
      struct kbase_csf_ring *r = &g->ring[q];
      if (r->io)
         munmap(r->io, 3 * 4096);
   }
   {
      struct kbase_ioctl_cs_queue_group_term t = {.group_handle = g->handle};
      pan_kmod_ioctl(dev->fd, KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &t);
   }
   for (unsigned q = 0; q < nr_rings; q++) {
      struct kbase_csf_ring *r = &g->ring[q];
      if (r->cpu) {
         struct kbase_ioctl_cs_queue_addr a = {.buffer_gpu_addr = r->va};
         pan_kmod_ioctl(dev->fd, KBASE_IOCTL_CS_QUEUE_TERMINATE, &a);
         kbase_csf_free(r->cpu, KBASE_CSF_RING_SIZE);
      }
   }
err_free_seq:
   if (g->dvs)
      kbase_csf_free(g->dvs, KBASE_DVS_PAGES * 4096);
   kbase_csf_free((void *)g->seqno, KBASE_CSF_SEQNO_SIZE);
err_free:
   if (g->awake_cpu)
      kbase_csf_free(g->awake_cpu, 4096);
   free(g);
   return NULL;
}

void
pan_kmod_kbase_csf_group_destroy(struct pan_kmod_kbase_csf_group *g)
{
   if (!g)
      return;

   struct kbase_kmod_dev *kdev = g->kdev;
   struct kbase_csf_dev *c = kdev->csfq;

   /* Whatever is still in flight completes (or the group faults) before the rings go. */
   struct timespec now;
   clock_gettime(CLOCK_MONOTONIC, &now);
   pan_kmod_kbase_csf_wait(g, 0, (int64_t)now.tv_sec * 1000000000ll + now.tv_nsec +
                                    5000000000ll);

   pthread_mutex_lock(&c->lock);
   list_del(&g->link);
   pthread_mutex_unlock(&c->lock);

   struct kbase_ioctl_cs_queue_group_term t = {.group_handle = g->handle};
   pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &t);
   for (unsigned q = 0; q < g->nr_queues + (g->awake_q ? 1 : 0); q++) {
      struct kbase_csf_ring *r = &g->ring[q];
      munmap(r->io, 3 * 4096);
      struct kbase_ioctl_cs_queue_addr a = {.buffer_gpu_addr = r->va};
      pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_CS_QUEUE_TERMINATE, &a);
      kbase_csf_free(r->cpu, KBASE_CSF_RING_SIZE);
   }
   if (g->kcpu_wait_created) {
      struct kbase_ioctl_kcpu_queue_delete del = {.id = g->kcpu_wait_id};
      pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_KCPU_QUEUE_DELETE, &del);
   }
   if (g->dvs)
      kbase_csf_free(g->dvs, KBASE_DVS_PAGES * 4096);
   kbase_csf_free((void *)g->seqno, KBASE_CSF_SEQNO_SIZE);
   if (g->awake_cpu)
      kbase_csf_free(g->awake_cpu, 4096);
   free(g);
}

bool
pan_kmod_kbase_csf_tiler_heap_create(struct pan_kmod_dev *dev, uint32_t chunk_size,
                                     uint32_t initial_chunks, uint32_t max_chunks,
                                     uint16_t target_in_flight, uint64_t *heap_ctx_va,
                                     uint64_t *first_chunk_va)
{
   union kbase_ioctl_cs_tiler_heap_init req = {
      .in = {
         .chunk_size = chunk_size,
         .initial_chunks = initial_chunks,
         .max_chunks = max_chunks,
         .target_in_flight = target_in_flight,
      },
   };
   if (pan_kmod_ioctl(dev->fd, KBASE_IOCTL_CS_TILER_HEAP_INIT, &req)) {
      mesa_loge("kbase: CS_TILER_HEAP_INIT failed (err=%d)", errno);
      return false;
   }
   *heap_ctx_va = req.out.gpu_heap_va;
   *first_chunk_va = req.out.first_chunk_va;
   struct kbase_mem_heap *h = pan_kmod_kbase_mem_ledger() ? malloc(sizeof(*h)) : NULL;
   if (h) {
      *h = (struct kbase_mem_heap){
         .dev = dev,
         .ctx_va = req.out.gpu_heap_va,
         .first_chunk = req.out.first_chunk_va,
         .chunk_size = chunk_size,
      };
      simple_mtx_lock(&kb_mem.lock);
      list_addtail(&h->link, &kb_mem.heaps);
      simple_mtx_unlock(&kb_mem.lock);
   }
   return true;
}

void
pan_kmod_kbase_csf_tiler_heap_destroy(struct pan_kmod_dev *dev, uint64_t heap_ctx_va)
{
   if (pan_kmod_kbase_mem_ledger()) {
      simple_mtx_lock(&kb_mem.lock);
      list_for_each_entry_safe(struct kbase_mem_heap, h, &kb_mem.heaps, link) {
         if (h->dev == dev && h->ctx_va == heap_ctx_va) {
            list_del(&h->link);
            free(h);
         }
      }
      simple_mtx_unlock(&kb_mem.lock);
   }
   struct kbase_ioctl_cs_tiler_heap_term req = {.gpu_heap_va = heap_ctx_va};
   if (pan_kmod_ioctl(dev->fd, KBASE_IOCTL_CS_TILER_HEAP_TERM, &req))
      mesa_loge("kbase: CS_TILER_HEAP_TERM failed (err=%d)", errno);
}

/* Room for `bytes` more in the ring: waits for the firmware's CS_EXTRACT to move on. */
static bool
kbase_csf_ring_reserve(struct pan_kmod_kbase_csf_group *g, struct kbase_csf_ring *r,
                       unsigned bytes)
{
   for (unsigned spins = 0; r->insert + bytes - r->output[0] > KBASE_CSF_RING_SIZE; spins++) {
      if (g->faulted)
         return false;
      if (spins > 200000) {
         mesa_loge("kbase: a ring stayed full for 10 s (insert %" PRIu64 ", extract %" PRIu64 ")",
                   r->insert, (uint64_t)r->output[0]);
         return false;
      }
      usleep(50);
   }
   return true;
}

static void
kbase_csf_emit(struct kbase_csf_ring *r, uint64_t ins)
{
   r->cpu[(r->insert / 8) % (KBASE_CSF_RING_SIZE / 8)] = ins;
   r->insert += 8;
}

/* worked: the queues that ran something in this submission. The others skip the cache flush
 * unless kb_idle_flush (PANVK_KBASE_IDLE_FLUSH) asks for it: whatever they wrote was flushed
 * behind their own last work. */
static bool
kbase_csf_signal_queues(struct pan_kmod_kbase_csf_group *g, uint32_t mask, uint32_t slot,
                        uint64_t *target, uint32_t worked)
{
   const int idle_flush = __atomic_load_n(&kb_idle_flush, __ATOMIC_RELAXED);
   unsigned skipped = 0;

   const unsigned K = g->kdev->csif.cs_reg_count - 4;
   const uint64_t A = (uint64_t)K, V = (uint64_t)K + 2;

   u_foreach_bit(q, mask) {
      struct kbase_csf_ring *r = &g->ring[q];
      /* After a fault the firmware skips everything up to the next ERROR_BARRIER, so a signal
       * before it never lands and the submission would never complete. The barrier goes before the
       * signal. */
      if (!kbase_csf_ring_reserve(g, r, (16 + (slot ? 8 : 0)) * 8))
         return false;
      if (idle_flush == 1 || (idle_flush != 2 && (worked & BITFIELD_BIT(q)))) {
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE32, V << 48));
         const int64_t fm = debug_get_option_kbase_flush_mode();
         const uint64_t mode = fm == 1 ? ((1u << 4) | 1u)
                             : fm == 2 ? ((3u << 4) | 3u)
                                       : ((2u << 8) | (3u << 4) | 3u);
         kbase_csf_emit(r, cs_ins(CS_OP_FLUSH_CACHE2,
                                  (V << 40) | (0xffffull << 16) | mode));
         kbase_csf_emit(r, cs_ins(CS_OP_WAIT, 0xffffull << 16));
      } else {
         skipped++;
      }
      if (unlikely(slot)) {
         const unsigned at = KBASE_CSF_STAMP(slot, q, true);

         kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (A << 48) | (g->seq_va + at * 8)));
         kbase_csf_emit(r, cs_ins(CS_OP_STORE_STATE, A << 40));
      }
      kbase_csf_emit(r, cs_ins(CS_OP_ERROR_BARRIER, 0));
      kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (A << 48) | (g->seq_va + q * 64)));
      kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (V << 48) | 1));
      kbase_csf_emit(r, cs_ins(CS_OP_SYNC_ADD64, (A << 40) | (V << 32) | 1u)); /* propagate */
      kbase_csf_emit(r, cs_ins(CS_OP_WAIT, 0));
      /* Up to the next cache line with NOPs, as panthor pads its jobs: the command frontend's
       * prefetcher reads whole 64-byte lines, and the part of a line written after it read the
       * line is never seen. Measured on the Mali-G720: a submission whose first instructions
       * shared a line with the previous one's end ran without its CALLs (the subqueue sync
       * objects skipped the frame), and the next one then waited forever for it. */
      while (r->insert % 64)
         kbase_csf_emit(r, 0);
      r->signals++;
      if (target)
         target[q] = r->signals;
   }
   __atomic_fetch_add(&kb_lat[PAN_KMOD_KBASE_LAT_IDLE_FLUSH_SKIPS], skipped, __ATOMIC_RELAXED);

   return true;
}

static bool
kbase_csf_kcpu_enqueue(struct kbase_kmod_dev *kdev, uint8_t id, const struct base_kcpu_command *cmd)
{
   struct kbase_ioctl_kcpu_queue_enqueue enq = {
      .addr = (uintptr_t)cmd, .nr_commands = 1, .id = id};
   return !pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_KCPU_QUEUE_ENQUEUE, &enq);
}

unsigned
pan_kmod_kbase_csf_wait_foreign(struct pan_kmod_kbase_csf_group *g, uint32_t *handles,
                                unsigned count)
{
   if (!debug_get_option_kbase_gpu_wait())
      return count;

   /* What has a sync file can be waited for by the kernel; the others stay with the caller. */
   int fds[16];
   uint32_t of[16];
   unsigned nr = 0, left = 0;
   pthread_mutex_lock(&ks_lock);
   for (unsigned i = 0; i < count; i++) {
      const struct ks_obj *o = ks_get(handles[i]);
      if (o && o->state == KS_SIGNALED)
         continue;
      if (o && o->state == KS_SUBMITTED && o->fd >= 0 && nr < ARRAY_SIZE(fds)) {
         struct pollfd pfd = {.fd = o->fd, .events = POLLIN};
         if (poll(&pfd, 1, 0) > 0)
            continue;
         const int fd = dup(o->fd);
         if (fd >= 0) {
            of[nr] = handles[i];
            fds[nr++] = fd;
            continue;
         }
      }
      handles[left++] = handles[i];
   }
   pthread_mutex_unlock(&ks_lock);
   if (!nr)
      return left;

   /* The kernel runs the commands of a queue in order: when the last of the fences has signaled,
    * it writes the seqno and has the firmware look at it again. The barrier keeps an error of
    * somebody else's work from becoming ours. */
   struct kbase_kmod_dev *kdev = g->kdev;
   if (!g->kcpu_wait_created) {
      struct kbase_ioctl_kcpu_queue_new nq = {0};
      if (!pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_KCPU_QUEUE_CREATE, &nq)) {
         g->kcpu_wait_id = nq.id;
         g->kcpu_wait_created = true;
      }
   }
   bool ok = g->kcpu_wait_created;
   for (unsigned i = 0; ok && i < nr; i++) {
      struct base_fence fence = {.basep = {.fd = fds[i], .stream_fd = -1}};
      const struct base_kcpu_command wait = {.type = BASE_KCPU_COMMAND_TYPE_FENCE_WAIT,
                                             .info.fence = {.fence = (uintptr_t)&fence}};
      ok = kbase_csf_kcpu_enqueue(kdev, g->kcpu_wait_id, &wait);
   }
   if (ok) {
      const struct base_cqs_set_operation_info set = {
         .addr = g->seq_va + KBASE_CSF_FOREIGN_SEQNO * 8,
         .val = g->foreign_next + 1,
         .operation = 1,
         .data_type = 1,
      };
      const struct base_kcpu_command cmds[2] = {
         {.type = BASE_KCPU_COMMAND_TYPE_ERROR_BARRIER},
         {.type = BASE_KCPU_COMMAND_TYPE_CQS_SET_OPERATION,
          .info.cqs_set_operation = {.objs = (uintptr_t)&set, .nr_objs = 1}},
      };
      ok = kbase_csf_kcpu_enqueue(kdev, g->kcpu_wait_id, &cmds[0]) &&
           kbase_csf_kcpu_enqueue(kdev, g->kcpu_wait_id, &cmds[1]);
   }
   if (ok) {
      g->foreign_wait = ++g->foreign_next;
   } else {
      static bool said;
      if (!said)
         mesa_logw("kbase: the GPU cannot wait for a sync file (err=%d), the CPU does", errno);
      said = true;
      /* A set that did get through later writes a value nobody waits for. */
      g->foreign_next++;
      for (unsigned i = 0; i < nr; i++)
         handles[left++] = of[i];
   }
   for (unsigned i = 0; i < nr; i++)
      close(fds[i]);
   return left;
}

uint64_t
pan_kmod_kbase_csf_submit(struct pan_kmod_kbase_csf_group *g,
                          const struct pan_kmod_kbase_cs_call *calls, unsigned nr_calls,
                          uint32_t signal_queue_mask, uint64_t wait_seq, bool fence_next,
                          pan_kmod_kbase_done_cb done, void *data)
{
   struct kbase_kmod_dev *kdev = g->kdev;
   struct kbase_csf_dev *c = kdev->csfq;
   const unsigned K = kdev->csif.cs_reg_count - 4;
   const uint64_t A = (uint64_t)K, V = (uint64_t)K + 2;

   uint32_t mask = signal_queue_mask;
   for (unsigned i = 0; i < nr_calls; i++)
      mask |= BITFIELD_BIT(calls[i].queue);
   mask &= BITFIELD_MASK(g->nr_queues);

   pthread_mutex_lock(&c->lock);
   while (g->nr_subs == KBASE_CSF_MAX_SUBS && !g->faulted)
      pthread_cond_wait(&c->cond, &c->lock);
   const bool faulted = g->faulted;
   const uint32_t slot = debug_get_option_kbase_g2_diagnostics() &&
                               g->nr_subs < KBASE_CSF_STAMP_SLOTS
                            ? g->next_seq % KBASE_CSF_STAMP_SLOTS + 1
                            : 0;
   uint32_t stamped = 0;
   /* The submission to wait for, if it is still pending: every queue it signals. */
   uint32_t wait_mask = 0;
   uint64_t wait_target[PAN_KMOD_KBASE_CSF_MAX_QUEUES];
   for (unsigned i = 0; wait_seq && i < g->nr_subs; i++) {
      const struct kbase_csf_sub *ws = &g->subs[(g->first_sub + i) % KBASE_CSF_MAX_SUBS];
      if (ws->seq == wait_seq) {
         wait_mask = ws->mask;
         memcpy(wait_target, ws->target, sizeof(wait_target));
      }
   }
   pthread_mutex_unlock(&c->lock);
   if (faulted || !mask)
      return 0;

   if (unlikely(slot)) {
      u_foreach_bit(q, mask) {
         struct kbase_csf_ring *r = &g->ring[q];
         const unsigned at = KBASE_CSF_STAMP2(slot, q, false);

         if (!kbase_csf_ring_reserve(g, r, 2 * 8))
            return 0;
         g->seqno[at] = 0;
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (A << 48) | (g->seq_va + at * 8)));
         kbase_csf_emit(r, cs_ins(CS_OP_STORE_STATE, A << 40));
      }
   }

   /* Same-group semaphore waits, on the GPU: each queue of this submission first waits until
    * every queue of the waited one has signaled. */
   if (wait_mask) {
      u_foreach_bit(q, mask) {
         struct kbase_csf_ring *r = &g->ring[q];
         if (!kbase_csf_ring_reserve(g, r, 3 * 8 * PAN_KMOD_KBASE_CSF_MAX_QUEUES))
            return 0;
         u_foreach_bit(w, wait_mask) {
            kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (A << 48) | (g->seq_va + w * 64)));
            kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (V << 48) | (wait_target[w] - 1)));
            kbase_csf_emit(r, cs_ins(CS_OP_SYNC_WAIT64, (A << 40) | (V << 32) | (1u << 28)));
         }
      }
   }

   const bool foreign = g->foreign_wait != 0;
   if (foreign) {
      u_foreach_bit(q, mask) {
         struct kbase_csf_ring *r = &g->ring[q];
         if (!kbase_csf_ring_reserve(g, r, 3 * 8))
            return 0;
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE48,
                                  (A << 48) | (g->seq_va + KBASE_CSF_FOREIGN_SEQNO * 8)));
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (V << 48) | (g->foreign_wait - 1)));
         kbase_csf_emit(r, cs_ins(CS_OP_SYNC_WAIT64, (A << 40) | (V << 32) | (1u << 28)));
      }
      g->foreign_wait = 0;
   }

   if (unlikely(slot)) {
      u_foreach_bit(q, mask) {
         struct kbase_csf_ring *r = &g->ring[q];
         const unsigned at = KBASE_CSF_STAMP2(slot, q, true);

         if (!kbase_csf_ring_reserve(g, r, 2 * 8))
            return 0;
         g->seqno[at] = 0;
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (A << 48) | (g->seq_va + at * 8)));
         kbase_csf_emit(r, cs_ins(CS_OP_STORE_STATE, A << 40));
      }
   }

   /* Behind a foreign wait always flush: one that starts between now and the end of the wait
    * says nothing about what was written by then. */
   uint32_t flush_id = 0;
   for (unsigned i = 0; !foreign && i < nr_calls; i++) {
      if (calls[i].size && calls[i].flush) {
         flush_id = kbase_csf_flush_id(c);
         break;
      }
   }

   /* The rings are only written from here, one submission at a time per group: the caller
    * (a vk_queue) serialises submissions. */
   uint32_t worked = 0;
   for (unsigned i = 0; i < nr_calls; i++) {
      /* Signals in the middle keep their flushes. */
      if (calls[i].signal_before && !kbase_csf_signal_queues(g, mask, 0, NULL, mask))
         return 0;
      if (!calls[i].size)
         continue;
      worked |= BITFIELD_BIT(calls[i].queue);
      struct kbase_csf_ring *r = &g->ring[calls[i].queue];
      if (!kbase_csf_ring_reserve(g, r, (3 * PAN_KMOD_KBASE_CSF_MAX_QUEUES + 8) * 8))
         return 0;
      u_foreach_bit(w, calls[i].wait_queues & BITFIELD_MASK(g->nr_queues)) {
         if (!g->ring[w].signals)
            continue;
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (A << 48) | (g->seq_va + w * 64)));
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (V << 48) | (g->ring[w].signals - 1)));
         kbase_csf_emit(r, cs_ins(CS_OP_SYNC_WAIT64, (A << 40) | (V << 32) | (1u << 28)));
      }
      if (calls[i].flush) {
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE32, (V << 48) | flush_id));
         kbase_csf_emit(r, cs_ins(CS_OP_FLUSH_CACHE2, (V << 40) | (0xffffull << 16) |
                                                         ((2u << 8) | (3u << 4) | 3u)));
         kbase_csf_emit(r, cs_ins(CS_OP_WAIT, 0xffffull << 16));
      }
      if (unlikely(slot) && !(stamped & BITFIELD_BIT(calls[i].queue))) {
         const unsigned at = KBASE_CSF_STAMP(slot, calls[i].queue, false);

         stamped |= BITFIELD_BIT(calls[i].queue);
         g->seqno[at] = 0;
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (A << 48) | (g->seq_va + at * 8)));
         kbase_csf_emit(r, cs_ins(CS_OP_STORE_STATE, A << 40));
      }
      kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (A << 48) | calls[i].addr));
      kbase_csf_emit(r, cs_ins(CS_OP_MOVE32, (V << 48) | calls[i].size));
      kbase_csf_emit(r, cs_ins(CS_OP_CALL, (A << 40) | (V << 32)));
   }

   struct kbase_csf_sub sub = {.mask = mask, .fence_fd = -1, .done = done, .data = data,
                               .stamped = stamped, .slot = slot};
   if (!kbase_csf_signal_queues(g, mask, slot, sub.target, worked))
      return 0;

   /* Keep-awake: behind every queue this submission signals, a loop on the extra queue. Never
    * waits for room in its ring: a full one skips the loop. */
   uint32_t awake = 0;
   const uint32_t gen = g->awake_gen + 1;
   const uint32_t awake_us = g->awake_q ? __atomic_load_n(&kb_awake_us, __ATOMIC_RELAXED) : 0;
   if (awake_us) {
      struct kbase_csf_ring *r = &g->ring[g->awake_q];

      if (r->insert + (3 * PAN_KMOD_KBASE_CSF_MAX_QUEUES + 8) * 8 + 64 - r->output[0] <=
          KBASE_CSF_RING_SIZE) {
         const uint32_t ticks = MIN2((uint64_t)awake_us * g->awake_hz / 1000000, INT32_MAX);

         u_foreach_bit(q, mask) {
            kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (A << 48) | (g->seq_va + q * 64)));
            kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (V << 48) | (sub.target[q] - 1)));
            kbase_csf_emit(r, cs_ins(CS_OP_SYNC_WAIT64, (A << 40) | (V << 32) | (1u << 28)));
         }
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (4ull << 48) | (g->seq_va + KBASE_CSF_AWAKE_SEQNO * 8)));
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE32, (0ull << 48) | ticks));
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE32, (6ull << 48) | (ticks + 1u)));
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE32, (7ull << 48) | gen));
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE48, (A << 48) | g->awake_va));
         kbase_csf_emit(r, cs_ins(CS_OP_MOVE32, (V << 48) | (KBASE_CSF_AWAKE_LEN * 8)));
         kbase_csf_emit(r, cs_ins(CS_OP_CALL, (A << 40) | (V << 32)));
         while (r->insert % 64)
            kbase_csf_emit(r, 0);
         awake = BITFIELD_BIT(g->awake_q);
         __atomic_fetch_add(&kb_lat[PAN_KMOD_KBASE_LAT_AWAKE_SUBS], 1, __ATOMIC_RELAXED);
      } else {
         __atomic_fetch_add(&kb_lat[PAN_KMOD_KBASE_LAT_AWAKE_SKIPS], 1, __ATOMIC_RELAXED);
      }
   }
   if (g->awake_q) {
      const uint64_t st = g->seqno[KBASE_CSF_AWAKE_SEQNO + 2];
      const uint32_t ticks = (uint32_t)st - (uint32_t)g->awake_prev;
      const uint32_t runs = (uint32_t)(st >> 32) - (uint32_t)(g->awake_prev >> 32);

      g->awake_prev = st;
      __atomic_fetch_add(&kb_lat[PAN_KMOD_KBASE_LAT_AWAKE_RUNS], runs, __ATOMIC_RELAXED);
      __atomic_fetch_add(&kb_lat[PAN_KMOD_KBASE_LAT_AWAKE_NS],
                         ticks * 1000000000ull / g->awake_hz, __ATOMIC_RELAXED);
   }

   pthread_mutex_lock(&c->lock);
   sub.seq = g->next_seq++;
   if (unlikely(slot)) {
      sub.wake = __atomic_load_n(&kb_last_wake, __ATOMIC_RELAXED);
      sub.kick = kb_counter();
   }
   /* The event thread only watches the oldest submission of a group, and looks for the next one by
    * itself after that. If a sync file is to come, it is woken when that is there. */
   const bool wake = !g->nr_subs && !fence_next;
   g->subs[(g->first_sub + g->nr_subs) % KBASE_CSF_MAX_SUBS] = sub;
   g->nr_subs++;
   const int64_t lost = kbase_csf_test_lost();
   if (unlikely(lost && sub.seq == (uint64_t)llabs(lost)))
      g->test_lost_at = ks_now() + 200000000ull;
   const bool withheld = g->test_lost_at != 0;
   pthread_mutex_unlock(&c->lock);
   if (unlikely(withheld)) {
      kbase_csf_wake(c);
      return sub.seq;
   }

   /* The loop behind the previous submission ends once it sees this. */
   if (g->awake_q) {
      g->awake_gen = gen;
      g->seqno[KBASE_CSF_AWAKE_SEQNO + 1] = gen;
   }
   __sync_synchronize();
   u_foreach_bit(q, mask | awake) {
      struct kbase_csf_ring *r = &g->ring[q];
      r->input[0] = r->insert;
   }
   kbase_csf_notify(g, mask | awake);
   if (wake)
      kbase_csf_wake(c);
   return sub.seq;
}

bool
pan_kmod_kbase_csf_wait(struct pan_kmod_kbase_csf_group *g, uint64_t seq, int64_t abs_timeout_ns)
{
   struct kbase_csf_dev *c = g->kdev->csfq;
   bool done = false;

   uint64_t slept_from = 0;

   pthread_mutex_lock(&c->lock);
   if (!seq)
      seq = g->next_seq - 1;
   for (;;) {
      if (g->done_seq >= seq) {
         done = true;
         if (slept_from) {
            kb_lat_add(PAN_KMOD_KBASE_LAT_CSFWAITS, PAN_KMOD_KBASE_LAT_CSFWAIT_NS, -1,
                       ks_now() - slept_from);
            kb_woke();
         }
         break;
      }
      if (!slept_from && debug_get_option_kbase_g2_diagnostics())
         slept_from = ks_now();
      if (abs_timeout_ns == INT64_MAX) {
         pthread_cond_wait(&c->cond, &c->lock);
         continue;
      }
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      if ((int64_t)now.tv_sec * 1000000000ll + now.tv_nsec >= abs_timeout_ns)
         break;
      const struct timespec until = {.tv_sec = abs_timeout_ns / 1000000000ll,
                                     .tv_nsec = abs_timeout_ns % 1000000000ll};
      pthread_cond_timedwait(&c->cond, &c->lock, &until);
   }
   pthread_mutex_unlock(&c->lock);
   return done;
}

void
pan_kmod_kbase_csf_wait_idle(struct pan_kmod_dev *dev)
{
   struct kbase_kmod_dev *kdev = container_of(dev, struct kbase_kmod_dev, base);
   struct kbase_csf_dev *c = kdev->csfq;
   if (!c)
      return;

   pthread_mutex_lock(&c->lock);
   list_for_each_entry(struct pan_kmod_kbase_csf_group, g, &c->groups, link) {
      const uint64_t seq = g->next_seq - 1;
      while (g->done_seq < seq)
         pthread_cond_wait(&c->cond, &c->lock);
   }
   pthread_mutex_unlock(&c->lock);
}

uint64_t
pan_kmod_kbase_csf_done_seq(struct pan_kmod_kbase_csf_group *g)
{
   struct kbase_csf_dev *c = g->kdev->csfq;
   pthread_mutex_lock(&c->lock);
   const uint64_t seq = g->done_seq;
   pthread_mutex_unlock(&c->lock);
   return seq;
}

uint64_t
pan_kmod_kbase_csf_pending_seq(struct pan_kmod_kbase_csf_group *g)
{
   struct kbase_csf_dev *c = g->kdev->csfq;
   pthread_mutex_lock(&c->lock);
   const uint64_t last = g->next_seq - 1;
   const uint64_t seq = g->done_seq < last ? last : 0;
   pthread_mutex_unlock(&c->lock);
   return seq;
}

static int
kbase_csf_fence_fd(struct pan_kmod_kbase_csf_group *g, uint64_t seq, bool frame)
{
   struct kbase_kmod_dev *kdev = g->kdev;
   struct kbase_csf_dev *c = kdev->csfq;
   struct base_cqs_wait_operation_info objs[PAN_KMOD_KBASE_CSF_MAX_QUEUES];
   unsigned nr_objs = 0;

   pthread_mutex_lock(&c->lock);
   if (!c->kcpu_created) {
      struct kbase_ioctl_kcpu_queue_new nq = {0};
      if (pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_KCPU_QUEUE_CREATE, &nq)) {
         pthread_mutex_unlock(&c->lock);
         mesa_loge("kbase: KCPU_QUEUE_CREATE failed (err=%d)", errno);
         kbase_csf_wake(c);
         return -1;
      }
      c->kcpu_id = nq.id;
      c->kcpu_created = true;
   }
   /* Still pending? Then wait for every queue it signals to pass its target. */
   for (unsigned i = 0; i < g->nr_subs; i++) {
      const struct kbase_csf_sub *sub = &g->subs[(g->first_sub + i) % KBASE_CSF_MAX_SUBS];
      if (sub->seq != seq)
         continue;
      u_foreach_bit(q, sub->mask) {
         objs[nr_objs++] = (struct base_cqs_wait_operation_info){
            .addr = g->seq_va + q * 64,
            .val = sub->target[q] - 1,
            .operation = 1,
            .data_type = 1,
         };
      }
   }
   const uint8_t kcpu_id = c->kcpu_id;
   pthread_mutex_unlock(&c->lock);
   if (!nr_objs) {
      if (debug_get_option_kbase_g2_diagnostics() && getenv("KBASE_FENCE_DEBUG"))
         mesa_logi("kbase fence: seq %" PRIu64 " done already", seq);
      return -1; /* done already */
   }

   struct base_fence fence = {.basep = {.fd = -1, .stream_fd = -1, .fence_signal = frame}};
   struct base_kcpu_command cmds[2] = {
      {.type = BASE_KCPU_COMMAND_TYPE_CQS_WAIT_OPERATION,
       .info.cqs_wait_operation = {.objs = (uintptr_t)objs, .nr_objs = nr_objs}},
      {.type = BASE_KCPU_COMMAND_TYPE_FENCE_SIGNAL, .info.fence = {.fence = (uintptr_t)&fence}},
   };
   /* One command per enqueue: this kernel refuses more (EINVAL). */
   for (unsigned i = 0; i < 2; i++) {
      struct kbase_ioctl_kcpu_queue_enqueue enq = {
         .addr = (uintptr_t)&cmds[i], .nr_commands = 1, .id = kcpu_id};
      if (pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_KCPU_QUEUE_ENQUEUE, &enq)) {
         mesa_loge("kbase: KCPU_QUEUE_ENQUEUE failed (err=%d)", errno);
         kbase_csf_wake(c);
         return -1;
      }
   }
   if (debug_get_option_kbase_g2_diagnostics() && getenv("KBASE_FENCE_DEBUG"))
      mesa_logi("kbase fence: seq %" PRIu64 " objs %u fd %d", seq, nr_objs, fence.basep.fd);
   /* Also without a sync file after all: nobody told the event thread of the submission yet. */
   bool wake = false;
   pthread_mutex_lock(&c->lock);
   for (unsigned i = 0; i < g->nr_subs; i++) {
      struct kbase_csf_sub *s = &g->subs[(g->first_sub + i) % KBASE_CSF_MAX_SUBS];
      if (s->seq == seq && s->fence_fd < 0) {
         if (fence.basep.fd >= 0)
            s->fence_fd = dup(fence.basep.fd);
         wake = i == 0;
         break;
      }
   }
   pthread_mutex_unlock(&c->lock);
   if (wake)
      kbase_csf_wake(c);
   return fence.basep.fd;
}

int
pan_kmod_kbase_csf_fence_fd(struct pan_kmod_kbase_csf_group *g, uint64_t seq)
{
   return kbase_csf_fence_fd(g, seq, debug_get_option_kbase_frame_fence() == 2);
}

/* A flagged fence signaled at once, on the KCPU queue kept for it. */
static int
kbase_done_frame_fence_fd(void)
{
   struct kbase_csf_dev *c = ks_frame_csf;
   if (!c)
      return -1;
   struct kbase_kmod_dev *kdev = c->kdev;
   pthread_mutex_lock(&c->lock);
   if (!c->kcpu_done_created) {
      struct kbase_ioctl_kcpu_queue_new nq = {0};
      if (pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_KCPU_QUEUE_CREATE, &nq)) {
         pthread_mutex_unlock(&c->lock);
         return -1;
      }
      c->kcpu_done_id = nq.id;
      c->kcpu_done_created = true;
   }
   const uint8_t id = c->kcpu_done_id;
   pthread_mutex_unlock(&c->lock);
   struct base_fence fence = {.basep = {.fd = -1, .stream_fd = -1, .fence_signal = 1}};
   struct base_kcpu_command cmd = {.type = BASE_KCPU_COMMAND_TYPE_FENCE_SIGNAL,
                                   .info.fence = {.fence = (uintptr_t)&fence}};
   struct kbase_ioctl_kcpu_queue_enqueue enq = {.addr = (uintptr_t)&cmd, .nr_commands = 1, .id = id};
   if (pan_kmod_ioctl(kdev->base.fd, KBASE_IOCTL_KCPU_QUEUE_ENQUEUE, &enq))
      return -1;
   return fence.basep.fd;
}

int
pan_kmod_kbase_sync_frame_fence_fd(const uint32_t *handles, unsigned count)
{
   if (debug_get_option_kbase_frame_fence() != 1)
      return -1;
   struct pan_kmod_kbase_csf_group *g = NULL;
   uint64_t seq = 0;
   bool all_done = true;
   pthread_mutex_lock(&ks_lock);
   for (unsigned i = 0; i < count; i++) {
      const struct ks_obj *o = ks_get(handles[i]);
      if (o && o->state == KS_SIGNALED)
         continue;
      all_done = false;
      if (!o || o->state != KS_SUBMITTED || !o->csf_group || (g && o->csf_group != g)) {
         /* Pending on something a fence of one group's submission does not stand for (an
          * imported sync file, another group, not submitted yet): the caller keeps the sync
          * file that waits for all of it. */
         seq = 0;
         break;
      }
      g = (struct pan_kmod_kbase_csf_group *)o->csf_group;
      seq = MAX2(seq, o->csf_seq);
   }
   pthread_mutex_unlock(&ks_lock);
   int fd = seq ? kbase_csf_fence_fd(g, seq, true) : -1;
   /* Every wait finished already (or none): a flagged fence that is signaled at once. A failed
    * enqueue leaves the frame its own fence. */
   if (fd < 0 && all_done && debug_get_option_kbase_frame_fence_done())
      fd = kbase_done_frame_fence_fd();
   return fd;
}

bool
pan_kmod_kbase_csf_group_faulted(const struct pan_kmod_kbase_csf_group *g)
{
   return g->faulted;
}


static uint64_t
kbase_kmod_query_timestamp(const struct pan_kmod_dev *dev)
{
#if defined(__aarch64__)
   uint64_t v;
   __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v) : : "memory");
   return v;
#else
   return 0;
#endif
}

/* Cache maintenance of WB_MMAP mappings is done from userspace (pan_kmod_queue_bo_map_sync), so
 * nothing is ever queued for the kernel. */
static int
kbase_kmod_flush_bo_map_syncs(struct pan_kmod_dev *dev)
{
   return 0;
}

const struct pan_kmod_ops kbase_kmod_ops = {
   .dev_create = kbase_kmod_dev_create,
   .dev_destroy = kbase_kmod_dev_destroy,
   .dev_query_user_va_range = kbase_kmod_dev_query_user_va_range,
   .bo_alloc = kbase_kmod_bo_alloc,
   .bo_free = kbase_kmod_bo_free,
   .bo_import = kbase_kmod_bo_import,
   .bo_import_host_ptr = kbase_kmod_bo_import_host_ptr,
   .bo_export = kbase_kmod_bo_export,
   .bo_mmap = kbase_kmod_bo_mmap,
   .bo_wait = kbase_kmod_bo_wait,
   .vm_create = kbase_kmod_vm_create,
   .vm_destroy = kbase_kmod_vm_destroy,
   .vm_bind = kbase_kmod_vm_bind,
   .query_timestamp = kbase_kmod_query_timestamp,
   .flush_bo_map_syncs = kbase_kmod_flush_bo_map_syncs,
};
