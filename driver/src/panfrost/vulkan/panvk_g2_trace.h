#ifndef PANVK_G2_TRACE_H
#define PANVK_G2_TRACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern bool panvk_g2_diagnostics;

/* PANVK_G2_LIVE=<file>, for measuring only: 64 numbers that stand in for settings while the
 * program runs, so both sides of a comparison see the same picture. A file that does not exist
 * is made, and -1 everywhere leaves the settings as they are. */
enum panvk_g2_live_slot {
   PANVK_G2_LIVE_ZS_EXP,
   PANVK_G2_LIVE_SKIP_PAIRS,
   /* draws only reach this many pixels each way: what is left is not pixel work */
   PANVK_G2_LIVE_SCISSOR,
   /* 0: no dispatch goes ahead of other work (PANVK_G2_VT_TRACK bit 12) */
   PANVK_G2_LIVE_AHEAD,
   /* PANVK_G2_VT_TRACK bit 14: 0 off, 1 only at barriers no other subqueue waits at for compute
    * work, 2 everywhere */
   PANVK_G2_LIVE_CC,
   PANVK_G2_LIVE_PROFILE_PID,
   PANVK_G2_LIVE_INDIRECT_REG_TASK,
   PANVK_G2_LIVE_INDIRECT_SKIP_EMPTY,
   PANVK_G2_LIVE_IDVS_EARLY,
   PANVK_G2_LIVE_FPS_LIMIT,
   /* 0: PANVK_G2_SKIP_CS drops nothing */
   PANVK_G2_LIVE_SKIP_CS,
   /* 0: secondary command buffers wait for everything before them (PANVK_G2_SEC_TRACK) */
   PANVK_G2_LIVE_SEC_TRACK,
   PANVK_G2_LIVE_QUEUE_REUSE,
   /* PANVK_KBASE_DOORBELL */
   PANVK_G2_LIVE_DOORBELL,
   /* PANVK_KBASE_IDLE_FLUSH */
   PANVK_G2_LIVE_IDLE_FLUSH,
   /* PANVK_G2_PREWAKE microseconds, only for queues made with it on */
   PANVK_G2_LIVE_PREWAKE,
   /* PANVK_G2_SMALL_TILE, read when a command buffer begins */
   PANVK_G2_LIVE_SMALL_TILE,
   /* PANVK_G2_FS_TLS_WARPS, read when a command buffer begins, only for shaders made with it on */
   PANVK_G2_LIVE_FS_TLS_WARPS,
   /* PANVK_G2_REC_OPT */
   PANVK_G2_LIVE_REC_OPT,
   /* PANVK_G2_MEM_SAVE, bits 3 and 4 only */
   PANVK_G2_LIVE_MEM_SAVE,
   PANVK_G2_LIVE_COUNT = 64,
};
extern const volatile int32_t *panvk_g2_live_map;
void panvk_g2_live_init(void);

static inline int64_t
panvk_g2_live(enum panvk_g2_live_slot slot, int64_t value)
{
   const volatile int32_t *map = panvk_g2_live_map;
   const int32_t live = __builtin_expect(map != NULL, 0) ? map[slot] : -1;

   return live == -1 ? value : live;
}

/* PANVK_G2_REC_OPT (debug.mesa.panvk.g2.rec.opt): ways to spend less CPU time recording, none of
 * which changes what is recorded. */
enum panvk_g2_rec_opt {
   /* Of the last CS chunk of each subqueue only what was written is cleaned from the CPU cache. */
   PANVK_G2_REC_OPT_CS_FLUSH = 1 << 0,
   /* panvk_device::g2_views.memo, read when a command buffer begins */
   PANVK_G2_REC_OPT_VIEW_MEMO = 1 << 1,
};
unsigned panvk_g2_rec_opt(void);

/* Command recording counts, only kept with diagnostics on and printed with submitstat. */
enum panvk_g2_rec_stat {
   PANVK_G2_REC_PASSES,
   PANVK_G2_REC_BARRIERS,
   /* subqueue i waits for its own earlier jobs: + i */
   PANVK_G2_REC_SELF_WAIT,
   /* subqueue i waits for subqueue j's sync object: + i * 3 + j */
   PANVK_G2_REC_CROSS_WAIT = PANVK_G2_REC_SELF_WAIT + 3,
   /* cache flush on subqueue i: + i */
   PANVK_G2_REC_FLUSH = PANVK_G2_REC_CROSS_WAIT + 9,
   /* waits deferred at a barrier / emitted later, per waiting subqueue */
   PANVK_G2_REC_LAZY_DEFER = PANVK_G2_REC_FLUSH + 3,
   PANVK_G2_REC_LAZY_EMIT = PANVK_G2_REC_LAZY_DEFER + 3,
   /* why a draw emitted the deferred vertex/tiler wait */
   PANVK_G2_REC_LAZY_VT_TEX = PANVK_G2_REC_LAZY_EMIT + 3,
   PANVK_G2_REC_LAZY_VT_VSSTORE,
   PANVK_G2_REC_LAZY_VT_FSSTORE,
   PANVK_G2_REC_LAZY_VT_COND,
   /* PANVK_G2_IRD: barriers that left the fragment self-wait to the next
    * fragment job, barriers that kept it (earlier work IRD doesn't order /
    * another subqueue waits on fragment / cache maintenance or other), and
    * fragment jobs after such barriers that skipped the drain (same targets)
    * or drained (other targets / no IRD buffers). */
   PANVK_G2_REC_IRD_RELAX,
   PANVK_G2_REC_IRD_KEEP_DRAIN,
   PANVK_G2_REC_IRD_KEEP_WAITER,
   PANVK_G2_REC_IRD_KEEP_OTHER,
   PANVK_G2_REC_IRD_SAME,
   PANVK_G2_REC_IRD_DIFF,
   PANVK_G2_REC_IRD_NOK,
   /* ... or used IRD tile writeback wait instead (PANVK_G2_IRD bit 3) */
   PANVK_G2_REC_IRD_WB,
   PANVK_G2_REC_OWED_DEFER,
   PANVK_G2_REC_OWED_EMIT,
   /* g2_bda_push_widen_dst(): barriers whose access masks qualify, and those widened */
   PANVK_G2_REC_WIDEN_ELIG,
   PANVK_G2_REC_WIDEN_APPLIED,
   /* compute dispatches (meta copies included), draws, draws whose shaders write memory */
   PANVK_G2_REC_DISPATCH,
   PANVK_G2_REC_DRAW,
   PANVK_G2_REC_DRAW_WRITES,
   /* draws whose fragment shader has no ATEST; those with alpha-to-coverage on; those
    * whose depth / stencil update or kill came out late */
   PANVK_G2_REC_NOATEST,
   PANVK_G2_REC_NOATEST_A2C,
   PANVK_G2_REC_NOATEST_LATE,
   /* PANVK_G2_BARRIER_SB: tokens put in a shared scoreboard entry at a signal, tokens taken,
    * tokens put there when a wait found none for its sync point, waits an earlier take already
    * covered, takes forced by the cap, tokens left over the cap, puts or takes recorded inside a
    * command stream block, and tokens taken when the command buffer ends. */
   PANVK_G2_REC_SBW_TOKEN,
   PANVK_G2_REC_SBW_DEC,
   PANVK_G2_REC_SBW_ONDEMAND,
   PANVK_G2_REC_SBW_COVERED,
   PANVK_G2_REC_SBW_CAP,
   PANVK_G2_REC_SBW_OVER,
   PANVK_G2_REC_SBW_BLOCK,
   PANVK_G2_REC_SBW_END,
   PANVK_G2_REC_SBW_E7,
   /* draws that run no fragment shader; those of them PANVK_G2_FSREQ turned (the shader writes
    * none of the colour attachments the pipeline enables) */
   PANVK_G2_REC_NOFS,
   PANVK_G2_REC_NOFS_NEW,
   /* PANVK_G2_CLEAR_MERGE: vkCmdClearAttachments entries turned into the clear of the pass */
   PANVK_G2_REC_CLEAR_MERGED,
   /* where a deferred vertex/tiler wait on the fragment subqueue was emitted
    * (enum panvk_g2_lazy_site) */
   PANVK_G2_REC_VTF_SITE,
   /* Deferred waits on the fragment subqueue a draw emitted because its vertex shader writes
    * memory (vertex shader also reads textures / fragment shaders since the barrier wrote
    * memory / only read global memory / touched no global memory), and those a dispatch found
    * on the compute subqueue (compute shader reads textures / fragment shaders wrote memory /
    * only read global memory / touched none and the compute shader writes memory / touched
    * none and the compute shader writes nothing). */
   PANVK_G2_REC_VSW = PANVK_G2_REC_VTF_SITE + 6,
   PANVK_G2_REC_CSF = PANVK_G2_REC_VSW + 4,
   PANVK_G2_REC_DRAW_FSGLOBAL = PANVK_G2_REC_CSF + 5,
   /* dispatches of PANVK_G2_REC_CSF + 0 whose awaited fragment work touched no global memory */
   PANVK_G2_REC_CSF_TEX_CLEAN,
   /* PANVK_G2_SKIP_CLEAN_SITES: vertex/tiler, compute waits on the fragment subqueue dropped */
   PANVK_G2_REC_CLEAN_DROP,
   PANVK_G2_REC_CLEAN_DROP_CS,
   /* PANVK_G2_PROMO_REUSE: promoted uniform copies done, and those skipped because the
    * previous draw of the same shader copied the same words */
   PANVK_G2_REC_PROMO_COPY,
   PANVK_G2_REC_PROMO_REUSE,
   /* dispatches whose compute shader writes buffers / only images / nothing */
   PANVK_G2_REC_CS_WBUF,
   PANVK_G2_REC_CS_WIMG,
   PANVK_G2_REC_CS_WNONE,
   /* vertex/tiler waits on the compute subqueue emitted at a render pass start / elsewhere,
    * each split by whether a dispatch writing buffers was recorded since the last such wait */
   PANVK_G2_REC_VTC_BEGIN_BUF,
   PANVK_G2_REC_VTC_BEGIN_NOBUF,
   PANVK_G2_REC_VTC_OTHER_BUF,
   PANVK_G2_REC_VTC_OTHER_NOBUF,
   /* the first such wait of a command buffer, not counted above */
   PANVK_G2_REC_VTC_FIRST,
   /* PANVK_G2_VT_TRACK: why a draw (or the end of the command buffer) would have to wait for the
    * fragment / compute subqueue (enum panvk_g2_track_why), and the draws that found such a
    * wait outstanding and would not need it. */
   PANVK_G2_REC_TRACK_F,
   PANVK_G2_REC_TRACK_C = PANVK_G2_REC_TRACK_F + 12,
   PANVK_G2_REC_TRACK_PASS = PANVK_G2_REC_TRACK_C + 12,
   /* things recorded on the compute subqueue that don't say what they write: a meta dispatch,
    * anything else */
   PANVK_G2_REC_TRACK_CUNK_META,
   PANVK_G2_REC_TRACK_CUNK_OTHER,
   /* the meta ones by entry point (G2_META_SITE() in panvk_vX_cmd_meta.c) */
   PANVK_G2_REC_TRACK_CUNK_SITE,
   /* PANVK_G2_VT_TRACK bit 11: a buffer copy on the compute subqueue left the deferred wait on the
    * fragment subqueue for later, or emitted it because the copy writes what fragment work touched,
    * reads what it wrote, or involves an image or memory not known; a barrier signal of the compute
    * subqueue handed that wait to the vertex/tiler subqueue, or emitted it; a draw waited for the
    * compute subqueue alone. */
   /* the other ones by the entry point that recorded them (G2_CUNK_TAG()) */
   PANVK_G2_REC_TRACK_CUNK_TAG = PANVK_G2_REC_TRACK_CUNK_SITE + 8,
   PANVK_G2_REC_CF_SKIP = PANVK_G2_REC_TRACK_CUNK_TAG + 8,
   PANVK_G2_REC_CF_OVER_W,
   PANVK_G2_REC_CF_OVER_R,
   PANVK_G2_REC_CF_NOT_BUF,
   PANVK_G2_REC_CF_HANDED,
   PANVK_G2_REC_CF_SIG_EMIT,
   PANVK_G2_REC_CF_VT_COMPUTE,
   /* a copy waited just for the vertex shaders of earlier draws; draws recorded with early varyings */
   PANVK_G2_REC_CF_OVER_V,
   PANVK_G2_REC_IDVS_EARLY,
   /* one of the CF_OVER_W: only because earlier command buffers may have touched anything */
   PANVK_G2_REC_CF_OVER_ALL,
   /* source subqueues of an event that kept the waits left pending (PANVK_G2_EVENT_LAZY bit 2) */
   PANVK_G2_REC_EV_KEPT,
   /* barriers the vertex/tiler subqueue did not stop at (PANVK_G2_VT_ASYNC) */
   PANVK_G2_REC_VT_ASYNC,
   /* PANVK_G2_INV_LAZY: read-only cache invalidations left for later, and done then */
   PANVK_G2_REC_INV_DEFER,
   PANVK_G2_REC_INV_NOW,
   /* copies that waited for one subqueue because that stands for work of another */
   PANVK_G2_REC_CF_STAND_IN,
   PANVK_G2_REC_CV_STAND_IN,
   /* copies ahead of vertex work, and why not: no plain buffer copy; they overlap; anything may
    * overlap (earlier command buffers, vertex shaders that write). Then barriers that hand the
    * wait over, or cannot. */
   PANVK_G2_REC_CV_SKIP,
   PANVK_G2_REC_CV_NOT,
   PANVK_G2_REC_CV_OVER,
   PANVK_G2_REC_CV_ALL,
   PANVK_G2_REC_CV_HANDED,
   PANVK_G2_REC_CV_SIG_EMIT,
   /* tokens left out because the entry was full (PANVK_G2_SBW_LEAVE) */
   PANVK_G2_REC_SBW_LEFT,
   /* SBW_CAP by source * 3 + the subqueue that had to wait */
   PANVK_G2_REC_SBW_CAP_PAIR,
   PANVK_G2_REC_SBW_CAP_PAIR_END = PANVK_G2_REC_SBW_CAP_PAIR + 8,
   /* vkCmdSetEvent2 / vkCmdResetEvent2 by the subqueues of their source scope (mask), and
    * vkCmdWaitEvents2 by those of its destination scope (PANVK_G2_EVENT_LAZY) */
   PANVK_G2_REC_EV_SRC,
   PANVK_G2_REC_EV_DST = PANVK_G2_REC_EV_SRC + 8,
   /* Pass merging, count only: render passes that could go on with the pass ended before them
    * (G2_MERGE_OK) and why the others could not (enum panvk_g2_merge_why). */
   PANVK_G2_REC_MERGE_OK = PANVK_G2_REC_EV_DST + 8,
   PANVK_G2_REC_MERGE_WHY,
   /* Passes with the key of the one held before them, by what came in between apart from
    * barriers that asked for fragment waits: bit 0 the vertex/tiler subqueue waited for fragment
    * work, bit 1 the compute subqueue did, bit 2 events, queries or secondaries. Bin 0 passes
    * also count in REAL if nothing in them needed the attachments written (in_why). */
   PANVK_G2_REC_MERGE_HIST = PANVK_G2_REC_MERGE_WHY + 12,
   PANVK_G2_REC_MERGE_REAL = PANVK_G2_REC_MERGE_HIST + 8,
   /* PANVK_G2_PASS_MERGE: passes whose fragment job was held back at their end, passes that went
    * on with the one held, and what made a held job (CLOSE) or one being gone on with (SPLIT)
    * be recorded (enum panvk_g2_pm_why). */
   PANVK_G2_REC_PM_HOLD,
   PANVK_G2_REC_PM_CONT,
   PANVK_G2_REC_PM_CLOSE,
   PANVK_G2_REC_PM_SPLIT = PANVK_G2_REC_PM_CLOSE + 16,
   PANVK_G2_REC_PM_END = PANVK_G2_REC_PM_SPLIT + 15,
   /* why a pass was not held (enum panvk_g2_pm_no) */
   PANVK_G2_REC_PM_NO,
   PANVK_G2_REC_PM_NO_END = PANVK_G2_REC_PM_NO + 15,
   /* PANVK_G2_OQ_LAZY: ends of occlusion queries put off, times they were seen to in the middle
    * and at the end of a command buffer, jobs that still see to queries of their own */
   PANVK_G2_REC_OQ_DEFER,
   PANVK_G2_REC_OQ_SETTLE,
   PANVK_G2_REC_OQ_END,
   PANVK_G2_REC_OQ_CHAIN,
   /* PANVK_G2_VT_TRACK bit 12: dispatches with a wait on fragment work deferred, by enum
    * g2_ahead_why, then the same for vertex/tiler work */
   PANVK_G2_REC_AHEAD_F,
   PANVK_G2_REC_AHEAD_V = PANVK_G2_REC_AHEAD_F + 12,
   PANVK_G2_REC_AHEAD_END = PANVK_G2_REC_AHEAD_V + 11,
   /* PANVK_G2_VT_TRACK bit 14: barriers that left the compute subqueue's wait for its own work
    * for later, what was recorded without it, and where it was emitted after all: a dispatch or
    * fill that needs it, anything else */
   PANVK_G2_REC_CC_RELAX,
   PANVK_G2_REC_CC_SKIP,
   PANVK_G2_REC_CC_WAIT,
   PANVK_G2_REC_CC_WAIT_OTHER,
   PANVK_G2_REC_COUNT,
};

/* Why a render pass could not go on with the pass ended before it, had the end been held back
 * (diagnostics, count only). One pass may count several. */
enum panvk_g2_merge_why {
   PANVK_G2_MERGE_FIRST,   /* no pass of this primary ended before it, or it was suspended */
   PANVK_G2_MERGE_KEY,     /* other attachments, area or store, or it clears */
   PANVK_G2_MERGE_WAIT_VT, /* in between, the vertex/tiler subqueue waited for fragment work */
   PANVK_G2_MERGE_WAIT_CS, /* the compute subqueue did */
   PANVK_G2_MERGE_BARRIER, /* a barrier made one of them wait for it right away */
   PANVK_G2_MERGE_EVSET,   /* an event was set or reset */
   PANVK_G2_MERGE_EVWAIT,  /* an event was waited for */
   PANVK_G2_MERGE_QUERY,
   PANVK_G2_MERGE_OTHER,   /* secondary command buffers */
   /* in a pass that could go on with the one before */
   PANVK_G2_MERGE_IN_WAIT, /* the vertex/tiler or compute subqueue waited for fragment work */
   PANVK_G2_MERGE_IN_TEX,  /* a fragment shader reads a texture in its attachments, or one not known */
   PANVK_G2_MERGE_END,     /* the command buffer ended after a pass that could have been held */
};

enum panvk_g2_pm_why {
   PANVK_G2_PM_KEY,     /* the next pass is a different one, or it clears */
   PANVK_G2_PM_WAIT_VT, /* the vertex/tiler subqueue has to wait for the job */
   PANVK_G2_PM_WAIT_CS, /* the compute subqueue does */
   PANVK_G2_PM_BARRIER, /* a barrier the fragment subqueue has to drain at */
   PANVK_G2_PM_BUILDER, /* something else is recorded on the fragment subqueue */
   PANVK_G2_PM_CMD,     /* events, queries, secondary command buffers */
   PANVK_G2_PM_END,     /* the command buffer ends */
   PANVK_G2_PM_TEX,     /* a fragment shader may read the attachments as a texture */
   PANVK_G2_PM_BUF,     /* or as a buffer */
   PANVK_G2_PM_STORE,   /* a shader writes memory */
   PANVK_G2_PM_TILE,    /* a fragment shader reads the attachments in the tile */
   PANVK_G2_PM_PV,      /* another provoking vertex mode */
   PANVK_G2_PM_QUERY,   /* a query is active */
};

/* Why the fragment job of a pass was not held at its end. */
enum panvk_g2_pm_no {
   PANVK_G2_PM_NO_CMDBUF, /* secondary, simultaneous use, or a setting it needs is off */
   PANVK_G2_PM_NO_INFO,   /* flags, extensions, layers or views of the pass */
   PANVK_G2_PM_NO_ATT,    /* resolves, planes, extensions of an attachment, or none at all */
   PANVK_G2_PM_NO_EMPTY,  /* nothing drawn */
   PANVK_G2_PM_NO_SELF,   /* it may sample its attachments */
   PANVK_G2_PM_NO_QUERY,  /* queries active past its end, timestamps, no PANVK_G2_OQ_LAZY */
   PANVK_G2_PM_NO_SIZE,   /* too many vertices or passes */
   PANVK_G2_PM_NO_COUNT,
   PANVK_G2_PM_OK = PANVK_G2_PM_NO_COUNT,
};

extern unsigned long panvk_g2_rec_stats[PANVK_G2_REC_COUNT];

enum panvk_g2_track_why {
   PANVK_G2_TRACK_TEX,     /* the vertex shader reads textures, or conditional rendering */
   PANVK_G2_TRACK_UNKNOWN, /* nothing is known about the work waited for */
   PANVK_G2_TRACK_SHADER,  /* nothing is known about the draw's shaders */
   PANVK_G2_TRACK_VB,
   PANVK_G2_TRACK_IB,
   PANVK_G2_TRACK_INDIRECT,
   PANVK_G2_TRACK_VS_READ,
   PANVK_G2_TRACK_VS_WRITE,
   PANVK_G2_TRACK_FS_READ, /* uniforms the command stream copies for the fragment shader */
   PANVK_G2_TRACK_END,
   PANVK_G2_TRACK_NONE,
};

enum panvk_g2_lazy_site {
   PANVK_G2_LAZY_SITE_SIGNAL,  /* a barrier signals the waiting subqueue */
   PANVK_G2_LAZY_SITE_BUILDER, /* recording on it outside a render pass */
   PANVK_G2_LAZY_SITE_BEGIN,   /* a render pass starts */
   PANVK_G2_LAZY_SITE_DRAW,    /* a draw that could see fragment output */
   PANVK_G2_LAZY_SITE_END,     /* end of the command buffer */
   PANVK_G2_LAZY_SITE_OTHER,
};

/* PANVK_G2_FSREQ (debug.mesa.panvk.g2.fsreq), default 0. Bit 0: a colour attachment only makes
 * the fragment shader required when the shader has an output for it. The blend descriptor of a
 * target without one is left disabled, so such a shader changes nothing: a depth / stencil
 * vkCmdClearAttachments inside a pass with colour attachments, or a depth-only draw of the
 * application with an empty fragment shader, then spawns no fragment threads. */
unsigned panvk_g2_fsreq(void);
/* Diagnostics: buffers created with uniform usage, [1] those that also have storage usage. */
extern unsigned panvk_g2_ubo_buffers[2];
/* Images handed back to the window, counted for PANVK_KBASE_INFLIGHT_FRAMES. */
extern unsigned panvk_g2_present_count;
extern int32_t panvk_g2_profile_pid;
void panvk_g2_trace(const char *format, ...);

static inline bool
panvk_g2_recording(void)
{
   return !panvk_g2_profile_pid ||
          panvk_g2_live(PANVK_G2_LIVE_PROFILE_PID, 0) == panvk_g2_profile_pid;
}

static inline bool
panvk_g2_dumping(void)
{
   return !panvk_g2_profile_pid ||
          panvk_g2_live(PANVK_G2_LIVE_PROFILE_PID, 0) == -panvk_g2_profile_pid;
}

static inline void
panvk_g2_present_tick(void)
{
   unsigned seq = __atomic_add_fetch(&panvk_g2_present_count, 1, __ATOMIC_RELAXED);
   if (panvk_g2_profile_pid && panvk_g2_recording())
      panvk_g2_trace("frame_boundary %u", seq);
}

static inline void
panvk_g2_rec_stat(enum panvk_g2_rec_stat stat)
{
   if (panvk_g2_diagnostics)
      __atomic_fetch_add(&panvk_g2_rec_stats[stat], 1, __ATOMIC_RELAXED);
}

/* PANVK_G2_PASS_PROF: what the CPU did when, next to the GPU times of the passes (both clocks are
 * CLOCK_MONOTONIC). S = vkQueueSubmit (arg: us blocked by the in-flight limit), R = the driver's
 * part of a present, A = an acquired image, W = a wait for a fence or semaphore that slept. */
extern bool panvk_g2_cpu_marks;
void panvk_g2_cpu_mark(char kind, unsigned long long t0, unsigned long long t1, unsigned arg);
/* Lines for the trace file, written in one go. Every line starts with " pprof ". */
void panvk_g2_trace_block(const char *text, unsigned long length);
void panvk_g2_cpu_mark_dump(void);
/* Per-draw state histogram for the DVS investigation (diagnostics only). */
void panvk_g2_draw_key(unsigned long long key);
void panvk_g2_draw_key_dump(void);
void panfrost_valhall_compile_error(const char *reason, const char *instruction);

#endif
