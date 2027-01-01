/*
 * Copyright (C) 2026 Mali G2 PanVK contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef BI_SCRATCH_H
#define BI_SCRATCH_H

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "util/bitscan.h"
#include "util/macros.h"
#include "util/u_math.h"

/* With the address sanitizer blocks are not kept, so that it sees what is used for too long */
#if defined(__SANITIZE_ADDRESS__)
#define BI_SCRATCH_KEEP false
#elif defined(__has_feature)
#define BI_SCRATCH_KEEP (!__has_feature(address_sanitizer))
#else
#define BI_SCRATCH_KEEP true
#endif

/* Big blocks of memory that one pass is done with, for the next. Given back to the allocator they
 * often go back to the system, and then every page of the next block costs a fault, which takes
 * longer than what the passes do with it. Lives as long as the compile of one shader. */
struct bi_scratch {
   struct bi_scratch_block {
      void *mem;
      size_t size;
   } blocks[64];
   unsigned count;
};

static inline void
bi_scratch_fini(struct bi_scratch *s)
{
   for (unsigned i = 0; i < s->count; ++i)
      free(s->blocks[i].mem);
   s->count = 0;
}

static inline struct bi_scratch_block
bi_scratch_find(struct bi_scratch *s, size_t size)
{
   signed best = -1, outgrown = -1;

   for (unsigned i = 0; s && i < s->count; ++i) {
      const size_t have = s->blocks[i].size;

      if (have < size) {
         if (have >= size / 4 && (outgrown < 0 || have > s->blocks[outgrown].size))
            outgrown = i;
      } else if (have / 8 <= size && (best < 0 || have < s->blocks[best].size)) {
         best = i;
      }
   }

   if (best >= 0) {
      const struct bi_scratch_block block = s->blocks[best];
      s->blocks[best] = s->blocks[--s->count];
      return block;
   }

   /* This one takes its place */
   if (outgrown >= 0) {
      free(s->blocks[outgrown].mem);
      s->blocks[outgrown] = s->blocks[--s->count];
   }

   /* Some more, as the next request is often for a little more */
   size = align64(MAX2(size, 64), MAX2(util_next_power_of_two64(size) / 8, 64));
   return (struct bi_scratch_block){malloc(size), size};
}

/* The block has at least `size` bytes, with anything in them. Without a scratch this is malloc(). */
static inline struct bi_scratch_block
bi_scratch_take(struct bi_scratch *s, size_t size)
{
   const struct bi_scratch_block block = bi_scratch_find(s, size);

#ifndef NDEBUG
   /* So that whoever needs zeroes notices */
   memset(block.mem, 0xd5, block.size);
#endif
   return block;
}

static inline void
bi_scratch_give(struct bi_scratch *s, struct bi_scratch_block block)
{
   if (!block.mem)
      return;

   if (BI_SCRATCH_KEEP && s && s->count < ARRAY_SIZE(s->blocks))
      s->blocks[s->count++] = block;
   else
      free(block.mem);
}

/* For an array that turned out too small: a block of at least twice the size with the same bytes */
static inline void
bi_scratch_grow(struct bi_scratch *s, struct bi_scratch_block *block)
{
   const struct bi_scratch_block larger = bi_scratch_take(s, MAX2(block->size * 2, 4096));

   if (block->size)
      memcpy(larger.mem, block->mem, block->size);
   bi_scratch_give(s, *block);
   *block = larger;
}

/* Many small arrays that grow and go, in sizes of a power of two, from blocks of the above. All of
 * them are gone after bi_pool_fini(). */
struct bi_pool {
   struct bi_scratch *scratch;
   struct bi_scratch_block *blocks;
   unsigned count, capacity;
   size_t total;

   /* What is left of the last block */
   uint8_t *next;
   size_t left;

   /* By the logarithm of the size, linked through their first bytes */
   void *unused[32];
};

static inline void
bi_pool_init(struct bi_pool *pool, struct bi_scratch *scratch)
{
   memset(pool, 0, sizeof(*pool));
   pool->scratch = scratch;
}

static inline void
bi_pool_fini(struct bi_pool *pool)
{
   for (unsigned i = 0; i < pool->count; ++i)
      bi_scratch_give(pool->scratch, pool->blocks[i]);
   free(pool->blocks);
   bi_pool_init(pool, pool->scratch);
}

static inline unsigned
bi_pool_class(size_t size)
{
   return MAX2(util_logbase2_ceil64(size), 4);
}

/* For something that stays, of any size that is a multiple of 8. Not cleared either. */
static inline void *
bi_pool_bump(struct bi_pool *pool, size_t size)
{
   if (pool->left < size) {
      const size_t want = MAX2(size, CLAMP(pool->total, 64 * 1024, 4096 * 1024));

      if (pool->count == pool->capacity) {
         pool->capacity = MAX2(pool->capacity * 2, 16);
         pool->blocks = (struct bi_scratch_block *)realloc(
            pool->blocks, pool->capacity * sizeof(*pool->blocks));
      }

      const struct bi_scratch_block block = bi_scratch_take(pool->scratch, want);
      pool->blocks[pool->count++] = block;
      pool->next = (uint8_t *)block.mem;
      pool->left = block.size;
      pool->total += block.size;
   }

   void *mem = pool->next;
   pool->next += size;
   pool->left -= size;
   return mem;
}

/* Not cleared */
static inline void *
bi_pool_alloc(struct bi_pool *pool, size_t size)
{
   const unsigned c = bi_pool_class(size);
   void *mem = pool->unused[c];

   assert(c < ARRAY_SIZE(pool->unused));
   if (!mem)
      return bi_pool_bump(pool, (size_t)1 << c);

   memcpy(&pool->unused[c], mem, sizeof(void *));
   return mem;
}

/* size: what it was allocated with */
static inline void
bi_pool_free(struct bi_pool *pool, void *mem, size_t size)
{
   if (!mem)
      return;

   const unsigned c = bi_pool_class(size);
   memcpy(mem, &pool->unused[c], sizeof(void *));
   pool->unused[c] = mem;
}

#endif
