/*
 * Copyright (C) 2021 Icecream95
 * SPDX-License-Identifier: MIT
 */

/* A nodearray is an array type that is either sparse or dense, depending on
 * the number of elements.
 *
 * When the number of elements is over a threshold (max_sparse), the dense mode
 * is used, and the nodearray is an array in pages, of which only those with
 * something in them are there: what interferes with a node is mostly close to
 * it, and of the tens of kilobytes for a whole array of a big shader one in
 * ten would be in use.
 *
 * In sparse mode, the array has elements with a node index and a value, in no
 * particular order. A node may appear more than once, and then its value is all
 * of them ORed together. Nonexistent elements are treated as zero.
 *
 * Adding an element is therefore an append, which matters as the interference
 * graph of a large shader has a million of them.
 *
 * Function names follow ARM instruction names: orr does *elem |= value.
 */

#ifndef __BIFROST_NODEARRAY_H
#define __BIFROST_NODEARRAY_H

#include <stdint.h>

#include "bi_scratch.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A value that may be stored in a nodearray element, used directly for dense
 * elements and included into sparse elements.
 */
typedef uint16_t nodearray_value;

#define NODEARRAY_MAX_VALUE 0xffff

/* Type storing sparse nodearray elements, consisting of a nodearray_value at
 * the bottom and a nodearray_key at the top.
 */
typedef uint64_t nodearray_sparse;

/* Values in a page */
#define NODEARRAY_PAGE 64

typedef struct {
   union {
      nodearray_sparse *sparse;
      nodearray_value **pages;
   };
   unsigned size;
   unsigned sparse_capacity;
} nodearray;

#define nodearray_pages(a) DIV_ROUND_UP((a)->size, NODEARRAY_PAGE)

#define nodearray_sparse_foreach(buf, elem)                                    \
   for (nodearray_sparse *elem = (buf)->sparse;                                \
        elem < (buf)->sparse + (buf)->size; elem++)

#define nodearray_dense_foreach_page(buf, p, page)                             \
   for (unsigned p = 0; p < nodearray_pages(buf); ++p)                         \
      for (nodearray_value *page = (buf)->pages[p]; page; page = NULL)

static inline bool
nodearray_is_sparse(const nodearray *a)
{
   return a->sparse_capacity != ~0U;
}

static inline void
nodearray_init(nodearray *a)
{
   memset(a, 0, sizeof(nodearray));
}

/* All of them have to use the same pool */
static inline void
nodearray_reset(struct bi_pool *pool, nodearray *a)
{
   if (nodearray_is_sparse(a)) {
      bi_pool_free(pool, a->sparse, a->sparse_capacity * sizeof(*a->sparse));
   } else {
      nodearray_dense_foreach_page(a, p, page)
         bi_pool_free(pool, page, NODEARRAY_PAGE * sizeof(*page));
      bi_pool_free(pool, a->pages, nodearray_pages(a) * sizeof(*a->pages));
   }

   nodearray_init(a);
}

static inline nodearray_sparse
nodearray_encode(unsigned key, nodearray_value value)
{
   static_assert(sizeof(nodearray_value) == sizeof(uint16_t), "sizes mismatch");
   return ((nodearray_sparse)key << 16) | value;
}

static inline unsigned
nodearray_sparse_key(const nodearray_sparse *elem)
{
   static_assert(sizeof(nodearray_value) == sizeof(uint16_t), "sizes mismatch");
   return *elem >> 16;
}

static inline nodearray_value
nodearray_sparse_value(const nodearray_sparse *elem)
{
   return *elem & NODEARRAY_MAX_VALUE;
}

/* Dense mode */
static inline nodearray_value
nodearray_dense_get(const nodearray *a, unsigned key)
{
   const nodearray_value *page = a->pages[key / NODEARRAY_PAGE];

   return page ? page[key % NODEARRAY_PAGE] : 0;
}

static inline void
nodearray_dense_orr(struct bi_pool *pool, nodearray *a, unsigned key,
                    nodearray_value value)
{
   nodearray_value **page = &a->pages[key / NODEARRAY_PAGE];

   if (unlikely(!*page)) {
      *page = (nodearray_value *)bi_pool_alloc(pool, NODEARRAY_PAGE * sizeof(**page));
      memset(*page, 0, NODEARRAY_PAGE * sizeof(**page));
   }

   (*page)[key % NODEARRAY_PAGE] |= value;
}

static inline void
nodearray_orr(struct bi_pool *pool, nodearray *a, unsigned key,
              nodearray_value value, unsigned max_sparse, unsigned max)
{
   assert(key < max);

   if (!value)
      return;

   if (nodearray_is_sparse(a)) {
      if (a->size < max_sparse && (a->size + 1) < max / 4) {
         if (a->size == a->sparse_capacity) {
            const unsigned capacity = MAX2(a->sparse_capacity * 2, 32);
            nodearray_sparse *sparse = (nodearray_sparse *)bi_pool_alloc(
               pool, capacity * sizeof(nodearray_sparse));

            if (a->size)
               memcpy(sparse, a->sparse, a->size * sizeof(nodearray_sparse));
            bi_pool_free(pool, a->sparse, a->sparse_capacity * sizeof(nodearray_sparse));
            a->sparse = sparse;
            a->sparse_capacity = capacity;
         }

         a->sparse[a->size++] = nodearray_encode(key, value);
         return;
      }

      /* There are too many elements, so convert to a dense array */
      nodearray old = *a;

      a->size = max;
      a->sparse_capacity = ~0U;
      a->pages = (nodearray_value **)bi_pool_alloc(pool, nodearray_pages(a) * sizeof(*a->pages));
      memset(a->pages, 0, nodearray_pages(a) * sizeof(*a->pages));

      nodearray_sparse_foreach(&old, x) {
         assert(nodearray_sparse_key(x) < max);
         nodearray_dense_orr(pool, a, nodearray_sparse_key(x), nodearray_sparse_value(x));
      }

      bi_pool_free(pool, old.sparse, old.sparse_capacity * sizeof(nodearray_sparse));
   }

   nodearray_dense_orr(pool, a, key, value);
}

/* Zero an element and return what it was */
static inline nodearray_value
nodearray_clear(nodearray *a, unsigned key)
{
   nodearray_value value = 0;

   if (nodearray_is_sparse(a)) {
      for (unsigned i = 0; i < a->size;) {
         if (nodearray_sparse_key(&a->sparse[i]) == key) {
            value |= nodearray_sparse_value(&a->sparse[i]);
            a->sparse[i] = a->sparse[--a->size];
         } else {
            ++i;
         }
      }
   } else if (a->pages[key / NODEARRAY_PAGE]) {
      value = a->pages[key / NODEARRAY_PAGE][key % NODEARRAY_PAGE];
      a->pages[key / NODEARRAY_PAGE][key % NODEARRAY_PAGE] = 0;
   }

   return value;
}

#ifdef __cplusplus
} /* extern C */
#endif

#endif
