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
   PANVK_G2_REC_COUNT = PANVK_G2_REC_FLUSH + 3,
};

extern unsigned long panvk_g2_rec_stats[PANVK_G2_REC_COUNT];

static inline void
panvk_g2_rec_stat(enum panvk_g2_rec_stat stat)
{
   if (panvk_g2_diagnostics)
      __atomic_fetch_add(&panvk_g2_rec_stats[stat], 1, __ATOMIC_RELAXED);
}

void panvk_g2_trace(const char *format, ...);
void panfrost_valhall_compile_error(const char *reason, const char *instruction);

#endif
