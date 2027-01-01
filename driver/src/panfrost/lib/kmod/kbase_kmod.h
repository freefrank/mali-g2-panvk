/*
 * Copyright 2026 XclipseTools
 * SPDX-License-Identifier: MIT
 *
 * The part of the kbase backend that is NOT a pan_kmod op: job submission.
 *
 * pan_kmod deliberately stops at memory and VMs -- submission is per-driver and lives in the
 * Vulkan driver, which is why panvk has separate jm/ and csf/ queue backends. kbase is a third
 * shape, so it needs a third door, and this is it.
 */

#ifndef KBASE_KMOD_H
#define KBASE_KMOD_H

#include <stdbool.h>
#include <stdint.h>

struct pan_kmod_dev;
struct pan_kmod_bo;

/* core_req values are TAKEN VERBATIM from the vendor driver's own atoms, captured while it
 * rendered a triangle (probe/mali/glprobe2.c, logs/mspy_gl.txt). The frame arrived as ONE
 * JOB_SUBMIT carrying two atoms:
 *
 *    atom 1  jc=...1040  core_req=0x4e    pre_dep = none
 *    atom 2  jc=...1540  core_req=0x8001  pre_dep = {atom 1, type 1}
 *
 * which is exactly the shape panvk already produces -- a vertex/tiler chain and a fragment chain
 * that waits for it. Guessing these from a bit table would have been an invitation to be subtly
 * wrong; the numbers below are what the hardware was actually asked for.
 */
#define KBASE_JD_REQ_VERTEX_TILER 0x4eu
#define KBASE_JD_REQ_FRAGMENT     0x8001u
/* BASE_JD_REQ_PERMON: kbase starts the cycle counter for the atom, which is also what makes the
 * GPU's system timestamp propagate (WRITE_VALUE SYSTEM_TIMESTAMP stores 0 without it). */
#define KBASE_JD_REQ_PERMON       0x80u

/* Dependency type 1, as observed. kbase names 0 invalid, 1 data, 2 order. */
#define KBASE_JD_DEP_DATA 1u

struct pan_kmod_kbase_atom {
   uint64_t jc;           /* GPU VA of the job chain head */
   uint32_t core_req;     /* one of the KBASE_JD_REQ_* above */
   uint8_t atom_number;   /* 1..255; kbase treats 0 as unset */
   uint8_t dep_atom;      /* atom_number this one waits for, or 0 for none */
};

/* True when this device is driven by kbase rather than a DRM node. Every caller that would
 * otherwise reach for a DRM ioctl has to ask, because -- measured, see kbase_kmod.c -- this
 * kernel returns SUCCESS for DRM ioctls it does not implement. */
bool pan_kmod_dev_is_kbase(const struct pan_kmod_dev *dev);

/* Sync objects for kbase, which has none: binary objects kept in this process, with the DRM
 * syncobj semantics Mesa's runtime expects (see kbase_kmod.c). Each call returns a new provider
 * over the same process-wide table; finalize frees the provider, not the objects. */
struct util_sync_provider *pan_kmod_kbase_sync_provider(void);

/* The most atoms one submission takes: atom numbers are 1..255 and unique among the atoms in
 * flight, and a submission may add a fence-trigger atom. */
#define PAN_KMOD_KBASE_MAX_ATOMS 253

/* Submit atoms without waiting for them. atom_number is 1..nr_atoms within the call and dep_atom
 * refers to those (0: none). The atoms run after everything submitted before on the device. When
 * fence_fd is not NULL it receives a sync file (the caller owns it) that signals once they have
 * all run, or -1 when there is nothing to wait for. done, if set, is called on the kmod's event
 * thread when every atom has reported, with ok false if one faulted. Returns the submission's
 * sequence number, or 0 when the kernel refused it (done is not called then). */
typedef void (*pan_kmod_kbase_done_cb)(void *data, bool ok);
uint64_t pan_kmod_kbase_submit_async(struct pan_kmod_dev *dev,
                                     const struct pan_kmod_kbase_atom *atoms, unsigned nr_atoms,
                                     int *fence_fd, pan_kmod_kbase_done_cb done, void *data);

/* Wait until submission seq, and every one before it, has completed and run its callback. 0
 * waits for everything submitted so far. */
void pan_kmod_kbase_wait_seq(struct pan_kmod_dev *dev, uint64_t seq);

/* Wait for submission seq and every one before it, until abs_timeout_ns on CLOCK_MONOTONIC
 * (INT64_MAX: no limit). True when it has completed; seq 0 (never submitted) always has. */
bool pan_kmod_kbase_wait_seq_timeout(struct pan_kmod_dev *dev, uint64_t seq,
                                     int64_t abs_timeout_ns);

/* Submit atoms and wait for them. Returns false if the kernel refused the submission or an atom
 * completed with a fault. */
bool pan_kmod_kbase_submit(struct pan_kmod_dev *dev,
                           const struct pan_kmod_kbase_atom *atoms, unsigned nr_atoms);

/* Sync objects (see pan_kmod_kbase_sync_provider) whose signal operation has been submitted: they
 * satisfy WAIT_AVAILABLE until the completion signals them. attach_fd gives the ones still
 * submitted a sync file that signals with the GPU work, for sync file exports. */
/* gens (optional) receives what identifies this submission's claim on each handle;
 * signal_submitted signals only the handles whose claim is still the current one, so the
 * completion of an older submission cannot signal a handle that has been reset or handed to a
 * newer submission in the meantime. */
void pan_kmod_kbase_sync_submitted(const uint32_t *handles, unsigned count, uint64_t *gens);
void pan_kmod_kbase_sync_signal_submitted(const uint32_t *handles, const uint64_t *gens,
                                          unsigned count);
void pan_kmod_kbase_sync_attach_fd(const uint32_t *handles, unsigned count, int fd);
/* Diagnostics (PANVK_G2_DIAGNOSTICS): how long a fence wait takes to notice a finished
 * submission. Reads and clears the counters. */
enum pan_kmod_kbase_lat {
   PAN_KMOD_KBASE_LAT_WAITS,     /* fence waits that had to sleep */
   PAN_KMOD_KBASE_LAT_WAIT_NS,   /* time they slept */
   PAN_KMOD_KBASE_LAT_HOPS,      /* of those, woken by the event thread's signal */
   PAN_KMOD_KBASE_LAT_HOP_NS,    /* from that signal to the waiter running again */
   PAN_KMOD_KBASE_LAT_HOP_MAX,
   PAN_KMOD_KBASE_LAT_EVTS,      /* submissions the event thread collected with a sync file */
   PAN_KMOD_KBASE_LAT_EVT_NS,    /* from the kernel signaling the sync file to the collection */
   PAN_KMOD_KBASE_LAT_EVT_MAX,
   PAN_KMOD_KBASE_LAT_CSFWAITS,  /* waits for a submission of a group that had to sleep */
   PAN_KMOD_KBASE_LAT_CSFWAIT_NS,
   PAN_KMOD_KBASE_LAT_POLLHITS,  /* fence waits that saw the sync file themselves (WAIT_POLL) */
   PAN_KMOD_KBASE_LAT_RINGS,     /* queues told about new work by their doorbell */
   PAN_KMOD_KBASE_LAT_KICKS,     /* and by the ioctl */
   PAN_KMOD_KBASE_LAT_REKICKS,   /* idle queues found with work behind a doorbell */
   PAN_KMOD_KBASE_LAT_IDLE_FLUSH_SKIPS, /* queues signaled without work that skipped the flush */
   /* Times the GPU had finished everything it was given, from timestamps the rings write around
    * each submission. */
   PAN_KMOD_KBASE_GAP_SUBS,       /* submissions with timestamps */
   PAN_KMOD_KBASE_GAP_COUNT,
   PAN_KMOD_KBASE_GAP_NS,         /* from the end of the last one to the start of the next */
   PAN_KMOD_KBASE_GAP_STARVED_NS, /* the part before the next one was handed over */
   PAN_KMOD_KBASE_GAP_WOKE,       /* gaps in which somebody woke from waiting for the GPU */
   PAN_KMOD_KBASE_GAP_WAKE_NS,    /* of those, from the end of the work to the wakeup */
   PAN_KMOD_KBASE_GAP_AFTER_NS,   /* and from the wakeup to the next submission */
   PAN_KMOD_KBASE_GAP_HIST,       /* gaps below 0.1, 0.5, 2 ms and longer: 4 counts, 4 sums */
   PAN_KMOD_KBASE_GAP_HIST_LAST = PAN_KMOD_KBASE_GAP_HIST + 7,
   /* The handed-over part of the gaps: until the first queue's ring got there, its waits for the
    * same group and sync files, and the rest up to the start (other queues, flush). */
   PAN_KMOD_KBASE_GAP_PICKUP_NS,
   PAN_KMOD_KBASE_GAP_OWNWAIT_NS,
   PAN_KMOD_KBASE_GAP_PRE_NS,
   /* The handed-over part by the gap's length, as in GAP_HIST: 4 sums. */
   PAN_KMOD_KBASE_GAP_LATE_HIST,
   PAN_KMOD_KBASE_GAP_LATE_HIST_LAST = PAN_KMOD_KBASE_GAP_LATE_HIST + 3,
   /* Keep-awake (pan_kmod_kbase_csf_keep_awake): submissions it followed, those it skipped for a
    * full queue, and what the GPU reported: loops that ran and the nanoseconds they spun. */
   PAN_KMOD_KBASE_LAT_AWAKE_SUBS,
   PAN_KMOD_KBASE_LAT_AWAKE_SKIPS,
   PAN_KMOD_KBASE_LAT_AWAKE_RUNS,
   PAN_KMOD_KBASE_LAT_AWAKE_NS,
   PAN_KMOD_KBASE_LAT_COUNT,
};
void pan_kmod_kbase_lat_stats(uint64_t out[PAN_KMOD_KBASE_LAT_COUNT]);

/* One sync file for all of handles: -1 when all are signaled, -2 when one of them has no sync
 * file to stand for it (not submitted yet, or submitted without one). */
int pan_kmod_kbase_sync_merged_fd(const uint32_t *handles, unsigned count);
/* Records that handles are signaled by submission seq of a CSF group. */
void pan_kmod_kbase_sync_attach_csf(const uint32_t *handles, unsigned count, const void *group,
                                    uint64_t seq);
/* Sorts the waits of a submission of this group: *seq is the latest of the group's own submissions
 * among them, for the GPU to wait for (0 for none). Those that something else signals move to the
 * front of handles; returns how many. They need a wait on the CPU. */
unsigned pan_kmod_kbase_sync_csf_split(uint32_t *handles, unsigned count, const void *group,
                                       uint64_t *seq);

/* Maps the whole BO count times back to back (MEM_ALIAS) at a VA aligned to align, which is
 * both its GPU and CPU address (CPU read-only). 0 on failure. */
uint64_t pan_kmod_kbase_bo_map_repeated(struct pan_kmod_bo *bo, unsigned count, uint64_t align);
void pan_kmod_kbase_unmap_repeated(struct pan_kmod_bo *bo, uint64_t va, unsigned count);

/* PANVK_G2_MEM_LEDGER: what this process got from kbase through this backend, by kind. */
enum pan_kmod_kbase_mem_kind {
   PAN_KMOD_KBASE_MEM_BUFFER, /* committed whole */
   PAN_KMOD_KBASE_MEM_GROW,   /* committed as the GPU faults on it */
   PAN_KMOD_KBASE_MEM_EXEC,
   PAN_KMOD_KBASE_MEM_QUEUE,  /* rings, seqnos, the deferred vertex shading buffer */
   PAN_KMOD_KBASE_MEM_TILER,  /* chunks of the tiler heaps, which the kernel adds */
   /* The kinds from here on are not kbase's pages. */
   PAN_KMOD_KBASE_MEM_EXPORT, /* from a dma-buf heap */
   PAN_KMOD_KBASE_MEM_IMPORT, /* dma-bufs of others */
   PAN_KMOD_KBASE_MEM_HOST,   /* the application's own pages */
   PAN_KMOD_KBASE_MEM_KINDS,
};
struct pan_kmod_kbase_mem {
   uint64_t bytes;    /* committed */
   uint64_t reserved; /* what it can grow to; the same but for GROW */
   uint64_t count;
};
/* The option: 0 off, seconds between two reports, below 0 a report at every submission. */
int64_t pan_kmod_kbase_mem_ledger(void);
/* Asks the kernel for the commit of growing memory. peak: the most bytes of kbase's pages at once, with
 * growing memory as of the last call. */
void pan_kmod_kbase_mem_stats(struct pan_kmod_kbase_mem out[PAN_KMOD_KBASE_MEM_KINDS],
                              uint64_t *peak);

/* ---- CSF (Valhall 2nd gen and later: command stream frontend, kbase UAPI 1.x) -------------- */

struct drm_panthor_csif_info;

/* True when the context speaks the CSF interface (queue groups and rings, no job atoms). */
bool pan_kmod_kbase_is_csf(const struct pan_kmod_dev *dev);

void *pan_kmod_kbase_bo_host(const struct pan_kmod_bo *bo);

/* The firmware's interface, in the shape panthor reports it, so the CS builders size themselves
 * the same way on both kernels. */
const struct drm_panthor_csif_info *pan_kmod_kbase_csif_props(const struct pan_kmod_dev *dev);

#define PAN_KMOD_KBASE_CSF_MAX_QUEUES 4

/* kbase queue group priorities (BASE_QUEUE_GROUP_PRIORITY_*). */
#define PAN_KMOD_KBASE_CSF_PRIORITY_HIGH     0
#define PAN_KMOD_KBASE_CSF_PRIORITY_MEDIUM   1
#define PAN_KMOD_KBASE_CSF_PRIORITY_LOW      2
#define PAN_KMOD_KBASE_CSF_PRIORITY_REALTIME 3

struct pan_kmod_kbase_csf_group;

/* A pan_kmod_bo_alloc flag only the kbase backend knows: the BO holds sync objects a command
 * stream waits on (SYNC_WAIT). On a CSF context it becomes CSF_EVENT memory. A group whose
 * queues all wait is idle, and kbase suspends it; it is resumed only when the kernel re-reads
 * the awaited object, which it can do for CSF_EVENT memory alone. On any other memory the queue
 * group stays suspended for good (measured: all three subqueues of a PanVK queue stuck in
 * their streams, intermittently, depending on when the scheduler looked). Not for anything
 * else: kbase maps CSF_EVENT memory GPU-uncached here, and the tiler does not work out of it. */
#define PAN_KMOD_BO_FLAG_KBASE_SYNC (1u << 31)

struct pan_kmod_kbase_csf_group *
pan_kmod_kbase_csf_group_create(struct pan_kmod_dev *dev, unsigned nr_queues,
                                uint64_t compute_mask, uint64_t fragment_mask,
                                uint8_t max_compute, uint8_t max_fragment, uint8_t priority);
void pan_kmod_kbase_csf_group_destroy(struct pan_kmod_kbase_csf_group *group);
void pan_kmod_kbase_csf_wait_idle(struct pan_kmod_dev *dev);

bool pan_kmod_kbase_csf_tiler_heap_create(struct pan_kmod_dev *dev, uint32_t chunk_size,
                                          uint32_t initial_chunks, uint32_t max_chunks,
                                          uint16_t target_in_flight, uint64_t *heap_ctx_va,
                                          uint64_t *first_chunk_va);
void pan_kmod_kbase_csf_tiler_heap_destroy(struct pan_kmod_dev *dev, uint64_t heap_ctx_va);

/* A command stream to CALL from a queue's ring. size == 0 only marks the queue as part of the
 * submission, so it signals with it. */
struct pan_kmod_kbase_cs_call {
   uint32_t queue;
   uint32_t size;
   uint64_t addr;
   /* Queues whose work of every earlier submission has to be done before the call. */
   uint32_t wait_queues;
   /* Drop what the GPU caches hold first: an earlier submission still runs, so the flush at its
    * end is yet to come, and the host may have written since. */
   bool flush;
   bool signal_before;
};

/* Whether submissions from now on tell a queue the firmware still runs about new work by its
 * doorbell, instead of having the kernel do it. */
void pan_kmod_kbase_csf_use_doorbell(bool use);
/* 1 (the default): every queue a submission signals flushes the caches first. 0: only those with
 * work of their own in it. 2 (pricing only, unsafe): none. */
void pan_kmod_kbase_csf_idle_flush(int flush);
/* Groups made while this is set get one more queue of their own, which submissions use while
 * pan_kmod_kbase_csf_keep_awake(us) has us > 0: once every queue the submission signals is past
 * it, that queue runs a loop on the command frontend for up to us microseconds, or until the next
 * submission is handed over, so the GPU is not idle in between and does not power down. */
void pan_kmod_kbase_csf_keep_awake_queue(bool want);
void pan_kmod_kbase_csf_keep_awake(uint32_t us);
/* Time threads have slept until work of this process was done, in ns. Counted once a group with a
 * keep-awake queue was asked for. */
uint64_t pan_kmod_kbase_own_wait_ns(void);

/* Writes the calls into the rings in order, then a completion signal on every queue that has a
 * call or is in signal_queue_mask, and kicks them. done runs on the kmod's event thread once all
 * of those queues are past it (ok = false if the group faulted). fence_next: the caller asks for
 * the submission's sync file right after (pan_kmod_kbase_csf_fence_fd). Returns the submission's
 * sequence number, 0 if nothing was submitted (done has not run then). */
uint64_t pan_kmod_kbase_csf_submit(struct pan_kmod_kbase_csf_group *group,
                                   const struct pan_kmod_kbase_cs_call *calls, unsigned nr_calls,
                                   uint32_t signal_queue_mask, uint64_t wait_seq, bool fence_next,
                                   pan_kmod_kbase_done_cb done, void *data);

/* Has the group's next submission wait on the GPU for those of handles that have a sync file.
 * Returns how many are left, moved to the front, for the caller to wait for. */
unsigned pan_kmod_kbase_csf_wait_foreign(struct pan_kmod_kbase_csf_group *group,
                                         uint32_t *handles, unsigned count);

/* Waits for the submission seq (0: the latest) to complete. False on timeout. */
bool pan_kmod_kbase_csf_wait(struct pan_kmod_kbase_csf_group *group, uint64_t seq,
                             int64_t abs_timeout_ns);

/* Whether kbase reported a fatal error on the group. */
/* A sync file signaling when submission `seq` is done, or -1 when it is done already (or none
 * could be made: the caller then waits on the CPU as before). */
int pan_kmod_kbase_csf_fence_fd(struct pan_kmod_kbase_csf_group *group, uint64_t seq);
/* For a present waiting on handles: a sync file of its own signaling when the latest CSF
 * submission they are pending on is done, flagged for the system frame governor. -1 when there
 * is none to make: all done, one of them pending on anything but a submission of the one group,
 * or PANVK_KBASE_FRAME_FENCE is not 1. */
int pan_kmod_kbase_sync_frame_fence_fd(const uint32_t *handles, unsigned count);

/* Diagnostics: called after every wait for sync objects that took over 50 us. */
extern void (*pan_kmod_kbase_wait_hook)(uint64_t from_ns, uint64_t to_ns, int ret);
/* The group's latest submission that is done, along with all before it. */
uint64_t pan_kmod_kbase_csf_done_seq(struct pan_kmod_kbase_csf_group *group);
/* The group's latest submission, or 0 when everything it was given is done. */
uint64_t pan_kmod_kbase_csf_pending_seq(struct pan_kmod_kbase_csf_group *group);
/* The latest submission of group the pending ones among handles stand for, 0 if none does. */
uint64_t pan_kmod_kbase_sync_csf_seq(const uint32_t *handles, unsigned count, const void *group);
/* A sync file signaling with both of these (neither is closed), -1 on failure. */
int pan_kmod_kbase_sync_merge(int fd1, int fd2);
bool pan_kmod_kbase_csf_group_faulted(const struct pan_kmod_kbase_csf_group *group);

#endif /* KBASE_KMOD_H */
