#ifndef PANVK_G2_TRACE_H
#define PANVK_G2_TRACE_H

#include <stdbool.h>

extern bool panvk_g2_diagnostics;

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
   PANVK_G2_REC_COUNT,
};

extern unsigned long panvk_g2_rec_stats[PANVK_G2_REC_COUNT];

/* PANVK_G2_FSREQ (debug.mesa.panvk.g2.fsreq), default 0. Bit 0: a colour attachment only makes
 * the fragment shader required when the shader has an output for it. The blend descriptor of a
 * target without one is left disabled, so such a shader changes nothing: a depth / stencil
 * vkCmdClearAttachments inside a pass with colour attachments, or a depth-only draw of the
 * application with an empty fragment shader, then spawns no fragment threads. */
unsigned panvk_g2_fsreq(void);

static inline void
panvk_g2_rec_stat(enum panvk_g2_rec_stat stat)
{
   if (panvk_g2_diagnostics)
      __atomic_fetch_add(&panvk_g2_rec_stats[stat], 1, __ATOMIC_RELAXED);
}

void panvk_g2_trace(const char *format, ...);
/* Per-draw state histogram for the DVS investigation (diagnostics only). */
void panvk_g2_draw_key(unsigned long long key);
void panvk_g2_draw_key_dump(void);
void panfrost_valhall_compile_error(const char *reason, const char *instruction);

#endif
