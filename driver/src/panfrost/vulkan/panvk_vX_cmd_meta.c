/*
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2025 Arm Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "kmod/kbase_kmod.h"
#include "panvk_bc_emu.h"
#include "panvk_buffer.h"
#include "panvk_cmd_meta.h"
#include "panvk_g2_trace.h"
#include "panvk_entrypoints.h"
#include "panvk_meta.h"
#include "panvk_tracepoints.h"
#include "vk_common_entrypoints.h"
#if PAN_ARCH >= 10
#include "csf/panvk_instr.h"
#endif

#include "panvk_cmd_precomp.h"
#include "libpan.h"
#include "libpan_copy.h"
#include "libpan_dgc.h"

/* PANVK_G2_SKIP_OPS (debug.mesa.panvk.g2.skip.ops), wrong results, for measuring only: bit 0
 * drops vkCmdClearAttachments, bit 1 drops vkCmdCopyImage2 to AFBC (graphics) destinations. */
DEBUG_GET_ONCE_NUM_OPTION(g2_skip_ops, "PANVK_G2_SKIP_OPS", 0)

#if PAN_ARCH == 15
/* PANVK_G2_CLEAR_MERGE (debug.mesa.panvk.g2.clear.merge), default 0. Bit 0: a colour
 * vkCmdClearAttachments that covers the whole render area and all layers, recorded before the
 * pass has drawn anything, becomes the clear of the pass for that attachment instead of a
 * rectangle with a fragment shader. Nothing has been rendered yet, so the attachment's load
 * (clear, load or none) would be overwritten everywhere inside the render area anyway: the pass
 * then starts from the new clear value, the preload of that attachment goes away, and a pass
 * with nothing but such clears needs no vertex / tiler job. Tears of the Kingdom clears single
 * G-buffer attachments this way about 12 times per frame (1.2 M quads). */
DEBUG_GET_ONCE_NUM_OPTION(g2_clear_merge, "PANVK_G2_CLEAR_MERGE", 0)

static bool
g2_clear_merge_allowed(const struct panvk_cmd_buffer *cmdbuf, uint32_t rect_count,
                       const VkClearRect *rects)
{
   const struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   const struct pan_fb_bbox ra = render->fb.layout.render_area_px;

   if (!(debug_get_option_g2_clear_merge() & 1) || rect_count != 1)
      return false;

   /* The framebuffer descriptor carries the load state: once it exists (first draw, a resumed
    * pass, a secondary command buffer inside the pass) the clear is a draw like any other. */
   if (render->fbds.gpu || render->tiler ||
       cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
       (render->flags & (VK_RENDERING_RESUMING_BIT | VK_RENDERING_SUSPENDING_BIT)))
      return false;

   /* vkCmdClearAttachments is subject to conditional rendering, the pass clear is not. */
   if (cmdbuf->state.cond_render.enabled || render->view_mask)
      return false;

   const VkClearRect *r = &rects[0];

   return r->baseArrayLayer == 0 && r->layerCount >= render->layer_count &&
          r->rect.offset.x <= (int32_t)ra.min_x && r->rect.offset.y <= (int32_t)ra.min_y &&
          (int64_t)r->rect.offset.x + r->rect.extent.width > ra.max_x &&
          (int64_t)r->rect.offset.y + r->rect.extent.height > ra.max_y;
}
#endif

static bool
copy_to_image_use_gfx_pipeline(struct panvk_image *dst_img)
{
   /* Don't force gfx-based copies if the format is bigger than 32-bit. */
   if (PANVK_DEBUG(COPY_GFX) &&
       vk_format_get_blocksize(dst_img->vk.format) <= 4)
      return true;

   /* Writes to AFBC images must go through the graphics pipeline. */
   if (drm_is_afbc(dst_img->vk.drm_format_mod))
      return true;

   return false;
}

#if PAN_ARCH >= 10
/* Compute copies bypass framebuffer CRC tracking, so writes touching the
 * mip-0 CRC region must invalidate its state explicitly.
 */
static bool
copy_buffer_to_image_touches_crc(const struct panvk_image *dst_img,
                                 const VkCopyDeviceMemoryImageInfoKHR *info)
{
   if (!panvk_image_plane_crc_header_addr(dst_img))
      return false;

   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageSubresourceLayers *dst = &info->pRegions[i].imageSubresource;

      if (dst->mipLevel == 0 &&
          panvk_plane_index(dst_img, dst->aspectMask) == 0)
         return true;
   }

   return false;
}

static bool
copy_image_touches_crc(const struct panvk_image *dst_img,
                       const VkCopyImageInfo2 *info)
{
   if (!panvk_image_plane_crc_header_addr(dst_img))
      return false;

   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageSubresourceLayers *dst = &info->pRegions[i].dstSubresource;

      if (dst->mipLevel == 0 &&
          panvk_plane_index(dst_img, dst->aspectMask) == 0)
         return true;
   }

   return false;
}
#endif /* PAN_ARCH >= 10 */

#if PAN_ARCH == 15
#include "csf/panvk_g2_track.h"
#include "pan_afbc.h"

/* PANVK_G2_AFBC_RAWCOPY (debug.mesa.panvk.g2.afbc.rawcopy), default 0. 1: vkCmdCopyImage2
 * between two AFBC images of the same 64-bit colour format and modifier (16x16 superblocks,
 * tiled headers, sparse body) copies the superblocks as they are on the compute subqueue
 * (panlib_afbc_copy64) instead of decoding them in a fragment shader and encoding them again.
 * Every region has to start on a superblock in both images and end on one, or at the edge of
 * the destination, so no destination texel outside the region changes. Lost Odyssey Recomp copies
 * its 1921x1104 RGBA16F target into a 1921x1080 texture five times a frame. */
DEBUG_GET_ONCE_NUM_OPTION(g2_afbc_rawcopy, "PANVK_G2_AFBC_RAWCOPY", 0)

static bool
g2_rawcopy_mod_ok(uint64_t mod)
{
   const uint64_t flags = mod & BITFIELD64_MASK(52);
   const uint64_t allowed = AFBC_FORMAT_MOD_BLOCK_SIZE_MASK | AFBC_FORMAT_MOD_YTR |
                            AFBC_FORMAT_MOD_SPARSE | AFBC_FORMAT_MOD_TILED |
                            AFBC_FORMAT_MOD_SC;

   return drm_is_afbc(mod) &&
          (flags & AFBC_FORMAT_MOD_BLOCK_SIZE_MASK) == AFBC_FORMAT_MOD_BLOCK_SIZE_16x16 &&
          (flags & AFBC_FORMAT_MOD_TILED) && (flags & AFBC_FORMAT_MOD_SPARSE) &&
          !(flags & ~allowed);
}

static bool
g2_afbc_rawcopy(struct panvk_cmd_buffer *cmdbuf, struct panvk_image *src,
                struct panvk_image *dst, const VkCopyImageInfo2 *info)
{
   if (!debug_get_option_g2_afbc_rawcopy())
      return false;
   if (src->vk.format != dst->vk.format ||
       src->vk.drm_format_mod != dst->vk.drm_format_mod ||
       !g2_rawcopy_mod_ok(dst->vk.drm_format_mod) || src->plane_count != 1 ||
       dst->plane_count != 1 || vk_format_is_compressed(dst->vk.format) ||
       vk_format_is_depth_or_stencil(dst->vk.format) ||
       util_format_get_blocksize(dst->planes[0].image.props.format) != 8 ||
       src->vk.image_type != VK_IMAGE_TYPE_2D || dst->vk.image_type != VK_IMAGE_TYPE_2D ||
       src->vk.samples != VK_SAMPLE_COUNT_1_BIT || dst->vk.samples != VK_SAMPLE_COUNT_1_BIT ||
       !src->planes[0].plane.base || !dst->planes[0].plane.base ||
       src->sparse.device_address || dst->sparse.device_address)
      return false;

   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageCopy2 *r = &info->pRegions[i];
      const uint32_t w = u_minify(dst->vk.extent.width, r->dstSubresource.mipLevel);
      const uint32_t h = u_minify(dst->vk.extent.height, r->dstSubresource.mipLevel);

      if (r->srcSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
          r->dstSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
          vk_image_subresource_layer_count(&src->vk, &r->srcSubresource) !=
             vk_image_subresource_layer_count(&dst->vk, &r->dstSubresource) ||
          r->extent.depth != 1 || r->srcOffset.z || r->dstOffset.z ||
          ((r->srcOffset.x | r->srcOffset.y | r->dstOffset.x | r->dstOffset.y) & 15) ||
          ((r->extent.width & 15) && r->dstOffset.x + r->extent.width != w) ||
          ((r->extent.height & 15) && r->dstOffset.y + r->extent.height != h))
         return false;
   }

   struct g2_track *t = &cmdbuf->state.g2_track;
   const bool track = panvk_per_arch(g2_vt_track)();
   const struct pan_image_layout *sl = &src->planes[0].plane.layout;
   const struct pan_image_layout *dl = &dst->planes[0].plane.layout;

   panvk_per_arch(g2_track_own_compute)(cmdbuf, true);
   struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);

   if (copy_image_touches_crc(dst, info))
      panvk_per_arch(cmd_invalidate_crc)(panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE),
                                         panvk_image_plane_crc_header_addr(dst));

   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageCopy2 *r = &info->pRegions[i];
      const struct pan_image_slice_layout *ss = &sl->slices[r->srcSubresource.mipLevel];
      const struct pan_image_slice_layout *ds = &dl->slices[r->dstSubresource.mipLevel];
      const uint32_t layers = vk_image_subresource_layer_count(&src->vk, &r->srcSubresource);
      const uint32_t wsb = DIV_ROUND_UP(r->extent.width, 16);
      const uint32_t count = wsb * DIV_ROUND_UP(r->extent.height, 16);
      const uint32_t src_body = pan_afbc_body_offset(PAN_ARCH, src->vk.drm_format_mod,
                                                     ss->afbc.header.surface_size_B);
      const uint32_t dst_body = pan_afbc_body_offset(PAN_ARCH, dst->vk.drm_format_mod,
                                                     ds->afbc.header.surface_size_B);

      for (uint32_t l = 0; l < layers; l++) {
         const uint64_t sa = src->planes[0].plane.base + ss->offset_B +
                             (r->srcSubresource.baseArrayLayer + l) * sl->array_stride_B;
         const uint64_t da = dst->planes[0].plane.base + ds->offset_B +
                             (r->dstSubresource.baseArrayLayer + l) * dl->array_stride_B;

         panlib_afbc_copy64(&ctx, panlib_1d(DIV_ROUND_UP(count, 4)), PANLIB_BARRIER_NONE, da, sa,
                            dst_body, ds->afbc.header.row_stride_B,
                            ss->afbc.header.row_stride_B, src_body,
                            (uint32_t)ss->afbc.surface_stride_B, wsb, count,
                            r->srcOffset.x / 16, r->srcOffset.y / 16, r->dstOffset.x / 16,
                            r->dstOffset.y / 16);
         if (track) {
            g2_ranges_add(&t->w[PANVK_SUBQUEUE_COMPUTE][1], da, da + ds->afbc.surface_stride_B);
            g2_ranges_add(&t->a[PANVK_SUBQUEUE_COMPUTE][1], da, da + ds->afbc.surface_stride_B);
            g2_ranges_add(&t->a[PANVK_SUBQUEUE_COMPUTE][1], sa, sa + ss->afbc.surface_stride_B);
         }
      }
   }

   panvk_per_arch(g2_track_own_compute)(cmdbuf, false);
   cmdbuf->state.g2_vt_synced &= ~BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
   return true;
}
#endif

/* PANVK_G2_DIAGNOSTICS: which entry point opened the meta compute bracket, for the count of its
 * dispatches that say nothing of what they write (1 memory copy, 2 BC transcode, 3 memory to image,
 * 4 image to memory, 5 buffer update, 6 image copy). */
#if PAN_ARCH == 15
#define G2_META_SITE(cmdbuf, n) ((cmdbuf)->state.g2_meta_site = (n))
#else
#define G2_META_SITE(cmdbuf, n) ((void)0)
#endif

static void
meta_compute_start(struct panvk_cmd_buffer *cmdbuf,
                   struct panvk_cmd_meta_compute_save_ctx *save_ctx)
{
   const struct panvk_descriptor_set *set0 =
      cmdbuf->state.compute.desc_state.sets[0];
   struct panvk_descriptor_set *push_set0 =
      cmdbuf->state.compute.desc_state.push_sets[0];

   save_ctx->set0 = set0;
   if (push_set0 && push_set0 == set0) {
      save_ctx->push_set0.desc_count = push_set0->desc_count;
      save_ctx->push_set0.descs_dev_addr = push_set0->descs.dev;
      save_ctx->push_set0.dirty =
         BITSET_TEST(cmdbuf->state.compute.desc_state.dirty_push_sets, 0);
      memcpy(save_ctx->push_set0.desc_storage, push_set0->descs.host,
             push_set0->desc_count * PANVK_DESCRIPTOR_SIZE);
   }

   save_ctx->push_constants = cmdbuf->state.push_constants;
   save_ctx->cs.shader = cmdbuf->state.compute.shader;
   save_ctx->cs.desc = cmdbuf->state.compute.cs.desc;
#if PAN_ARCH >= 10
   save_ctx->cond_render_enabled = cmdbuf->state.cond_render.enabled;
   save_ctx->cond_render_inherited = cmdbuf->state.cond_render.inherited;
   cmdbuf->state.cond_render.enabled = false;
   cmdbuf->state.cond_render.inherited = false;
#endif

#if PAN_ARCH >= 10
   panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_COMPUTE, cmdbuf,
                                          PANVK_INSTR_WORK_TYPE_META);
#endif
#if PAN_ARCH == 15
   cmdbuf->state.g2_meta_compute++;
#endif
}

static void
meta_compute_end(struct panvk_cmd_buffer *cmdbuf,
                 const struct panvk_cmd_meta_compute_save_ctx *save_ctx)
{
   struct panvk_descriptor_set *push_set0 =
      cmdbuf->state.compute.desc_state.push_sets[0];

#if PAN_ARCH >= 10
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_COMPUTE, cmdbuf, PANVK_INSTR_WORK_TYPE_META, NULL,
      cs_defer(dev->csf.sb.all_iters_mask, 0));
#endif
#if PAN_ARCH == 15
   cmdbuf->state.g2_meta_compute--;
#endif

   cmdbuf->state.compute.desc_state.sets[0] = save_ctx->set0;
   if (save_ctx->push_set0.desc_count) {
      memcpy(push_set0->descs.host, save_ctx->push_set0.desc_storage,
             save_ctx->push_set0.desc_count * PANVK_DESCRIPTOR_SIZE);
      push_set0->descs.dev = save_ctx->push_set0.descs_dev_addr;
      push_set0->desc_count = save_ctx->push_set0.desc_count;

      if (save_ctx->push_set0.dirty)
         BITSET_SET(cmdbuf->state.compute.desc_state.dirty_push_sets, 0);
      else
         BITSET_CLEAR(cmdbuf->state.compute.desc_state.dirty_push_sets, 0);
   }

   cmdbuf->state.push_constants = save_ctx->push_constants;
   compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);

   cmdbuf->state.compute.shader = save_ctx->cs.shader;
   cmdbuf->state.compute.cs.desc = save_ctx->cs.desc;
#if PAN_ARCH >= 10
   cmdbuf->state.cond_render.enabled = save_ctx->cond_render_enabled;
   cmdbuf->state.cond_render.inherited = save_ctx->cond_render_inherited;
#endif
   compute_state_set_dirty(cmdbuf, CS);
   compute_state_set_dirty(cmdbuf, DESC_STATE);
}

static void
meta_gfx_start(struct panvk_cmd_buffer *cmdbuf,
               struct panvk_cmd_meta_graphics_save_ctx *save_ctx)
{
   const struct panvk_descriptor_set *set0 =
      cmdbuf->state.gfx.desc_state.sets[0];
   struct panvk_descriptor_set *push_set0 =
      cmdbuf->state.gfx.desc_state.push_sets[0];

   save_ctx->set0 = set0;
   if (push_set0 && push_set0 == set0) {
      save_ctx->push_set0.desc_count = push_set0->desc_count;
      save_ctx->push_set0.descs_dev_addr = push_set0->descs.dev;
      save_ctx->push_set0.dirty =
         BITSET_TEST(cmdbuf->state.gfx.desc_state.dirty_push_sets, 0);
      memcpy(save_ctx->push_set0.desc_storage, push_set0->descs.host,
             push_set0->desc_count * PANVK_DESCRIPTOR_SIZE);
   }

   save_ctx->push_constants = cmdbuf->state.push_constants;
   save_ctx->fs.shader = cmdbuf->state.gfx.fs.shader;
   save_ctx->fs.desc = cmdbuf->state.gfx.fs.desc;
   save_ctx->vs.shader = cmdbuf->state.gfx.vs.shader;
   save_ctx->vs.desc = cmdbuf->state.gfx.vs.desc;
#if PAN_ARCH >= 10
   save_ctx->gs.shader = cmdbuf->state.gfx.gs.shader;
   save_ctx->gs.desc = cmdbuf->state.gfx.gs.desc;
   save_ctx->tess.tcs = cmdbuf->state.gfx.tess.tcs;
   save_ctx->tess.tes = cmdbuf->state.gfx.tess.tes;
   save_ctx->poly_last = cmdbuf->state.gfx.poly.last;
   cmdbuf->state.gfx.gs.shader = NULL;
   cmdbuf->state.gfx.tess.tcs = cmdbuf->state.gfx.tess.tes = NULL;
   cmdbuf->state.gfx.poly.last = NULL;
#endif
   save_ctx->vb0 = cmdbuf->state.gfx.vb.bufs[0];

   save_ctx->dyn_state.all = cmdbuf->vk.dynamic_graphics_state;
   save_ctx->dyn_state.vi = cmdbuf->state.gfx.dynamic.vi;
   save_ctx->dyn_state.sl = cmdbuf->state.gfx.dynamic.sl;
   save_ctx->occlusion_query = cmdbuf->state.gfx.occlusion_query;

   /* Ensure occlusion queries are disabled */
   cmdbuf->state.gfx.occlusion_query.ptr = 0;
   cmdbuf->state.gfx.occlusion_query.mode = MALI_OCCLUSION_MODE_DISABLED;
   gfx_state_set_dirty(cmdbuf, OQ);

   cmdbuf->state.gfx.vk_meta = true;
#if PAN_ARCH >= 10
   save_ctx->cond_render_enabled = cmdbuf->state.cond_render.enabled;
   save_ctx->cond_render_inherited = cmdbuf->state.cond_render.inherited;
   cmdbuf->state.cond_render.enabled = false;
   cmdbuf->state.cond_render.inherited = false;
#endif

#if PAN_ARCH >= 10
   panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_VERTEX_TILER, cmdbuf,
                                          PANVK_INSTR_WORK_TYPE_META);
   panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_FRAGMENT, cmdbuf,
                                          PANVK_INSTR_WORK_TYPE_META);
#endif
}

static void
meta_gfx_end(struct panvk_cmd_buffer *cmdbuf,
             const struct panvk_cmd_meta_graphics_save_ctx *save_ctx)
{
   struct panvk_descriptor_set *push_set0 =
      cmdbuf->state.gfx.desc_state.push_sets[0];

#if PAN_ARCH >= 10
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_VERTEX_TILER, cmdbuf, PANVK_INSTR_WORK_TYPE_META, NULL,
      cs_defer(dev->csf.sb.all_iters_mask, 0));
   panvk_per_arch(panvk_instr_end_work_async)(
      PANVK_SUBQUEUE_FRAGMENT, cmdbuf, PANVK_INSTR_WORK_TYPE_META, NULL,
      cs_defer(dev->csf.sb.all_iters_mask, 0));
#endif

   cmdbuf->state.gfx.desc_state.sets[0] = save_ctx->set0;
   if (save_ctx->push_set0.desc_count) {
      memcpy(push_set0->descs.host, save_ctx->push_set0.desc_storage,
             save_ctx->push_set0.desc_count * PANVK_DESCRIPTOR_SIZE);
      push_set0->descs.dev = save_ctx->push_set0.descs_dev_addr;
      push_set0->desc_count = save_ctx->push_set0.desc_count;

      if (save_ctx->push_set0.dirty)
         BITSET_SET(cmdbuf->state.gfx.desc_state.dirty_push_sets, 0);
      else
         BITSET_CLEAR(cmdbuf->state.gfx.desc_state.dirty_push_sets, 0);
   }

   cmdbuf->state.push_constants = save_ctx->push_constants;
   gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
   gfx_state_set_dirty(cmdbuf, FS_PUSH_UNIFORMS);

   cmdbuf->state.gfx.fs.shader = save_ctx->fs.shader;
   cmdbuf->state.gfx.fs.desc = save_ctx->fs.desc;
   cmdbuf->state.gfx.vs.shader = save_ctx->vs.shader;
   cmdbuf->state.gfx.vs.desc = save_ctx->vs.desc;
#if PAN_ARCH >= 10
   cmdbuf->state.gfx.gs.shader = save_ctx->gs.shader;
   cmdbuf->state.gfx.gs.desc = save_ctx->gs.desc;
   cmdbuf->state.gfx.gs.desc.res_table = 0;
   cmdbuf->state.gfx.tess.tcs = save_ctx->tess.tcs;
   cmdbuf->state.gfx.tess.tes = save_ctx->tess.tes;
   cmdbuf->state.gfx.tess.tcs_desc.res_table = 0;
   cmdbuf->state.gfx.tess.tes_desc.res_table = 0;
   cmdbuf->state.gfx.poly.last = save_ctx->poly_last;
   gfx_state_set_dirty(cmdbuf, GS);
#endif
   cmdbuf->state.gfx.vb.bufs[0] = save_ctx->vb0;

#if PAN_ARCH < 9
   cmdbuf->state.gfx.vs.attribs = 0;
   cmdbuf->state.gfx.vs.attrib_bufs = 0;
   cmdbuf->state.gfx.vs.indirect_attribs_infos = 0;
   cmdbuf->state.gfx.vs.indirect_attrib_bufs_infos = 0;
   cmdbuf->state.gfx.fs.rsd = 0;
#else
   cmdbuf->state.gfx.fs.desc.res_table = 0;
   cmdbuf->state.gfx.vs.desc.res_table = 0;
#endif

   cmdbuf->vk.dynamic_graphics_state = save_ctx->dyn_state.all;
   cmdbuf->state.gfx.dynamic.vi = save_ctx->dyn_state.vi;
   cmdbuf->state.gfx.dynamic.sl = save_ctx->dyn_state.sl;
   cmdbuf->state.gfx.occlusion_query = save_ctx->occlusion_query;
   memcpy(cmdbuf->vk.dynamic_graphics_state.dirty,
          cmdbuf->vk.dynamic_graphics_state.set,
          sizeof(cmdbuf->vk.dynamic_graphics_state.set));
   gfx_state_set_dirty(cmdbuf, VS);
   gfx_state_set_dirty(cmdbuf, FS);
   gfx_state_set_dirty(cmdbuf, VB);
   gfx_state_set_dirty(cmdbuf, OQ);
   gfx_state_set_dirty(cmdbuf, DESC_STATE);
   gfx_state_set_dirty(cmdbuf, RENDER_STATE);

   cmdbuf->state.gfx.vk_meta = false;
#if PAN_ARCH >= 10
   cmdbuf->state.cond_render.enabled = save_ctx->cond_render_enabled;
   cmdbuf->state.cond_render.inherited = save_ctx->cond_render_inherited;
#endif
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdBlitImage2)(VkCommandBuffer commandBuffer,
                              const VkBlitImageInfo2 *pBlitImageInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};

   if (panvk_g2_diagnostics) {
      const VkImageBlit2 *r = &pBlitImageInfo->pRegions[0];
      panvk_g2_trace("op blit regions=%u dst=%dx%d filter=%u",
                     pBlitImageInfo->regionCount, r->dstOffsets[1].x - r->dstOffsets[0].x,
                     r->dstOffsets[1].y - r->dstOffsets[0].y, pBlitImageInfo->filter);
   }
   meta_gfx_start(cmdbuf, &save);
   vk_meta_blit_image2(&cmdbuf->vk, &dev->meta, pBlitImageInfo);
   meta_gfx_end(cmdbuf, &save);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdResolveImage2)(VkCommandBuffer commandBuffer,
                                 const VkResolveImageInfo2 *pResolveImageInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};

   if (panvk_g2_diagnostics)
      panvk_g2_trace("op resolve regions=%u %ux%u", pResolveImageInfo->regionCount,
                     pResolveImageInfo->pRegions[0].extent.width,
                     pResolveImageInfo->pRegions[0].extent.height);
   meta_gfx_start(cmdbuf, &save);
   vk_meta_resolve_image2(&cmdbuf->vk, &dev->meta, pResolveImageInfo);
   meta_gfx_end(cmdbuf, &save);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdClearAttachments)(VkCommandBuffer commandBuffer,
                                    uint32_t attachmentCount,
                                    const VkClearAttachment *pAttachments,
                                    uint32_t rectCount,
                                    const VkClearRect *pRects)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
#if PAN_ARCH >= 10
   for (uint32_t i = 0; i < attachmentCount; i++) {
      if (pAttachments[i].aspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
         cmdbuf->state.gfx.render.g2_zs_dirty = cmdbuf->state.gfx.render.g2_zs_read = true;
         cmdbuf->state.gfx.render.g2_zs_used = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
      }
      if ((pAttachments[i].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) &&
          pAttachments[i].colorAttachment < MAX_RTS)
         cmdbuf->state.gfx.render.g2_rt_dirty |= BITFIELD_BIT(pAttachments[i].colorAttachment);
   }
#endif
   if (panvk_g2_diagnostics)
      panvk_g2_trace("op clear_attachments n=%u rects=%u %ux%u aspect=%#x att=%u layers=%u",
                     attachmentCount, rectCount, pRects[0].rect.extent.width,
                     pRects[0].rect.extent.height, pAttachments[0].aspectMask,
                     pAttachments[0].colorAttachment, pRects[0].layerCount);
   if (PAN_ARCH == 15 && (debug_get_option_g2_skip_ops() & 1))
      return;
#if PAN_ARCH == 15
   VkClearAttachment g2_rest[MAX_RTS + 2];

   if (attachmentCount <= ARRAY_SIZE(g2_rest) &&
       g2_clear_merge_allowed(cmdbuf, rectCount, pRects)) {
      struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
      uint32_t rest_count = 0;

      for (uint32_t i = 0; i < attachmentCount; i++) {
         const VkClearAttachment *att = &pAttachments[i];
         const uint32_t a = att->colorAttachment;

         if (att->aspectMask != VK_IMAGE_ASPECT_COLOR_BIT || a >= MAX_RTS ||
             !(render->bound_attachments & MESA_VK_RP_ATTACHMENT_COLOR_BIT(a)) ||
             render->fb.load.rts[a].iview == NULL) {
            g2_rest[rest_count++] = *att;
            continue;
         }

         render->fb.load.rts[a].in_bounds_load = PAN_FB_LOAD_CLEAR;
         render->fb.load.rts[a].always = true;
         for (unsigned c = 0; c < 4; c++)
            render->fb.load.rts[a].clear.color.ui[c] = att->clearValue.color.uint32[c];
         panvk_g2_rec_stat(PANVK_G2_REC_CLEAR_MERGED);
      }

      if (!rest_count)
         return;

      pAttachments = g2_rest;
      attachmentCount = rest_count;
   }
#endif
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};
   struct vk_meta_rendering_info render = {
      .view_mask = cmdbuf->state.gfx.render.view_mask,
      .samples = cmdbuf->state.gfx.render.fb.nr_samples,
      .depth_attachment_format = cmdbuf->state.gfx.render.z_attachment.fmt,
      .stencil_attachment_format = cmdbuf->state.gfx.render.s_attachment.fmt,
   };
   for (uint32_t i = 0; i < MAX_RTS; i++) {
      if (!(cmdbuf->state.gfx.render.bound_attachments &
            MESA_VK_RP_ATTACHMENT_COLOR_BIT(i)))
         continue;

      render.color_attachment_count =
         MAX2(render.color_attachment_count, i + 1);
      render.color_attachment_formats[i] =
         cmdbuf->state.gfx.render.color_attachments.fmts[i];
      render.color_attachment_write_masks[i] =
         VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
   }

   meta_gfx_start(cmdbuf, &save);
#if PAN_ARCH >= 10
   /* CmdClearAttachments IS affected by conditional rendering, so restore
    * the state that meta_gfx_start disabled.
    */
   cmdbuf->state.cond_render.enabled = save.cond_render_enabled;
   cmdbuf->state.cond_render.inherited = save.cond_render_inherited;
#endif
   vk_meta_clear_attachments(&cmdbuf->vk, &dev->meta, &render, attachmentCount,
                             pAttachments, rectCount, pRects);
   meta_gfx_end(cmdbuf, &save);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdClearDepthStencilImage)(
   VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout,
   const VkClearDepthStencilValue *pDepthStencil, uint32_t rangeCount,
   const VkImageSubresourceRange *pRanges)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_image, img, image);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};

   meta_gfx_start(cmdbuf, &save);
   vk_meta_clear_depth_stencil_image(&cmdbuf->vk, &dev->meta, &img->vk,
                                     imageLayout, pDepthStencil, rangeCount,
                                     pRanges);
   meta_gfx_end(cmdbuf, &save);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdClearColorImage)(VkCommandBuffer commandBuffer, VkImage image,
                                   VkImageLayout imageLayout,
                                   const VkClearColorValue *pColor,
                                   uint32_t rangeCount,
                                   const VkImageSubresourceRange *pRanges)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_image, img, image);
   if (panvk_g2_diagnostics)
      panvk_g2_trace("op clear_color %ux%u fmt=%u", img->vk.extent.width, img->vk.extent.height,
                     img->vk.format);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};

   /* Mali cannot render to R64; alias as RG32UI for vk_meta. */
   VkFormat view_format = img->vk.format;
   if (img->vk.format == VK_FORMAT_R64_UINT ||
       img->vk.format == VK_FORMAT_R64_SINT)
      view_format = VK_FORMAT_R32G32_UINT;

   meta_gfx_start(cmdbuf, &save);
   vk_meta_clear_color_image(&cmdbuf->vk, &dev->meta, &img->vk, imageLayout,
                             view_format, pColor, rangeCount, pRanges);
   meta_gfx_end(cmdbuf, &save);
}

#if PAN_ARCH == 15
/* PANVK_G2_BDA_WIDEN_TRACK: a buffer a promoted load can read has uniform or device address
 * usage. Copies into other buffers (vertex data, staging) leave the vertex/tiler subqueue's
 * view of the compute subqueue as it is. */
static uint8_t
g2_xfer_dst_kind(const struct panvk_buffer *dst)
{
   return (dst->vk.usage & (VK_BUFFER_USAGE_2_UNIFORM_BUFFER_BIT |
                            VK_BUFFER_USAGE_2_SHADER_DEVICE_ADDRESS_BIT)) ? 2 : 1;
}

/* PANVK_G2_VT_TRACK: the memory of every plane of an image, as for a render pass that writes it
 * (g2_track_attachment()). False when it is not known. */
static bool
g2_xfer_image(const struct panvk_image *img, uint64_t *range)
{
   for (uint32_t p = 0; p < img->plane_count; p++) {
      const struct pan_image_layout *layout = &img->planes[p].plane.layout;
      const uint64_t base = img->planes[p].plane.base;

      if (!base || img->sparse.device_address)
         return false;
      range[0] = MIN2(range[0], base);
      range[1] = MAX2(range[1], base + layout->slices[0].offset_B + layout->data_size_B);
   }
   return img->plane_count > 0;
}

/* What the copy recorded next writes (w) and reads (r), for g2_track_dispatch(). Without this a
 * meta dispatch counts as writing all of memory. */
static void
g2_xfer_set(struct panvk_cmd_buffer *cmdbuf, const uint64_t *w, const uint64_t *r, bool bufonly)
{
   memcpy(cmdbuf->state.g2_xfer_w, w, sizeof(cmdbuf->state.g2_xfer_w));
   memcpy(cmdbuf->state.g2_xfer_r, r, sizeof(cmdbuf->state.g2_xfer_r));
   cmdbuf->state.g2_xfer_known = true;
   cmdbuf->state.g2_xfer_bufonly = bufonly;
}

/* Memory ranges of the regions of a copy between memory and an image. */
static bool
g2_xfer_regions(const VkCopyDeviceMemoryImageInfoKHR *info, uint64_t *range)
{
   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkDeviceAddressRangeKHR *a = &info->pRegions[i].addressRange;

      if (!a->address || a->size == VK_WHOLE_SIZE || a->address + a->size < a->address)
         return false;
      range[0] = MIN2(range[0], a->address);
      range[1] = MAX2(range[1], a->address + a->size);
   }
   return true;
}

static void
g2_xfer_memory_image(struct panvk_cmd_buffer *cmdbuf, const struct panvk_image *img,
                     const VkCopyDeviceMemoryImageInfoKHR *info, bool to_image)
{
   uint64_t mem[2] = {UINT64_MAX, 0}, im[2] = {UINT64_MAX, 0};

   if (panvk_per_arch(g2_vt_track)() && g2_xfer_image(img, im) && g2_xfer_regions(info, mem))
      g2_xfer_set(cmdbuf, to_image ? im : mem, to_image ? mem : im, false);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyBuffer2)(VkCommandBuffer commandBuffer,
                               const VkCopyBufferInfo2 *pCopyBufferInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_buffer, dst, pCopyBufferInfo->dstBuffer);

   cmdbuf->state.g2_xfer_dst = g2_xfer_dst_kind(dst);
   if (panvk_per_arch(g2_vt_track)()) {
      VK_FROM_HANDLE(panvk_buffer, src, pCopyBufferInfo->srcBuffer);
      uint64_t *w = cmdbuf->state.g2_xfer_w, *r = cmdbuf->state.g2_xfer_r;

      w[0] = r[0] = UINT64_MAX;
      w[1] = r[1] = 0;
      for (uint32_t i = 0; i < pCopyBufferInfo->regionCount; i++) {
         const VkBufferCopy2 *c = &pCopyBufferInfo->pRegions[i];
         const uint64_t d = panvk_buffer_gpu_ptr(dst, c->dstOffset);
         const uint64_t s = panvk_buffer_gpu_ptr(src, c->srcOffset);

         w[0] = MIN2(w[0], d);
         w[1] = MAX2(w[1], d + c->size);
         r[0] = MIN2(r[0], s);
         r[1] = MAX2(r[1], s + c->size);
      }
      cmdbuf->state.g2_xfer_known = true;
      cmdbuf->state.g2_xfer_bufonly = true;
   }
   vk_common_CmdCopyBuffer2(commandBuffer, pCopyBufferInfo);
   cmdbuf->state.g2_xfer_known = false;
   cmdbuf->state.g2_xfer_dst = 0;
}
#endif

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyMemoryKHR)(VkCommandBuffer commandBuffer,
                                 const VkCopyDeviceMemoryInfoKHR* pCopyMemoryInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_compute_save_ctx save = {0};
#if PAN_ARCH == 15
   /* CmdCopyBuffer2 has said already when it comes through it. */
   const bool g2_here = !cmdbuf->state.g2_xfer_known && panvk_per_arch(g2_vt_track)();

   if (g2_here) {
      uint64_t w[2] = {UINT64_MAX, 0}, r[2] = {UINT64_MAX, 0};
      bool ok = true;

      for (uint32_t i = 0; i < pCopyMemoryInfo->regionCount && ok; i++) {
         const VkDeviceMemoryCopyKHR *c = &pCopyMemoryInfo->pRegions[i];
         const uint64_t size = c->srcRange.size;

         ok = c->srcRange.address && c->dstRange.address && size != VK_WHOLE_SIZE &&
              c->srcRange.address + size >= c->srcRange.address &&
              c->dstRange.address + size >= c->dstRange.address;
         w[0] = MIN2(w[0], c->dstRange.address);
         w[1] = MAX2(w[1], c->dstRange.address + size);
         r[0] = MIN2(r[0], c->srcRange.address);
         r[1] = MAX2(r[1], c->srcRange.address + size);
      }
      if (ok)
         g2_xfer_set(cmdbuf, w, r, true);
   }
#endif

   G2_META_SITE(cmdbuf, 1);
   meta_compute_start(cmdbuf, &save);
   vk_meta_copy_memory(&cmdbuf->vk, &dev->meta, pCopyMemoryInfo);
   meta_compute_end(cmdbuf, &save);
#if PAN_ARCH == 15
   if (g2_here)
      cmdbuf->state.g2_xfer_known = false;
#endif
}

static bool
lower_copy_memory_to_image(
   VkCommandBuffer commandBuffer,
   const VkCopyDeviceMemoryImageInfoKHR* pCopyMemoryInfo)
{
   VK_FROM_HANDLE(panvk_image, dst_img, pCopyMemoryInfo->image);

   const VkImageAspectFlags zs_mask =
      (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
   /* Only required for interleaved depth stencil that are not multi-planar */
   if (vk_format_aspects(dst_img->vk.format) != zs_mask ||
       dst_img->plane_count > 1)
      return false;

   uint32_t num_depth_regions = 0, num_stencil_regions = 0;
   for (uint32_t i = 0; i < pCopyMemoryInfo->regionCount; i++) {
      const VkImageAspectFlags aspect_mask =
         pCopyMemoryInfo->pRegions[i].imageSubresource.aspectMask;
      assert((aspect_mask & ~zs_mask) == 0);
      if (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT)
         num_depth_regions++;
      else
         num_stencil_regions++;
   }

   /* If we have both depth and stencil writes to an interleaved depth stencil
    * image, we must split the writes per aspect with a barrier between them to
    * avoid a write-after-write race. */
   const bool lowering_needed = (num_depth_regions && num_stencil_regions);
   if (!lowering_needed)
      return false;

   VkCopyDeviceMemoryImageInfoKHR adjusted_info = *pCopyMemoryInfo;
   STACK_ARRAY(VkDeviceMemoryImageCopyKHR, depth_regions, num_depth_regions);
   STACK_ARRAY(VkDeviceMemoryImageCopyKHR, stencil_regions, num_stencil_regions);

   uint32_t depth_idx = 0, stencil_idx = 0;
   for (uint32_t i = 0; i < pCopyMemoryInfo->regionCount; i++) {
      const VkImageAspectFlags aspect_mask =
         pCopyMemoryInfo->pRegions[i].imageSubresource.aspectMask;

      if (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT)
         depth_regions[depth_idx++] = pCopyMemoryInfo->pRegions[i];
      else
         stencil_regions[stencil_idx++] = pCopyMemoryInfo->pRegions[i];
   }

   adjusted_info.regionCount = num_depth_regions;
   adjusted_info.pRegions = depth_regions;
   panvk_per_arch(CmdCopyMemoryToImageKHR)(commandBuffer, &adjusted_info);

   const VkMemoryBarrier2 mem_barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
      .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
      .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT};
   const VkDependencyInfo dep_info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &mem_barrier,
   };
   panvk_per_arch(CmdPipelineBarrier2)(commandBuffer, &dep_info);

   adjusted_info.regionCount = num_stencil_regions;
   adjusted_info.pRegions = stencil_regions;
   panvk_per_arch(CmdCopyMemoryToImageKHR)(commandBuffer, &adjusted_info);

   STACK_ARRAY_FINISH(depth_regions);
   STACK_ARRAY_FINISH(stencil_regions);

   return true;
}

/* BC4-BC7 emulation (panvk_bc_emu.h): after a copy into an emulated image, re-run the
 * transcoder over each copied region so the hidden plane 1 matches the blocks in plane 0. */
struct bc_emu_region {
   VkImageSubresourceLayers sub;
   VkOffset3D offset;
   VkExtent3D extent;
};

#if PAN_ARCH == 15
/* PANVK_G2_BC_SYNC (debug.mesa.panvk.g2.bc.sync), default 1: when the copy into a BC4-BC7
 * image ran on the compute subqueue, the transcoder only waits for that subqueue (it reads
 * plane 0 the copy wrote, and writes plane 1), and there is no barrier after it. Anything that
 * samples the image waits for the copy through the application's own barrier, whose source
 * (the copy stage) includes the compute subqueue the transcoder ran on, so it covers the
 * transcoder too; an earlier reader of plane 1 was waited for by the application's barrier
 * before the copy, which the compute subqueue honours before the copy. 0: a barrier from all
 * commands to all commands before and after, as before. */
DEBUG_GET_ONCE_NUM_OPTION(g2_bc_sync, "PANVK_G2_BC_SYNC", 1)
#endif

static void
bc_emu_barrier(struct panvk_cmd_buffer *cmdbuf, bool compute_only)
{
   VkMemoryBarrier2 barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
      .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
      .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
   };
   if (compute_only) {
      barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
      barrier.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
      barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
      barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                              VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                              VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
   }
   const VkDependencyInfo dep = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &barrier,
   };
   panvk_per_arch(CmdPipelineBarrier2)(panvk_cmd_buffer_to_handle(cmdbuf), &dep);
}

static void
bc_emu_transcode(struct panvk_cmd_buffer *cmdbuf, struct panvk_image *img,
                 const struct bc_emu_region *regions, uint32_t region_count,
                 bool compute_copy)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct vk_device_dispatch_table *disp = &dev->vk.dispatch_table;
   VkCommandBuffer cmd = panvk_cmd_buffer_to_handle(cmdbuf);
   const VkFormat format = img->vk.format;
   VkPipeline pipeline;
   VkPipelineLayout layout;
   VkBuffer buffer;

   /* A 3D image goes through the 3D variant: its depth slices take the place of layers. */
   const bool is_3d = img->vk.image_type == VK_IMAGE_TYPE_3D;
   VkResult result = panvk_bc_emu_get_pipeline(dev, format, is_3d, &pipeline, &layout);
   if (result == VK_SUCCESS)
      result = panvk_bc_emu_get_buffer(dev, &buffer);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmdbuf->vk, result);
      return;
   }

#if PAN_ARCH == 15
   const bool narrow = compute_copy && debug_get_option_g2_bc_sync();
#else
   const bool narrow = false;
#endif

   /* The copy's writes, whichever pipeline made them, before the transcoder reads plane 0. */
   bc_emu_barrier(cmdbuf, narrow);

   struct panvk_cmd_meta_compute_save_ctx save = {0};
   G2_META_SITE(cmdbuf, 2);
   meta_compute_start(cmdbuf, &save);
#if PAN_ARCH == 15
   /* PANVK_G2_VT_TRACK: what other work can see of it is the image, plane 0 read and plane 1
    * written; the histogram it adds to and the tables it reads are the driver's own. */
   uint64_t g2_im[2] = {UINT64_MAX, 0};

   if (panvk_per_arch(g2_vt_track)() && g2_xfer_image(img, g2_im))
      g2_xfer_set(cmdbuf, g2_im, g2_im, false);
#endif
   disp->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);

   for (uint32_t i = 0; i < region_count; i++) {
      const struct bc_emu_region *r = &regions[i];
      const VkExtent3D mip = vk_image_mip_level_extent(&img->vk, r->sub.mipLevel);
      const uint32_t x0 = r->offset.x & ~3u, y0 = r->offset.y & ~3u;
      const uint32_t x1 = MIN2((uint32_t)r->offset.x + r->extent.width, mip.width);
      const uint32_t y1 = MIN2((uint32_t)r->offset.y + r->extent.height, mip.height);
      uint32_t layers = vk_image_subresource_layer_count(&img->vk, &r->sub), z0 = 0;
      if (is_3d) {
         z0 = MAX2(r->offset.z, 0);
         const uint32_t z1 = MIN2(z0 + r->extent.depth, mip.depth);
         layers = z1 > z0 ? z1 - z0 : 0;
      }
      if (x1 <= x0 || y1 <= y0 || !layers)
         continue;

      const VkImageViewUsageCreateInfo load_usage = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
         .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
      };
      VkImageViewCreateInfo vi = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .pNext = &load_usage,
         .flags = VK_IMAGE_VIEW_CREATE_DRIVER_INTERNAL_BIT_MESA,
         .image = panvk_image_to_handle(img),
         .viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D_ARRAY,
         .format = panvk_bc_emu_load_format(format),
         .subresourceRange =
            {
               .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
               .baseMipLevel = r->sub.mipLevel,
               .levelCount = 1,
               .baseArrayLayer = is_3d ? 0 : r->sub.baseArrayLayer,
               .layerCount = is_3d ? 1 : layers,
            },
      };
      VkImageView load_view, store_view;
      result = vk_meta_create_image_view(&cmdbuf->vk, &dev->meta, &vi, &load_view);
      if (result != VK_SUCCESS)
         break;

      const VkImageViewUsageCreateInfo store_usage = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
         .usage = VK_IMAGE_USAGE_STORAGE_BIT,
      };
      vi.pNext = &store_usage;
      vi.format = panvk_bc_emu_store_format(to_panvk_physical_device(dev->vk.physical), format);
      vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
      result = vk_meta_create_image_view(&cmdbuf->vk, &dev->meta, &vi, &store_view);
      if (result != VK_SUCCESS)
         break;

      const VkDescriptorImageInfo load_info = {
         .imageView = load_view,
         .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
      };
      const VkDescriptorImageInfo store_info = {
         .imageView = store_view,
         .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
      };
      const VkDescriptorBufferInfo stats_info = {buffer, 0, PANVK_BC_EMU_STATS_SIZE};
      const VkDescriptorBufferInfo lut_info = {buffer, PANVK_BC_EMU_STATS_SIZE,
                                               PANVK_BC_EMU_LUT_SIZE};
      const VkDescriptorBufferInfo tables_info = {buffer, PANVK_BC_EMU_TABLES_OFFSET,
                                                  PANVK_BC_EMU_TABLES_SIZE};
      const VkWriteDescriptorSet writes[] = {
         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
          .pImageInfo = &load_info},
         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
          .pImageInfo = &store_info},
         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          .pBufferInfo = &stats_info},
         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 3,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          .pBufferInfo = &lut_info},
         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 4,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          .pBufferInfo = &tables_info},
      };
      disp->CmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0,
                                    ARRAY_SIZE(writes), writes);

      /* bc_decoder.glsl's push constants: the block-aligned region offset (a 2D array view
       * starts at the region's first layer, so z is 0; a 3D view is the whole mip level, so z is
       * the first slice), the format, an unused image type, the region size in texels, and -1 for
       * the content census RADV keeps. */
      const int32_t pc[8] = {(int32_t)x0, (int32_t)y0, (int32_t)z0,
                             panvk_bc_emu_shader_format(format), 0,
                             (int32_t)(x1 - x0), (int32_t)(y1 - y0), -1};
      disp->CmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
      disp->CmdDispatch(cmd, DIV_ROUND_UP(DIV_ROUND_UP(x1 - x0, 4), 8),
                        DIV_ROUND_UP(DIV_ROUND_UP(y1 - y0, 4), 8), layers);
   }

#if PAN_ARCH == 15
   cmdbuf->state.g2_xfer_known = false;
#endif
   meta_compute_end(cmdbuf, &save);
   if (result != VK_SUCCESS)
      vk_command_buffer_set_error(&cmdbuf->vk, result);

   /* The new plane 1 before anything samples it. */
   if (!narrow)
      bc_emu_barrier(cmdbuf, false);
}

#if PAN_ARCH < 10
/* Every mip level, layer and slice of a linear image, from what its plane 0 holds now. */
static void
bc_emu_refresh_image(struct panvk_cmd_buffer *cmdbuf, struct panvk_image *img)
{
   const uint32_t levels = img->vk.mip_levels;
   STACK_ARRAY(struct bc_emu_region, regions, levels);
   for (uint32_t l = 0; l < levels; l++) {
      regions[l] = (struct bc_emu_region){
         .sub = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, img->vk.array_layers},
         .offset = {0, 0, 0},
         .extent = vk_image_mip_level_extent(&img->vk, l),
      };
   }
   bc_emu_transcode(cmdbuf, img, regions, levels, false);
   STACK_ARRAY_FINISH(regions);
}

struct panvk_cmd_buffer *
panvk_per_arch(bc_emu_refresh_begin)(struct panvk_device *dev)
{
   struct panvk_bc_emu_state *st = &dev->bc_emu;
   const struct vk_device_dispatch_table *disp = &dev->vk.dispatch_table;
   VkDevice h = panvk_device_to_handle(dev);

   simple_mtx_lock(&st->linear_lock);
   if (list_is_empty(&st->linear_images))
      goto none;

   if (st->refresh_pool == VK_NULL_HANDLE) {
      const VkCommandPoolCreateInfo pci = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
         .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
      };
      const VkCommandBufferAllocateInfo cai = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
         .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
         .commandBufferCount = ARRAY_SIZE(st->refresh),
      };
      if (disp->CreateCommandPool(h, &pci, NULL, &st->refresh_pool) != VK_SUCCESS)
         goto none;
      VkCommandBufferAllocateInfo ai = cai;
      ai.commandPool = st->refresh_pool;
      if (disp->AllocateCommandBuffers(h, &ai, st->refresh) != VK_SUCCESS) {
         disp->DestroyCommandPool(h, st->refresh_pool, NULL);
         st->refresh_pool = VK_NULL_HANDLE;
         goto none;
      }
   }

   VkCommandBuffer cmd = st->refresh[st->refresh_next];
   st->refresh_next = (st->refresh_next + 1) % ARRAY_SIZE(st->refresh);
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, cmd);

   /* The ring slot's last run, four submissions ago, before it is reset. */
   if (cmdbuf->kbase_seq)
      pan_kmod_kbase_wait_seq(dev->kmod.dev, cmdbuf->kbase_seq);
   disp->ResetCommandBuffer(cmd, 0);
   const VkCommandBufferBeginInfo bi = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   disp->BeginCommandBuffer(cmd, &bi);
   list_for_each_entry(struct panvk_image, img, &st->linear_images, bc_emu.link)
      bc_emu_refresh_image(cmdbuf, img);
   if (disp->EndCommandBuffer(cmd) != VK_SUCCESS)
      goto none;

   return cmdbuf;

none:
   simple_mtx_unlock(&st->linear_lock);
   return NULL;
}

void
panvk_per_arch(bc_emu_refresh_end)(struct panvk_device *dev, struct panvk_cmd_buffer *cmdbuf,
                                   uint64_t seq)
{
   struct panvk_bc_emu_state *st = &dev->bc_emu;

   if (seq) {
      cmdbuf->kbase_seq = seq;
      list_for_each_entry(struct panvk_image, img, &st->linear_images, bc_emu.link)
         img->bc_emu.seq = seq;
   }
   simple_mtx_unlock(&st->linear_lock);
}
#endif

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyMemoryToImageKHR)(
   VkCommandBuffer commandBuffer,
   const VkCopyDeviceMemoryImageInfoKHR* pCopyMemoryInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   VK_FROM_HANDLE(panvk_image, img, pCopyMemoryInfo->image);

   /* Early out if this operation was lowered. */
   if (lower_copy_memory_to_image(commandBuffer, pCopyMemoryInfo))
      return;

   const bool use_gfx_pipeline = copy_to_image_use_gfx_pipeline(img);
   struct vk_meta_copy_image_properties img_props =
      panvk_meta_copy_get_image_properties(img, use_gfx_pipeline, true);

   if (use_gfx_pipeline) {
      struct panvk_cmd_meta_graphics_save_ctx save = {0};

      meta_gfx_start(cmdbuf, &save);
      vk_meta_copy_memory_to_image(&cmdbuf->vk, &dev->meta,
                                   pCopyMemoryInfo, &img_props,
                                   VK_PIPELINE_BIND_POINT_GRAPHICS);
      meta_gfx_end(cmdbuf, &save);
   } else {
      struct panvk_cmd_meta_compute_save_ctx save = {0};

      G2_META_SITE(cmdbuf, 3);
      meta_compute_start(cmdbuf, &save);
#if PAN_ARCH >= 10
      if (copy_buffer_to_image_touches_crc(img, pCopyMemoryInfo)) {
#if PAN_ARCH == 15
         G2_CUNK_TAG(cmdbuf, 1);
#endif
         struct cs_builder *b =
            panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

         panvk_per_arch(cmd_invalidate_crc)(
            b, panvk_image_plane_crc_header_addr(img));
      }
#endif
#if PAN_ARCH == 15
      g2_xfer_memory_image(cmdbuf, img, pCopyMemoryInfo, true);
#endif
      vk_meta_copy_memory_to_image(&cmdbuf->vk, &dev->meta,
                                   pCopyMemoryInfo, &img_props,
                                   VK_PIPELINE_BIND_POINT_COMPUTE);
#if PAN_ARCH == 15
      cmdbuf->state.g2_xfer_known = false;
#endif
      meta_compute_end(cmdbuf, &save);
   }

   if (panvk_bc_emu_format(to_panvk_physical_device(dev->vk.physical), img->vk.format)) {
      const uint32_t n = pCopyMemoryInfo->regionCount;
      STACK_ARRAY(struct bc_emu_region, regions, n);
      for (uint32_t i = 0; i < n; i++) {
         const VkDeviceMemoryImageCopyKHR *r = &pCopyMemoryInfo->pRegions[i];
         regions[i] = (struct bc_emu_region){r->imageSubresource, r->imageOffset,
                                             r->imageExtent};
      }
      bc_emu_transcode(cmdbuf, img, regions, n, !use_gfx_pipeline);
      STACK_ARRAY_FINISH(regions);
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyImageToMemoryKHR)(
   VkCommandBuffer commandBuffer,
   const VkCopyDeviceMemoryImageInfoKHR* pCopyMemoryInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   VK_FROM_HANDLE(panvk_image, img, pCopyMemoryInfo->image);
   struct vk_meta_copy_image_properties img_props =
      panvk_meta_copy_get_image_properties(img, false, false);
   struct panvk_cmd_meta_compute_save_ctx save = {0};

   G2_META_SITE(cmdbuf, 4);
   meta_compute_start(cmdbuf, &save);
#if PAN_ARCH == 15
   g2_xfer_memory_image(cmdbuf, img, pCopyMemoryInfo, false);
#endif
   vk_meta_copy_image_to_memory(&cmdbuf->vk, &dev->meta, pCopyMemoryInfo,
                                &img_props);
#if PAN_ARCH == 15
   cmdbuf->state.g2_xfer_known = false;
#endif
   meta_compute_end(cmdbuf, &save);
}

#if PAN_ARCH == 15
/* PANVK_G2_FILL_CS: vkCmdFillBuffer of a few words is stores in the command stream and not a dispatch
 * of its own. Some renderers write a marker like that after every pass. 0: always a dispatch. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_fill_cs, "PANVK_G2_FILL_CS", !DETECT_OS_ANDROID)
#define G2_FILL_CS_MAX 32
#endif

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdFillBuffer)(VkCommandBuffer commandBuffer, VkBuffer dstBuffer,
                              VkDeviceSize dstOffset, VkDeviceSize fillSize,
                              uint32_t data)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_buffer, buffer, dstBuffer);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(cmdbuf->vk.base.device->physical);

   uint64_t addr = panvk_buffer_gpu_ptr(buffer, dstOffset);
   uint64_t range = panvk_buffer_range(buffer, dstOffset, fillSize) & ~3ULL;
   if (!range)
      return;
#if PAN_ARCH == 15
   if (g2_xfer_dst_kind(buffer) == 2)
      cmdbuf->state.g2_vt_synced &= ~BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
#endif

   const uint32_t max_wg = phys_dev->vk.properties.maxComputeWorkGroupCount[0];
#if PAN_ARCH == 15
   /* PANVK_G2_VT_TRACK: what it writes, so that later work does not count it as writing all
    * of memory (exp310). */
   const bool inline_store = range <= G2_FILL_CS_MAX && debug_get_option_g2_fill_cs();
   panvk_per_arch(g2_track_fill_begin)(cmdbuf, addr, addr + range, inline_store);
   if (panvk_per_arch(g2_vt_track)()) {
      struct g2_track *t = &cmdbuf->state.g2_track;

      g2_ranges_add(&t->w[PANVK_SUBQUEUE_COMPUTE][1], addr, addr + range);
      g2_ranges_add(&t->a[PANVK_SUBQUEUE_COMPUTE][1], addr, addr + range);
   }
#endif
#if PAN_ARCH == 15
   if (inline_store) {
      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
      struct cs_index dst = cs_scratch_reg64(b, 0), value = cs_scratch_reg32(b, 2);

      if (!cmdbuf->state.g2_ahead.active)
         panvk_per_arch(g2_flush_lazy_waits)(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
      cs_move64_to(b, dst, addr);
      cs_move32_to(b, value, data);
      for (uint32_t i = 0; i < range; i += 4)
         cs_store32(b, value, dst, i);
      /* A signal after this only waits for the dispatches. */
      cs_flush_stores(b);
      panvk_per_arch(g2_track_own_compute)(cmdbuf, false);
      return;
   }
#endif
   struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);

   const bool uint4_path =
      util_is_aligned(addr, 16) && util_is_aligned(range, 16);
   const uint32_t elem_size = uint4_path ? 16 : 4;
   const uint32_t wg_bytes = 32 * elem_size;

   while (range >= wg_bytes) {
      const uint32_t wgs = MIN2(range / wg_bytes, max_wg);
      const uint64_t bulk = (uint64_t)wgs * wg_bytes;

      if (uint4_path) {
         panlib_fill_uint4(&ctx, panlib_1d(wgs), PANLIB_BARRIER_NONE, addr,
                           data, data, data, data);
      } else {
         panlib_fill(&ctx, panlib_1d(wgs), PANLIB_BARRIER_NONE, addr, data);
      }

      addr += bulk;
      range -= bulk;
   }

   if (range) {
      const uint32_t tail = range / elem_size;

      if (uint4_path) {
         panlib_fill_uint4_scalar(&ctx, panlib_1d(tail), PANLIB_BARRIER_NONE,
                                  addr, data, data, data, data);
      } else {
         panlib_fill_scalar(&ctx, panlib_1d(tail), PANLIB_BARRIER_NONE, addr,
                            data);
      }
   }
#if PAN_ARCH == 15
   panvk_per_arch(g2_track_own_compute)(cmdbuf, false);
#endif
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdUpdateBuffer)(VkCommandBuffer commandBuffer,
                                VkBuffer dstBuffer, VkDeviceSize dstOffset,
                                VkDeviceSize dataSize, const void *pData)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_compute_save_ctx save = {0};

#if PAN_ARCH == 15
   VK_FROM_HANDLE(panvk_buffer, g2_dst, dstBuffer);
   const uint8_t g2_kind = g2_xfer_dst_kind(g2_dst);
   cmdbuf->state.g2_xfer_dst = g2_kind;
   /* The copy inside reads staging memory of the command buffer, which no GPU work wrote. */
   if (panvk_per_arch(g2_vt_track)()) {
      const uint64_t w[2] = {panvk_buffer_gpu_ptr(g2_dst, dstOffset),
                             panvk_buffer_gpu_ptr(g2_dst, dstOffset) + dataSize};
      const uint64_t r[2] = {UINT64_MAX, 0};

      g2_xfer_set(cmdbuf, w, r, true);
   }
#endif
   G2_META_SITE(cmdbuf, 5);
   meta_compute_start(cmdbuf, &save);
   vk_meta_update_buffer(&cmdbuf->vk, &dev->meta, dstBuffer, dstOffset,
                         dataSize, pData);
   meta_compute_end(cmdbuf, &save);
#if PAN_ARCH == 15
   cmdbuf->state.g2_xfer_known = false;
   /* The copy inside may have gone through CmdCopyBuffer2 with the staging buffer's kind. */
   if (g2_kind == 2)
      cmdbuf->state.g2_vt_synced &= ~BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE);
   cmdbuf->state.g2_xfer_dst = 0;
#endif
}

static bool
lower_copy_image(VkCommandBuffer commandBuffer,
                 const VkCopyImageInfo2 *pCopyImageInfo)
{
   VK_FROM_HANDLE(panvk_image, dst_img, pCopyImageInfo->dstImage);

   const VkImageAspectFlags zs_mask =
      (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
   /* Only required for interleaved depth stencil that are not multi-planar */
   if (vk_format_aspects(dst_img->vk.format) != zs_mask ||
       dst_img->plane_count > 1)
      return false;

   uint32_t num_depth_regions = 0, num_stencil_regions = 0;
   for (uint32_t i = 0; i < pCopyImageInfo->regionCount; i++) {
      const VkImageAspectFlags aspect_mask =
         pCopyImageInfo->pRegions[i].dstSubresource.aspectMask;
      assert((aspect_mask & ~zs_mask) == 0);
      if (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT)
         num_depth_regions++;
      else
         num_stencil_regions++;
   }

   /* If we have both depth and stencil writes to an interleaved depth stencil
    * image, we must split the writes per aspect with a barrier between them to
    * avoid a write-after-write race. */
   const bool lowering_needed = (num_depth_regions && num_stencil_regions);
   if (!lowering_needed)
      return false;

   VkCopyImageInfo2 adjusted_info = *pCopyImageInfo;
   STACK_ARRAY(VkImageCopy2, depth_regions, num_depth_regions);
   STACK_ARRAY(VkImageCopy2, stencil_regions, num_stencil_regions);

   uint32_t depth_idx = 0, stencil_idx = 0;
   for (uint32_t i = 0; i < pCopyImageInfo->regionCount; i++) {
      const VkImageAspectFlags aspect_mask =
         pCopyImageInfo->pRegions[i].dstSubresource.aspectMask;

      if (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT)
         depth_regions[depth_idx++] = pCopyImageInfo->pRegions[i];
      else
         stencil_regions[stencil_idx++] = pCopyImageInfo->pRegions[i];
   }

   adjusted_info.regionCount = num_depth_regions;
   adjusted_info.pRegions = depth_regions;
   panvk_per_arch(CmdCopyImage2)(commandBuffer, &adjusted_info);

   const VkMemoryBarrier2 mem_barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
      .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
      .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT};
   const VkDependencyInfo dep_info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &mem_barrier,
   };
   panvk_per_arch(CmdPipelineBarrier2)(commandBuffer, &dep_info);

   adjusted_info.regionCount = num_stencil_regions;
   adjusted_info.pRegions = stencil_regions;
   panvk_per_arch(CmdCopyImage2)(commandBuffer, &adjusted_info);

   STACK_ARRAY_FINISH(depth_regions);
   STACK_ARRAY_FINISH(stencil_regions);

   return true;
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyImage2)(VkCommandBuffer commandBuffer,
                              const VkCopyImageInfo2 *pCopyImageInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   VK_FROM_HANDLE(panvk_image, src_img, pCopyImageInfo->srcImage);
   VK_FROM_HANDLE(panvk_image, dst_img, pCopyImageInfo->dstImage);

   /* Early out if this operation was lowered. */
   if (lower_copy_image(commandBuffer, pCopyImageInfo))
      return;

   const bool use_gfx_pipeline = copy_to_image_use_gfx_pipeline(dst_img);
   if (panvk_g2_diagnostics)
      panvk_g2_trace("op copy_image regions=%u %ux%u gfx=%u fmt=%u->%u "
                     "src=%ux%u+%d+%d afbc=%u dst=%ux%u+%d+%d afbc=%u lvl=%u->%u",
                     pCopyImageInfo->regionCount, pCopyImageInfo->pRegions[0].extent.width,
                     pCopyImageInfo->pRegions[0].extent.height, use_gfx_pipeline,
                     src_img->vk.format, dst_img->vk.format, src_img->vk.extent.width,
                     src_img->vk.extent.height, pCopyImageInfo->pRegions[0].srcOffset.x,
                     pCopyImageInfo->pRegions[0].srcOffset.y,
                     drm_is_afbc(src_img->vk.drm_format_mod), dst_img->vk.extent.width,
                     dst_img->vk.extent.height, pCopyImageInfo->pRegions[0].dstOffset.x,
                     pCopyImageInfo->pRegions[0].dstOffset.y,
                     drm_is_afbc(dst_img->vk.drm_format_mod),
                     pCopyImageInfo->pRegions[0].srcSubresource.mipLevel,
                     pCopyImageInfo->pRegions[0].dstSubresource.mipLevel);
   if (PAN_ARCH == 15 && use_gfx_pipeline && (debug_get_option_g2_skip_ops() & 2))
      return;
#if PAN_ARCH == 15
   if (g2_afbc_rawcopy(cmdbuf, src_img, dst_img, pCopyImageInfo))
      return;
#endif
   struct vk_meta_copy_image_properties dst_img_props =
      panvk_meta_copy_get_image_properties(dst_img, use_gfx_pipeline, true);
   struct vk_meta_copy_image_properties src_img_props =
      panvk_meta_copy_get_image_properties(src_img, use_gfx_pipeline, false);

   if (use_gfx_pipeline) {
      struct panvk_cmd_meta_graphics_save_ctx save = {0};

      meta_gfx_start(cmdbuf, &save);
      vk_meta_copy_image(&cmdbuf->vk, &dev->meta, pCopyImageInfo,
                         &src_img_props, &dst_img_props,
                         VK_PIPELINE_BIND_POINT_GRAPHICS);
      meta_gfx_end(cmdbuf, &save);
   } else {
      struct panvk_cmd_meta_compute_save_ctx save = {0};

      G2_META_SITE(cmdbuf, 6);
      meta_compute_start(cmdbuf, &save);
#if PAN_ARCH >= 10
      if (copy_image_touches_crc(dst_img, pCopyImageInfo)) {
#if PAN_ARCH == 15
         G2_CUNK_TAG(cmdbuf, 1);
#endif
         struct cs_builder *b =
            panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

         panvk_per_arch(cmd_invalidate_crc)(
            b, panvk_image_plane_crc_header_addr(dst_img));
      }
#endif
#if PAN_ARCH == 15
      uint64_t g2_w[2] = {UINT64_MAX, 0}, g2_r[2] = {UINT64_MAX, 0};

      if (panvk_per_arch(g2_vt_track)() && g2_xfer_image(dst_img, g2_w) &&
          g2_xfer_image(src_img, g2_r))
         g2_xfer_set(cmdbuf, g2_w, g2_r, false);
#endif
      vk_meta_copy_image(&cmdbuf->vk, &dev->meta, pCopyImageInfo,
                         &src_img_props, &dst_img_props,
                         VK_PIPELINE_BIND_POINT_COMPUTE);
#if PAN_ARCH == 15
      cmdbuf->state.g2_xfer_known = false;
#endif
      meta_compute_end(cmdbuf, &save);
   }

   if (panvk_bc_emu_format(to_panvk_physical_device(dev->vk.physical), dst_img->vk.format)) {
      /* The extent is in source texels: scale it when the source is not block-compressed. */
      const uint32_t sbw = vk_format_get_blockwidth(src_img->vk.format);
      const uint32_t sbh = vk_format_get_blockheight(src_img->vk.format);
      const uint32_t n = pCopyImageInfo->regionCount;
      STACK_ARRAY(struct bc_emu_region, regions, n);
      for (uint32_t i = 0; i < n; i++) {
         const VkImageCopy2 *r = &pCopyImageInfo->pRegions[i];
         regions[i] = (struct bc_emu_region){
            r->dstSubresource, r->dstOffset,
            {r->extent.width * 4 / sbw, r->extent.height * 4 / sbh, r->extent.depth}};
      }
      bc_emu_transcode(cmdbuf, dst_img, regions, n, !use_gfx_pipeline);
      STACK_ARRAY_FINISH(regions);
   }
}

void
panvk_per_arch(cmd_meta_resolve_attachments)(struct panvk_cmd_buffer *cmdbuf)
{
   struct pan_fb_layout *fb = &cmdbuf->state.gfx.render.fb.layout;
   bool needs_resolve = false;

   unsigned bound_atts = cmdbuf->state.gfx.render.bound_attachments;
   unsigned color_att_count =
      util_last_bit(bound_atts & MESA_VK_RP_ATTACHMENT_ANY_COLOR_BITS);
   VkRenderingAttachmentInfo color_atts[MAX_RTS];
   VkRenderingAttachmentFlagsInfoKHR color_att_flags[MAX_RTS];
   for (uint32_t i = 0; i < color_att_count; i++) {

      const struct panvk_resolve_attachment *resolve_info =
         &cmdbuf->state.gfx.render.color_attachments.resolve[i];
      struct panvk_image_view *src_iview =
         cmdbuf->state.gfx.render.color_attachments.iviews[i];

      color_att_flags[i] = (VkRenderingAttachmentFlagsInfoKHR){
         .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_FLAGS_INFO_KHR,
         .flags = resolve_info->flags,
      };

      color_atts[i] = (VkRenderingAttachmentInfo){
         .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .pNext = &color_att_flags[i],
         .imageView = panvk_image_view_to_handle(src_iview),
         .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
         .resolveMode = resolve_info->mode,
         .resolveImageView =
            panvk_image_view_to_handle(resolve_info->dst_iview),
         .resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL,
      };

      if (resolve_info->mode != VK_RESOLVE_MODE_NONE)
         needs_resolve = true;

      if (resolve_info->mode != VK_RESOLVE_MODE_NONE) {
         assert(src_iview->pview.nr_samples > 1);
         assert(resolve_info->dst_iview->pview.nr_samples == 1);
      }
   }

   const struct panvk_resolve_attachment *resolve_info =
      &cmdbuf->state.gfx.render.z_attachment.resolve;
   struct panvk_image_view *src_iview =
      cmdbuf->state.gfx.render.z_attachment.iview;
   VkRenderingAttachmentInfo z_att = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = panvk_image_view_to_handle(src_iview),
      .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
      .resolveMode = resolve_info->mode,
      .resolveImageView = panvk_image_view_to_handle(resolve_info->dst_iview),
      .resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL,
   };

   if (resolve_info->mode != VK_RESOLVE_MODE_NONE)
      needs_resolve = true;

   resolve_info = &cmdbuf->state.gfx.render.s_attachment.resolve;
   src_iview = cmdbuf->state.gfx.render.s_attachment.iview;

   VkRenderingAttachmentInfo s_att = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = panvk_image_view_to_handle(src_iview),
      .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
      .resolveMode = resolve_info->mode,
      .resolveImageView = panvk_image_view_to_handle(resolve_info->dst_iview),
      .resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL,
   };

   if (resolve_info->mode != VK_RESOLVE_MODE_NONE)
      needs_resolve = true;

   if (!needs_resolve)
      return;

#if PAN_ARCH >= 10
   /* insert a barrier for resolve */
   const VkMemoryBarrier2 mem_barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                      VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
      .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
   };
   const VkDependencyInfo dep_info = {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &mem_barrier,
   };
   panvk_per_arch(CmdPipelineBarrier2)(panvk_cmd_buffer_to_handle(cmdbuf),
                                       &dep_info);
#endif

   const VkRenderingInfo render_info = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea =
         {
            .offset.x = fb->render_area_px.min_x,
            .offset.y = fb->render_area_px.min_y,
            .extent.width =
               fb->render_area_px.max_x - fb->render_area_px.min_x + 1,
            .extent.height =
               fb->render_area_px.max_y - fb->render_area_px.min_y + 1,
         },
      .layerCount = cmdbuf->state.gfx.render.layer_count,
      .viewMask = cmdbuf->state.gfx.render.view_mask,
      .colorAttachmentCount = color_att_count,
      .pColorAttachments = color_atts,
      .pDepthAttachment = &z_att,
      .pStencilAttachment = &s_att,
   };

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_cmd_meta_graphics_save_ctx save = {0};

   meta_gfx_start(cmdbuf, &save);
   vk_meta_resolve_rendering(&cmdbuf->vk, &dev->meta, &render_info);
   meta_gfx_end(cmdbuf, &save);
}

#if PAN_ARCH >= 10

#define COPY_MEM_INDIRECT_MAX_WG 16
#define COPY_MEM_INDIRECT_WG_BYTES                                            \
   (PANLIB_COPY_MEM_WG_SIZE * PANLIB_COPY_MEM_CHUNK_SIZE)

/* Turn the 64-bit byte size at size_addr into a workgroup count in
 * JOB_SIZE_X, capped at COPY_MEM_INDIRECT_MAX_WG. Pre-v13 archs have no CS
 * shift instructions, so the count is only approximated with
 * min(size, cap). The result is never too small, the kernel loops when the
 * dispatch does not cover the whole size.
 */
static void
emit_copy_mem_indirect_wg_count(struct panvk_cmd_buffer *cmdbuf,
                                uint64_t size_addr)
{
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   cs_update_compute_ctx(b) {
      cs_move64_to(b, cs_scratch_reg64(b, 0), size_addr);
      cs_load_to(b, cs_scratch_reg_tuple(b, 2, 2), cs_scratch_reg64(b, 0),
                 BITFIELD_MASK(2), 0);
      cs_flush_loads(b);
#if PAN_ARCH >= 13
      /* wg_count = DIV_ROUND_UP(size, COPY_MEM_INDIRECT_WG_BYTES) */
      cs_add_imm64(b, cs_scratch_reg64(b, 2), cs_scratch_reg64(b, 2),
                   COPY_MEM_INDIRECT_WG_BYTES - 1);
      cs_rshift_imm_u64(b, cs_scratch_reg64(b, 2), cs_scratch_reg64(b, 2),
                        util_logbase2(COPY_MEM_INDIRECT_WG_BYTES));
#endif
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X),
                   COPY_MEM_INDIRECT_MAX_WG);
      cs_umin32(b, cs_scratch_reg32(b, 2), cs_scratch_reg32(b, 2),
                cs_sr_reg32(b, COMPUTE, JOB_SIZE_X));
      /* Keep the cap if the size exceeds 32 bits. */
      cs_if(b, MALI_CS_CONDITION_EQUAL, cs_scratch_reg32(b, 3)) {
         cs_move_reg32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X),
                       cs_scratch_reg32(b, 2));
      }
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y), 1);
      cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z), 1);
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyMemoryIndirectKHR)(
   VkCommandBuffer commandBuffer,
   const VkCopyMemoryIndirectInfoKHR *pCopyMemoryIndirectInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
#if PAN_ARCH == 15
   G2_CUNK_TAG(cmdbuf, 4);
#endif
   struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);

   for (uint32_t i = 0; i < pCopyMemoryIndirectInfo->copyCount; i++) {
      uint64_t cmd_addr = pCopyMemoryIndirectInfo->copyAddressRange.address +
                          i * pCopyMemoryIndirectInfo->copyAddressRange.stride;

      emit_copy_mem_indirect_wg_count(
         cmdbuf, cmd_addr + offsetof(VkCopyMemoryIndirectCommandKHR, size));
      panlib_copy_mem_indirect(&ctx, panlib_dynamic_csf(),
                               PANLIB_BARRIER_CSF_SYNC, cmd_addr);
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdCopyMemoryToImageIndirectKHR)(
   VkCommandBuffer commandBuffer,
   const VkCopyMemoryToImageIndirectInfoKHR *pCopyMemoryToImageIndirectInfo)
{
   assert(!"indirectMemoryToImageCopy is not supported");
}

#endif /* PAN_ARCH >= 10 */
