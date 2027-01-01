/*
 * SPDX-License-Identifier: MIT
 *
 * PANVK_G2_VT_TRACK: which memory the fragment and compute subqueues touch, and whether a draw's
 * vertex/tiler work overlaps it.
 *
 * A barrier makes the vertex/tiler subqueue depend on everything the other two did before it.
 * The dependency only matters to a draw that reads memory they wrote, or writes memory they
 * touched. Whatever is not known counts as all of memory: work of earlier or secondary command
 * buffers, anything recorded on the compute subqueue that does not say what it writes, shaders
 * with global pointers, descriptors the CPU cannot read when the draw is recorded.
 */
#ifndef PANVK_G2_TRACK_H
#define PANVK_G2_TRACK_H

#include "panvk_buffer.h"
#include "panvk_cmd_buffer.h"
#include "panvk_cmd_desc_state.h"
#include "panvk_descriptor_set.h"
#include "panvk_g2_trace.h"
#include "panvk_g2_view_memo.h"
#include "panvk_image.h"
#include "panvk_image_view.h"
#include "panvk_shader.h"

#include "util/hash_table.h"

#if PAN_ARCH == 15

/* First of the ranges, which are sorted and lie apart, that ends at pos or after it. */
static inline uint32_t
g2_ranges_find(const struct g2_ranges *r, uint64_t pos)
{
   uint32_t a = 0, b = r->count;

   while (a < b) {
      const uint32_t m = (a + b) / 2;

      if (r->r[m].hi < pos)
         a = m + 1;
      else
         b = m;
   }
   return a;
}

/* Puts [lo, hi), which touches none of them and belongs before k, into a full set by closing the
 * smallest gap there is. Returns the range that holds it. */
static inline uint32_t
g2_ranges_squeeze(struct g2_ranges *r, uint32_t k, uint64_t lo, uint64_t hi)
{
   const uint32_t n = r->count;
   uint64_t best = UINT64_MAX;
   uint32_t at = 0;

   for (uint32_t i = 1; i < n; i++) {
      const uint64_t gap = r->r[i].lo - r->r[i - 1].hi;

      if (i != k && gap < best) {
         best = gap;
         at = i;
      }
   }
   if (k && lo - r->r[k - 1].hi <= best && (k == n || lo - r->r[k - 1].hi <= r->r[k].lo - hi)) {
      r->r[k - 1].hi = hi;
      return k - 1;
   }
   if (k < n && r->r[k].lo - hi <= best) {
      r->r[k].lo = lo;
      return k;
   }

   r->r[at - 1].hi = r->r[at].hi;
   if (at < k) {
      memmove(&r->r[at], &r->r[at + 1], (k - at - 1) * sizeof(r->r[0]));
      k--;
   } else {
      memmove(&r->r[k + 1], &r->r[k], (at - k) * sizeof(r->r[0]));
   }
   r->r[k].lo = lo;
   r->r[k].hi = hi;
   return k;
}

static inline void
g2_ranges_add(struct g2_ranges *r, uint64_t lo, uint64_t hi)
{
   if (r->all || hi <= lo)
      return;

   uint8_t *hint = &r->hint[((lo >> 20) ^ (lo >> 24) ^ (lo >> 28)) % ARRAY_SIZE(r->hint)];
   const uint32_t h = *hint;
   if (h < r->count && lo >= r->r[h].lo && lo <= r->r[h].hi) {
      if (hi <= r->r[h].hi)
         return;
      /* The next piece of the same buffer. */
      if (h + 1 == r->count || hi < r->r[h + 1].lo) {
         r->r[h].hi = hi;
         r->buf_gen[0] = r->buf_gen[1] = 0;
         return;
      }
   }

   uint32_t k = g2_ranges_find(r, lo);
   if (k < r->count && r->r[k].lo <= hi) {
      /* It touches this one, and maybe some after it: they become one. */
      if (lo < r->r[k].lo || hi > r->r[k].hi) {
         uint32_t e = k + 1;

         lo = MIN2(lo, r->r[k].lo);
         hi = MAX2(hi, r->r[k].hi);
         for (; e < r->count && r->r[e].lo <= hi; e++)
            hi = MAX2(hi, r->r[e].hi);
         r->r[k].lo = lo;
         r->r[k].hi = hi;
         if (e > k + 1) {
            memmove(&r->r[k + 1], &r->r[e], (r->count - e) * sizeof(r->r[0]));
            r->count -= e - (k + 1);
         }
         r->buf_gen[0] = r->buf_gen[1] = 0;
      }
   } else {
      if (r->count < G2_TRACK_RANGES) {
         memmove(&r->r[k + 1], &r->r[k], (r->count - k) * sizeof(r->r[0]));
         r->count++;
         r->r[k].lo = lo;
         r->r[k].hi = hi;
      } else if (!DETECT_OS_ANDROID) {
         k = g2_ranges_squeeze(r, k, lo, hi);
      } else if (k == r->count || (k && hi - r->r[k - 1].hi < r->r[k].lo - lo)) {
         /* Full: cover the gap to the nearer neighbour as well. */
         r->r[--k].hi = hi;
      } else {
         r->r[k].lo = lo;
      }
      r->buf_gen[0] = r->buf_gen[1] = 0;
   }
   *hint = k;
}

static inline bool
g2_ranges_hit(const struct g2_ranges *r, uint64_t lo, uint64_t hi)
{
   if (hi <= lo)
      return false;
   if (r->all)
      return true;
   const uint32_t k = g2_ranges_find(r, lo + 1);
   return k < r->count && r->r[k].lo < hi;
}

static inline bool
g2_ranges_empty(const struct g2_ranges *r)
{
   return !r->all && !r->count;
}

static inline void
g2_ranges_merge(struct g2_ranges *dst, const struct g2_ranges *src)
{
   if (src->all)
      dst->all = true;
   if (dst->all || !src->count)
      return;
   /* Into an empty set the adds would rebuild src entry by entry. */
   if (!dst->count) {
      memcpy(dst->r, src->r, src->count * sizeof(src->r[0]));
      dst->count = src->count;
      memcpy(dst->hint, src->hint, sizeof(dst->hint));
      dst->buf_gen[0] = dst->buf_gen[1] = 0;
      return;
   }
   /* Both are sorted, and dst mostly covers src already. */
   for (uint32_t s = 0, k = 0; s < src->count; s++) {
      const uint64_t lo = src->r[s].lo, hi = src->r[s].hi;

      while (k < dst->count && dst->r[k].hi < hi)
         k++;
      if (k < dst->count && dst->r[k].lo <= lo)
         continue;
      g2_ranges_add(dst, lo, hi);
      while (k && (k > dst->count || dst->r[k - 1].hi >= hi))
         k--;
   }
}

static inline void
g2_ranges_clear(struct g2_ranges *r)
{
   r->all = false;
   r->count = 0;
   r->buf_gen[0] = r->buf_gen[1] = 0;
}

static inline bool
g2_ranges_overlap(const struct g2_ranges *a, const struct g2_ranges *b)
{
   if (g2_ranges_empty(a) || g2_ranges_empty(b))
      return false;
   if (a->all || b->all)
      return true;
   for (uint32_t k = 0; k < b->count; k++) {
      if (g2_ranges_hit(a, b->r[k].lo, b->r[k].hi))
         return true;
   }
   return false;
}

/* Whether the ranges overlap a buffer alive now: any (which 0) or one with a device address
 * (which 1). The answer is kept until either side changes. */
static inline bool
g2_ranges_hit_bufs(struct panvk_device *dev, struct g2_ranges *r, unsigned which)
{
   struct panvk_g2_buf_list *l = &dev->g2_bufs[which];

   if (r->all)
      return true;
   if (!r->count)
      return false;
   if (r->buf_gen[which] == p_atomic_read(&l->gen))
      return r->buf_hit[which];

   simple_mtx_lock(&l->lock);
   bool hit = false;
   for (uint32_t k = 0; k < r->count && !hit; k++)
      hit = panvk_g2_bufs_hit(l, r->r[k].lo, r->r[k].hi);
   r->buf_gen[which] = l->gen;
   r->buf_hit[which] = hit;
   simple_mtx_unlock(&l->lock);
   return hit;
}

/* The buffer a use refers to. False: unknown. An empty range means nothing is bound. */
static inline bool
g2_track_use_range(const struct panvk_descriptor_state *ds, const struct panvk_g2_mem_use *u,
                   uint32_t elem, uint64_t *lo, uint64_t *hi)
{
   const struct panvk_descriptor_set *set = u->set < MAX_SETS ? ds->sets[u->set] : NULL;
   const uint32_t idx = u->index + elem;

   *lo = *hi = 0;
   if (!set)
      return false;
   if (u->dyn) {
      if (idx >= MAX_DYNAMIC_BUFFERS)
         return false;
      *lo = set->dyn_bufs[idx].dev_addr + ds->dyn_buf_offsets[u->set][idx];
      *hi = *lo + align64(set->dyn_bufs[idx].size, 16);
      return true;
   }
   if (!set->descs.host || idx >= set->desc_count)
      return false;

   struct mali_buffer_packed packed;
   memcpy(&packed, (const uint8_t *)set->descs.host + (size_t)idx * PANVK_DESCRIPTOR_SIZE,
          sizeof(packed));
   pan_unpack(&packed, BUFFER, desc);
   *lo = desc.address;
   *hi = desc.address + desc.size;
   return true;
}

/* Adds what a shader writes to w and all it touches to a. */
static inline void
g2_track_add_shader(struct g2_ranges *w, struct g2_ranges *a,
                    const struct panvk_descriptor_state *ds,
                    const struct panvk_g2_mem_info *m)
{
   if (!m->valid || m->unknown_w)
      w->all = true;
   if (!m->valid || m->unknown_w || m->unknown_r || m->global_r)
      a->all = true;
   if (a->all && w->all)
      return;
   for (uint32_t k = 0; k < m->count; k++) {
      const struct panvk_g2_mem_use *u = &m->use[k];

      for (uint32_t e = 0; e < u->count; e++) {
         uint64_t lo, hi;

         if (!g2_track_use_range(ds, u, e, &lo, &hi)) {
            a->all = true;
            if (u->write) {
               w->all = true;
               return;
            }
            break;
         }
         g2_ranges_add(a, lo, hi);
         if (u->write)
            g2_ranges_add(w, lo, hi);
      }
   }
}

/* Whether a shader run by (or copied for by) the vertex/tiler subqueue overlaps: reads against
 * w, writes against a. Returns 0, or 1 for a read, 2 for a write, 3 for something unknown. */
static inline unsigned
g2_track_shader_hits(struct panvk_device *dev, struct g2_ranges *w, const struct g2_ranges *a,
                     const struct panvk_descriptor_state *ds,
                     const struct panvk_g2_mem_info *m, bool reads_only, bool global_bufs)
{
   const bool any_w = !g2_ranges_empty(w), any_a = !g2_ranges_empty(a);

   if (!any_w && (reads_only || !any_a))
      return 0;
   if (!m->valid || (m->unknown_r && any_w) || (m->unknown_w && !reads_only && any_a))
      return 3;
   if (m->global_r && any_w && (!global_bufs || g2_ranges_hit_bufs(dev, w, 1)))
      return 3;
   for (uint32_t k = 0; k < m->count; k++) {
      const struct panvk_g2_mem_use *u = &m->use[k];
      const bool write = u->write && !reads_only;

      for (uint32_t e = 0; e < u->count; e++) {
         uint64_t lo, hi;

         if (!g2_track_use_range(ds, u, e, &lo, &hi))
            return 3;
         if (g2_ranges_hit(w, lo, hi))
            return write ? 2 : 1;
         if (write && g2_ranges_hit(a, lo, hi))
            return 2;
      }
   }
   return 0;
}

/* The memory panvk_device::g2_views has for key, into a place of the command buffer's own cache.
 * False: none. */
static inline ATTRIBUTE_NOINLINE bool
g2_view_lookup(struct panvk_device *dev, struct panvk_g2_view_memo *memo, uint64_t key,
               __typeof__(((struct panvk_g2_view_cache *)0)->e[0]) *e)
{
   uint64_t lo, hi;

   if (memo && panvk_g2_view_memo_get(memo, key, &lo, &hi)) {
      e->key = key;
      e->lo = lo;
      e->hi = hi;
      return true;
   }

   simple_mtx_lock(&dev->g2_views.lock);
   const struct panvk_image_view *view = _mesa_hash_table_u64_search(dev->g2_views.ht, key);
   if (view) {
      const bool plain = view->has_g2_plain &&
                         (key == view->g2_mem.key[1] || key == view->g2_mem.sto_key);
      e->key = key;
      e->lo = plain ? view->g2_plain.lo : view->g2_mem.lo;
      e->hi = plain ? view->g2_plain.hi : view->g2_mem.hi;
      if (memo)
         panvk_g2_view_memo_set(memo, key, e->lo, e->hi);
   }
   simple_mtx_unlock(&dev->g2_views.lock);
   return view != NULL;
}

/* The memory of the image behind a texture or storage image descriptor. False: not known. An
 * empty range (PANVK_G2_VT_TRACK bit 15) means nothing is bound: a partially bound array starts
 * out as null descriptors, and whoever loads from or stores to one touches no memory. Call
 * g2_track_views_begin() first. */
static inline bool
g2_track_desc_view(struct panvk_device *dev, struct panvk_g2_view_cache *vc,
                   const struct panvk_descriptor_state *ds, uint32_t set_index, uint32_t index,
                   uint64_t *lo, uint64_t *hi)
{
   const struct panvk_descriptor_set *set = set_index < MAX_SETS ? ds->sets[set_index] : NULL;

   if (!set || !set->descs.host || index >= set->desc_count)
      return false;

   struct mali_texture_packed packed;
   memcpy(&packed, (const uint8_t *)set->descs.host + (size_t)index * PANVK_DESCRIPTOR_SIZE,
          sizeof(packed));
   pan_unpack(&packed, TEXTURE, desc);
   if (desc.type == MALI_DESCRIPTOR_TYPE_NULL && (panvk_per_arch(g2_vt_track)() & 32768)) {
      *lo = *hi = 0;
      return true;
   }
   if (desc.type != MALI_DESCRIPTOR_TYPE_TEXTURE || !desc.surfaces)
      return false;

   const uint64_t key = desc.surfaces;
   __typeof__(vc->e[0]) *e = &vc->e[((key >> 6) ^ (key >> 12)) % ARRAY_SIZE(vc->e)];
   if (e->key != key && !g2_view_lookup(dev, vc->memo, key, e))
      return false;
   *lo = e->lo;
   *hi = e->hi;
   return true;
}

/* The memory of the image behind texture k of a shader. */
static inline bool
g2_track_view(struct panvk_device *dev, struct panvk_g2_view_cache *vc,
              const struct panvk_descriptor_state *ds, const struct panvk_g2_mem_info *m,
              uint32_t k, uint64_t *lo, uint64_t *hi)
{
   return g2_track_desc_view(dev, vc, ds, m->img[k].set, m->img[k].index, lo, hi);
}

/* Forgets the cached views when one has gone away since. A view a draw may use was made before the
 * draw is recorded and lives until after that, so looking once per draw is enough. */
static inline void
g2_track_views_begin(struct panvk_device *dev, struct panvk_g2_view_cache *vc)
{
   const uint32_t gen = p_atomic_read(&dev->g2_views.gen);

   if (vc->gen != gen) {
      memset(vc->e, 0, sizeof(vc->e));
      vc->gen = gen;
   }
}

/* Whether a texture of a shader lies in w. Anything not known counts as a hit. */
static inline bool
g2_track_image_hits(struct panvk_device *dev, struct panvk_g2_view_cache *vc,
                    const struct g2_ranges *w, const struct panvk_descriptor_state *ds,
                    const struct panvk_g2_mem_info *m)
{
   if (g2_ranges_empty(w))
      return false;
   if (!m->valid || m->img_unknown || !dev->g2_views.ht)
      return true;

   g2_track_views_begin(dev, vc);
   for (uint32_t k = 0; k < m->img_count; k++) {
      uint64_t lo, hi;

      if (!g2_track_view(dev, vc, ds, m, k, &lo, &hi) || g2_ranges_hit(w, lo, hi))
         return true;
   }
   return false;
}

/* Bit 12: adds the images a shader samples to r. False: some are not known. */
static inline bool
g2_track_image_reads(struct panvk_device *dev, struct panvk_g2_view_cache *vc, struct g2_ranges *r,
                     const struct panvk_descriptor_state *ds, const struct panvk_g2_mem_info *m)
{
   if (r->all)
      return true;
   if (!m->valid || m->img_unknown || (m->img_count && !dev->g2_views.ht))
      return false;

   bool known = true;
   g2_track_views_begin(dev, vc);
   for (uint32_t k = 0; k < m->img_count; k++) {
      uint64_t lo, hi;

      if (g2_track_view(dev, vc, ds, m, k, &lo, &hi))
         g2_ranges_add(r, lo, hi);
      else
         known = false;
   }
   return known;
}

/* Which of the two range sets a texture of a shader lies in, bit 0 and bit 1; both when not known. */
static inline uint8_t
g2_track_image_hits2(struct panvk_device *dev, struct panvk_g2_view_cache *vc,
                     const struct g2_ranges w[2], uint8_t want,
                     const struct panvk_descriptor_state *ds, const struct panvk_g2_mem_info *m)
{
   if (m->valid && !m->img_unknown && !m->img_count)
      return 0;
   if (!m->valid || m->img_unknown || !dev->g2_views.ht)
      return want;

   uint8_t hit = 0;
   g2_track_views_begin(dev, vc);
   for (uint32_t k = 0; k < m->img_count && hit != want; k++) {
      uint64_t lo, hi;

      if (!g2_track_view(dev, vc, ds, m, k, &lo, &hi))
         return want;
      for (unsigned i = 0; i < 2; i++) {
         if ((want & BITFIELD_BIT(i)) && g2_ranges_hit(&w[i], lo, hi))
            hit |= BITFIELD_BIT(i);
      }
   }
   return hit;
}

/* Bit 6: what the vertex shader of a draw touches although the vertex/tiler subqueue has not
 * waited for everything before this command buffer yet. Buffers it reads are not listed. */
static inline void
g2_track_early(struct panvk_device *dev, struct panvk_g2_view_cache *vc, struct g2_track *t,
               const struct panvk_descriptor_state *ds, const struct panvk_shader_desc_info *desc,
               bool reads_images)
{
   const struct panvk_g2_mem_info *m = &desc->g2_mem;
   if (!m->valid || m->unknown_r) {
      t->early_all |= G2_EARLY_SHADER;
      return;
   }
   t->early_w |= !desc->g2_no_buffer_writes;
   if (!reads_images || t->early_img.all)
      return;
   if (m->img_unknown || !dev->g2_views.ht) {
      t->early_img.all = true;
      return;
   }

   if (!m->img_count)
      return;

   g2_track_views_begin(dev, vc);
   for (uint32_t k = 0; k < m->img_count; k++) {
      uint64_t lo, hi;

      if (g2_track_view(dev, vc, ds, m, k, &lo, &hi))
         g2_ranges_add(&t->early_img, lo, hi);
      else {
         t->early_img.all = true;
         return;
      }
   }
}

/* The vertex/tiler subqueue waited for everything the barriers so far ask of it. */
static inline void
g2_track_settle(struct g2_track *t)
{
   t->pend = 0;
   t->c_through = false;
   for (uint32_t x = 0; x < PANVK_SUBQUEUE_COUNT; x++) {
      g2_ranges_clear(&t->w[x][0]);
      g2_ranges_clear(&t->a[x][0]);
   }
}

/* A barrier makes the vertex/tiler subqueue wait for the subqueues in mask. One that is not
 * among them may still come before it through one that is: its work so far counts as well, but
 * stays listed as work no wait of the vertex/tiler subqueue itself has covered. */
static inline void
g2_track_barrier(struct g2_track *t, uint32_t mask)
{
   if (!mask)
      return;
   t->pend |= mask;
   if (mask & BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE)) {
      t->c_through = false;
      t->compute_buffers_tracked = false;
   } else if (!g2_ranges_empty(&t->w[PANVK_SUBQUEUE_COMPUTE][1]) ||
              !g2_ranges_empty(&t->a[PANVK_SUBQUEUE_COMPUTE][1]))
      t->c_through = true;
   for (uint32_t x = 0; x < PANVK_SUBQUEUE_COUNT; x++) {
      /* Slot 0 holds what render passes write (g2_track_attachment()). */
      const bool direct = mask & BITFIELD_BIT(x ? x : PANVK_SUBQUEUE_FRAGMENT);

      g2_ranges_merge(&t->w[x][0], &t->w[x][1]);
      g2_ranges_merge(&t->a[x][0], &t->a[x][1]);
      if (direct) {
         g2_ranges_clear(&t->w[x][1]);
         g2_ranges_clear(&t->a[x][1]);
      }
   }
}

/* Memory of an image a render pass writes: a buffer may alias it. */
static inline void
g2_track_attachment(struct g2_track *t, const struct vk_image *vk)
{
   const struct panvk_image *img = container_of(vk, struct panvk_image, vk);
   struct g2_ranges *w = &t->w[PANVK_SUBQUEUE_VERTEX_TILER][1];

   for (uint32_t p = 0; p < img->plane_count; p++) {
      const struct pan_image_layout *layout = &img->planes[p].plane.layout;
      const uint64_t base = img->planes[p].plane.base;
      const uint64_t end = base + layout->slices[0].offset_B + layout->data_size_B;

      if (!base || img->sparse.device_address) {
         w->all = t->cw[1].all = t->ca[1].all = true;
      } else {
         g2_ranges_add(w, base, end);
         g2_ranges_add(&t->cw[1], base, end);
         g2_ranges_add(&t->ca[1], base, end);
      }
   }
}

static inline void
g2_track_unknown(struct g2_track *t, unsigned x)
{
   t->w[x][1].all = t->a[x][1].all = true;
   if (x == PANVK_SUBQUEUE_FRAGMENT)
      t->cw[1].all = t->ca[1].all = true;
}

/* Bit 11: the compute subqueue defers a wait on the fragment subqueue up to where that stands now,
 * so all fragment work so far counts. */
static inline void
g2_track_cf_defer(struct g2_track *t)
{
   g2_ranges_merge(&t->cw[0], &t->cw[1]);
   g2_ranges_merge(&t->ca[0], &t->ca[1]);
   g2_ranges_merge(&t->cv[0], &t->cv[1]);
   g2_ranges_clear(&t->cw[1]);
   g2_ranges_clear(&t->ca[1]);
   g2_ranges_clear(&t->cv[1]);
   g2_ranges_merge(&t->cp[0], &t->cp[1]);
   g2_ranges_clear(&t->cp[1]);
   t->ci_unknown[0] |= t->ci_unknown[1];
   t->ci_unknown[1] = false;
}

/* The same for the vertex/tiler subqueue (PANVK_G2_VT_ASYNC bit 2). */
static inline void
g2_track_cv_defer(struct g2_track *t)
{
   g2_ranges_merge(&t->vr[0], &t->vr[1]);
   g2_ranges_clear(&t->vr[1]);
}

/* Two addresses may stand for the same memory, which comparing addresses would miss. */
static inline bool
g2_track_aliased(struct panvk_device *dev)
{
   return p_atomic_read(&dev->g2_sparse_buffer_seen) || p_atomic_read(&dev->g2_host_imports) > 1;
}

/* PANVK_G2_SEC_TRACK: whether the vertex/tiler work of a secondary command buffer has to wait for
 * what slot x of t lists, work before barriers that left the wait pending. Its draws were listed as those of a primary that go
 * ahead of earlier command buffers are (g2_track_early(), g2_track_early_reads()). */
static inline enum panvk_g2_track_why
g2_track_sec_needs(struct panvk_device *dev, struct g2_track *t, const struct g2_track *sec,
                   uint32_t x, unsigned opts)
{
   struct g2_ranges *w = &t->w[x][0];

   if (sec->early_w)
      return PANVK_G2_TRACK_VS_WRITE;
   if (sec->early_all)
      return PANVK_G2_TRACK_SHADER;
   if (g2_ranges_empty(w))
      return PANVK_G2_TRACK_NONE;
   if (w->all || g2_track_aliased(dev))
      return PANVK_G2_TRACK_UNKNOWN;
   if (g2_ranges_overlap(w, &sec->early_img))
      return PANVK_G2_TRACK_TEX;
   if (sec->early_r_all)
      return g2_ranges_hit_bufs(dev, w, 0) ? PANVK_G2_TRACK_SHADER : PANVK_G2_TRACK_NONE;
   if (sec->early_global && g2_ranges_hit_bufs(dev, w, (opts & 128) ? 1 : 0))
      return PANVK_G2_TRACK_SHADER;
   return g2_ranges_overlap(w, &sec->early_r) ? PANVK_G2_TRACK_VS_READ : PANVK_G2_TRACK_NONE;
}

/* What the vertex/tiler work of a secondary did ahead of waits the primary leaves to its
 * submission. */
static inline void
g2_track_sec_early(struct g2_track *t, const struct g2_track *sec, unsigned opts)
{
   t->early_all |= sec->early_all;
   t->early_w |= sec->early_w;
   g2_ranges_merge(&t->early_img, &sec->early_img);
   if (!(opts & 1024))
      return;
   t->early_global |= sec->early_global;
   t->early_r_all |= sec->early_r_all;
   if (!t->early_r_all)
      g2_ranges_merge(&t->early_r, &sec->early_r);
}

/* What the fragment work of a secondary touched. The attachments were listed when the render pass
 * began. compute: the lists for the compute subqueue, too. */
static inline void
g2_track_sec_merge(struct g2_track *t, const struct g2_track *sec, bool compute)
{
   const uint32_t f = PANVK_SUBQUEUE_FRAGMENT;

   g2_ranges_merge(&t->w[f][1], &sec->w[f][1]);
   g2_ranges_merge(&t->a[f][1], &sec->a[f][1]);
   if (!compute) {
      t->cw[1].all = t->ca[1].all = t->vr[1].all = true;
      return;
   }
   g2_ranges_merge(&t->cw[1], &sec->cw[1]);
   g2_ranges_merge(&t->ca[1], &sec->ca[1]);
   g2_ranges_merge(&t->cv[1], &sec->cv[1]);
   g2_ranges_merge(&t->cp[1], &sec->cp[1]);
   g2_ranges_merge(&t->vr[1], &sec->vr[1]);
   t->ci_unknown[1] |= sec->ci_unknown[1];
}

/* Bit 11: the compute subqueue waits for the fragment work in [0]. */
static inline void
g2_track_cf_waited(struct g2_track *t)
{
   g2_ranges_clear(&t->cw[0]);
   g2_ranges_clear(&t->ca[0]);
   g2_ranges_clear(&t->cv[0]);
   g2_ranges_clear(&t->cp[0]);
   t->ci_unknown[0] = false;
   t->cf_for_vt = false;
}

/* PANVK_G2_VT_ASYNC bit 2: and for the vertex/tiler work in [0]. */
static inline void
g2_track_cv_waited(struct g2_track *t)
{
   g2_ranges_clear(&t->vr[0]);
   t->cv_for_frag = false;
}

/* Bit 11: whether a copy that writes [w0, w1) and reads [r0, r1) can go ahead of the fragment
 * work the compute subqueue has not waited for. */
static inline bool
g2_track_cf_clear(const struct g2_track *t, const uint64_t *w, const uint64_t *r)
{
   return !t->cf_for_vt && !g2_ranges_hit(&t->ca[0], w[0], w[1]) && !g2_ranges_hit(&t->cv[0], w[0], w[1]) &&
          !g2_ranges_hit(&t->cw[0], r[0], r[1]);
}

/* Bit 12: why a dispatch has to wait for fragment work, or for vertex/tiler work, before it. */
enum g2_ahead_why {
   G2_AHEAD_OK,
   G2_AHEAD_SHADER,   /* it is not known what the shader touches */
   G2_AHEAD_IMAGES,   /* nor which images */
   G2_AHEAD_ALIASED,
   G2_AHEAD_BUF_R,    /* it reads a buffer that work writes */
   G2_AHEAD_BUF_W,    /* it writes a buffer that work touches */
   G2_AHEAD_TEX,      /* it samples an image that work writes */
   G2_AHEAD_SIMG,     /* a storage image that work writes, or reads when it is written */
   G2_AHEAD_FS_IMAGES,/* it writes an image, and that work samples unknown ones */
   G2_AHEAD_ARGS,     /* indirect arguments or a predicate that work writes */
   G2_AHEAD_STAND_IN,
   G2_AHEAD_COUNT,
};

/* Bit 12: whether a dispatch that reads [args, args + 12) can go ahead of the fragment work the
 * compute subqueue has not waited for (vt false), and the vertex/tiler work a wait on it stands
 * for, or of the vertex/tiler work it has not waited for (vt true, with PANVK_G2_VT_ASYNC bit 2).
 * The latter writes no memory: after a vertex shader that does vr says all of it. */
static inline enum g2_ahead_why
g2_track_dispatch_ahead(struct panvk_device *dev, struct panvk_g2_view_cache *vc,
                        struct g2_track *t, const struct panvk_descriptor_state *ds,
                        const struct panvk_g2_mem_info *m, uint64_t args, uint64_t cond, bool vt)
{
   struct g2_ranges *w = &t->cw[0];
   const struct g2_ranges *a = vt ? &t->vr[0] : &t->ca[0], *v = vt ? &t->vr[0] : &t->cv[0],
                          *p = vt ? &t->vr[0] : &t->cp[0];

   if (g2_track_aliased(dev))
      return G2_AHEAD_ALIASED;
   if (vt ? t->cv_for_frag : (w->all || a->all))
      return G2_AHEAD_STAND_IN;
   if (!m->valid || m->unknown_r || m->unknown_w)
      return G2_AHEAD_SHADER;
   if (m->img_unknown || ((m->img_count || m->simg_count) && !dev->g2_views.ht))
      return G2_AHEAD_IMAGES;

   if (!vt) {
      if ((args && g2_ranges_hit(w, args, args + 12)) ||
          (cond && g2_ranges_hit(w, cond, cond + 4)))
         return G2_AHEAD_ARGS;
      if (m->global_r && g2_ranges_hit_bufs(dev, w, 1))
         return G2_AHEAD_BUF_R;
   }
   for (uint32_t k = 0; k < m->count; k++) {
      const struct panvk_g2_mem_use *u = &m->use[k];

      if (vt && !u->write)
         continue;
      for (uint32_t e = 0; e < u->count; e++) {
         uint64_t lo, hi;

         if (!g2_track_use_range(ds, u, e, &lo, &hi))
            return G2_AHEAD_SHADER;
         if (!vt && g2_ranges_hit(w, lo, hi))
            return G2_AHEAD_BUF_R;
         if (u->write && (g2_ranges_hit(a, lo, hi) || g2_ranges_hit(v, lo, hi) ||
                          g2_ranges_hit(p, lo, hi)))
            return G2_AHEAD_BUF_W;
      }
   }

   g2_track_views_begin(dev, vc);
   for (uint32_t k = 0; !vt && k < m->img_count; k++) {
      uint64_t lo, hi;

      if (!g2_track_view(dev, vc, ds, m, k, &lo, &hi))
         return G2_AHEAD_IMAGES;
      if (g2_ranges_hit(w, lo, hi))
         return G2_AHEAD_TEX;
   }
   for (uint32_t k = 0; k < m->simg_count; k++) {
      uint64_t lo, hi;

      if (vt && !m->simg[k].write)
         continue;
      if (!g2_track_desc_view(dev, vc, ds, m->simg[k].set, m->simg[k].index, &lo, &hi))
         return G2_AHEAD_IMAGES;
      if (!vt && g2_ranges_hit(w, lo, hi))
         return G2_AHEAD_SIMG;
      if (m->simg[k].write) {
         if (!vt && t->ci_unknown[0])
            return G2_AHEAD_FS_IMAGES;
         if (g2_ranges_hit(a, lo, hi) || g2_ranges_hit(v, lo, hi) || g2_ranges_hit(p, lo, hi))
            return G2_AHEAD_SIMG;
      }
   }
   return G2_AHEAD_OK;
}

/* The same for vkCmdFillBuffer, which only writes [lo, hi). */
static inline enum g2_ahead_why
g2_track_fill_ahead(struct panvk_device *dev, const struct g2_track *t, uint64_t lo, uint64_t hi,
                    bool vt)
{
   if (g2_track_aliased(dev))
      return G2_AHEAD_ALIASED;
   if (vt)
      return t->cv_for_frag ? G2_AHEAD_STAND_IN
             : g2_ranges_hit(&t->vr[0], lo, hi) ? G2_AHEAD_BUF_W : G2_AHEAD_OK;
   if (t->cw[0].all || t->ca[0].all)
      return G2_AHEAD_STAND_IN;
   return g2_ranges_hit(&t->cw[0], lo, hi) || g2_ranges_hit(&t->ca[0], lo, hi) ||
          g2_ranges_hit(&t->cv[0], lo, hi) || g2_ranges_hit(&t->cp[0], lo, hi) ?
             G2_AHEAD_BUF_W : G2_AHEAD_OK;
}

/* Bit 11: the vertex/tiler subqueue waits for the subqueues in mask only; what it still defers
 * stays listed. Slot 0 (render pass writes) goes with the fragment subqueue. */
static inline void
g2_track_settle_some(struct g2_track *t, uint32_t mask)
{
   t->pend &= ~mask;
   for (uint32_t x = 0; x < PANVK_SUBQUEUE_COUNT; x++) {
      if (!(mask & BITFIELD_BIT(x ? x : PANVK_SUBQUEUE_FRAGMENT)))
         continue;
      g2_ranges_clear(&t->w[x][0]);
      g2_ranges_clear(&t->a[x][0]);
   }
}

#endif
#endif
