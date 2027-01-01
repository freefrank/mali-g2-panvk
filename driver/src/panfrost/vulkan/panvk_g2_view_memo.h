/*
 * SPDX-License-Identifier: MIT
 */
#ifndef PANVK_G2_VIEW_MEMO_H
#define PANVK_G2_VIEW_MEMO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PANVK_G2_VIEW_MEMO_BITS 12

struct panvk_g2_view_memo {
   uint32_t seq; /* odd while it is written */
   uint64_t key, lo, hi;
};

/* panvk_device::g2_views.memo. The threads that record read it while one that makes or destroys a
 * view writes: a reader that sees seq odd or changed takes the way through the lock instead. */
static inline struct panvk_g2_view_memo *
panvk_g2_view_memo_at(struct panvk_g2_view_memo *memo, uint64_t key)
{
   return &memo[(key * 0x9e3779b97f4a7c15ull) >> (64 - PANVK_G2_VIEW_MEMO_BITS)];
}

static inline bool
panvk_g2_view_memo_get(struct panvk_g2_view_memo *memo, uint64_t key, uint64_t *lo, uint64_t *hi)
{
   struct panvk_g2_view_memo *m = panvk_g2_view_memo_at(memo, key);
   const uint32_t seq = __atomic_load_n(&m->seq, __ATOMIC_ACQUIRE);
   const uint64_t k = __atomic_load_n(&m->key, __ATOMIC_RELAXED);

   *lo = __atomic_load_n(&m->lo, __ATOMIC_RELAXED);
   *hi = __atomic_load_n(&m->hi, __ATOMIC_RELAXED);
   __atomic_thread_fence(__ATOMIC_ACQUIRE);
   return k == key && !(seq & 1) && __atomic_load_n(&m->seq, __ATOMIC_RELAXED) == seq;
}

static inline void
panvk_g2_view_memo_write(struct panvk_g2_view_memo *m, uint64_t key, uint64_t lo, uint64_t hi)
{
   const uint32_t seq = m->seq;

   __atomic_store_n(&m->seq, seq + 1, __ATOMIC_RELAXED);
   __atomic_thread_fence(__ATOMIC_RELEASE);
   __atomic_store_n(&m->key, key, __ATOMIC_RELAXED);
   __atomic_store_n(&m->lo, lo, __ATOMIC_RELAXED);
   __atomic_store_n(&m->hi, hi, __ATOMIC_RELAXED);
   __atomic_store_n(&m->seq, seq + 2, __ATOMIC_RELEASE);
}

/* With g2_views.lock held, like panvk_g2_view_memo_drop(). */
static inline void
panvk_g2_view_memo_set(struct panvk_g2_view_memo *memo, uint64_t key, uint64_t lo, uint64_t hi)
{
   panvk_g2_view_memo_write(panvk_g2_view_memo_at(memo, key), key, lo, hi);
}

/* For a key that changes hands in g2_views.ht. */
static inline void
panvk_g2_view_memo_drop(struct panvk_g2_view_memo *memo, uint64_t key)
{
   struct panvk_g2_view_memo *m = memo ? panvk_g2_view_memo_at(memo, key) : NULL;

   if (m && m->key == key)
      panvk_g2_view_memo_write(m, 0, 0, 0);
}

#endif
