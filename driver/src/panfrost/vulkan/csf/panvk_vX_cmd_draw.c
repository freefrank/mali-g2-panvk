/*
 * Copyright © 2024 Collabora Ltd.
 * Copyright © 2024 Arm Ltd.
 * Copyright © 2026 NXP
 *
 * Derived from tu_cmd_buffer.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include <inttypes.h>
#include <stdint.h>
#include <unistd.h>
#include "genxml/gen_macros.h"

#include "drm-uapi/panthor_drm.h"

#include "panvk_buffer.h"
#include "panvk_cmd_alloc.h"
#include "panvk_cmd_buffer.h"
#include "panvk_cmd_desc_state.h"
#include "panvk_cmd_draw.h"
#include "panvk_g2_trace.h"
#include "panvk_g2_track.h"
#include "panvk_entrypoints.h"
#include "panvk_image.h"
#include "panvk_image_view.h"
#include "util/u_math.h"

/* Experiment (debug.mesa.panvk.g2.hsr): 1 enables the HSR prepass on v15 (otherwise only with
 * PANVK_DEBUG=hsr_prepass); 2 also lets Z/S pipelining use exactly half the Z tile buffer, which
 * is what tile-size selection gives whenever depth is the limiting factor. */
DEBUG_GET_ONCE_NUM_OPTION(g2_hsr, "PANVK_G2_HSR", 0)
DEBUG_GET_ONCE_NUM_OPTION(g2_hier_mask, "PANVK_G2_HIER_MASK", 0)

/* PANVK_G2_HSR_PASS (debug.mesa.panvk.g2.hsr.pass), with PANVK_G2_HSR: which render passes get
 * the prepass. 0 every pass; 1 passes with a colour target (a depth-only pass has no fragment
 * shading for the prepass to save); 2 passes with a colour target and depth/stencil; 3 passes
 * with a colour target and no depth/stencil; 4 depth-only passes (3 and 4 are controls). */
DEBUG_GET_ONCE_NUM_OPTION(g2_hsr_pass, "PANVK_G2_HSR_PASS", 0)

static bool
g2_hsr_pass_allowed(const struct pan_fb_layout *fb)
{
   bool colour = false;
   for (unsigned i = 0; i < fb->rt_count; i++)
      colour |= fb->rt_formats[i] != PIPE_FORMAT_NONE;
   const bool zs = fb->z_format != PIPE_FORMAT_NONE || fb->s_format != PIPE_FORMAT_NONE;

   switch (debug_get_option_g2_hsr_pass()) {
   case 1: return colour;
   case 2: return colour && zs;
   case 3: return colour && !zs;
   case 4: return !colour;
   default: return true;
   }
}

/* PANVK_G2_SHARED_SB: signal "tiling done" from the vertex/tiler subqueue to the fragment
 * subqueue with shared scoreboard entry G2_TILING_SHARED_SB (SHARED_SB_INC deferred on the
 * tiling, SHARED_SB_DEC before the fragment job) instead of waiting on the vertex/tiler sync
 * object, which is what the vendor driver does. Every render pass that tiles does exactly one
 * of each, in the same command buffer. The sync object is still signalled for barriers and
 * submissions. Default on. */
#if PAN_ARCH == 15
DEBUG_GET_ONCE_BOOL_OPTION(g2_shared_sb, "PANVK_G2_SHARED_SB", true)
#define G2_TILING_SHARED_SB 1
/* PANVK_G2_PASS_NOSIG: bit 0, the fragment subqueue does not bump its sync object after each
 * render pass; bit 1, with PANVK_G2_SHARED_SB, neither does the vertex/tiler subqueue after
 * tiling. Only barriers wait on these sync objects, and they drain the subqueue and signal it
 * themselves. Bit 2: a subqueue that does not signal does not load its sync object address
 * either. */
DEBUG_GET_ONCE_NUM_OPTION(g2_pass_nosig, "PANVK_G2_PASS_NOSIG", 3)
/* PANVK_G2_ZS_EXP (debug.mesa.panvk.g2.zs.exp). A fragment shader that
 * writes depth forces late depth/stencil kill. Bit 0: keep the early kill (on the rasterized
 * depth; the update stays late) when the declared depth layout makes it exact: unchanged, or
 * greater with a less/less-equal test, or less with a greater/greater-equal test, depth test on,
 * depth bias off, one sample, no occlusion query, and a stencil test that changes nothing when
 * it or the depth test fails. Bit 1: keep it for every such shader (wrong results possible,
 * for measuring only). */
DEBUG_GET_ONCE_NUM_OPTION(g2_zs_exp, "PANVK_G2_ZS_EXP", DETECT_OS_ANDROID ? 0 : 1)
/* PANVK_G2_FRAG_SKIP (debug.mesa.panvk.g2.frag.skip), measuring only, default off: W * 10000 + H.
 * Render passes whose render area is W x H get a one-tile fragment bounding box, so their
 * fragment cost drops out of the frame (tiling is unchanged). Output is wrong. */
DEBUG_GET_ONCE_NUM_OPTION(g2_frag_skip, "PANVK_G2_FRAG_SKIP", 0)
#endif
#if PAN_ARCH == 15
DEBUG_GET_ONCE_NUM_OPTION(g2_fs_profile, "PANVK_G2_FS_PROFILE", 0)
#endif
/* PANVK_G2_VARY_NOFS (debug.mesa.panvk.g2.vary.nofs), experiment, default off: draws without a
 * fragment shader report VARY_SIZE 0. */
DEBUG_GET_ONCE_NUM_OPTION(g2_vary_nofs, "PANVK_G2_VARY_NOFS", 0)
/* PANVK_G2_EARLY_VS=N: draws with a fragment shader whose vertex shader binary is at least N bytes
 * report at least 96 bytes of varyings per vertex. The hardware defers the varying shader to the
 * fragment stage only up to 80 bytes, so this keeps a long vertex shader out of it. Default
 * 8192; 0 turns it off. */
DEBUG_GET_ONCE_NUM_OPTION(g2_early_vs, "PANVK_G2_EARLY_VS", 8192)

static uint32_t
g2_vary_size(const struct panvk_shader_variant *vs, bool has_fs)
{
   const uint32_t size = vs->info.varyings.formats.generic_size_B;
   const uint32_t min_bin = debug_get_option_g2_early_vs();

   if (!has_fs)
      return debug_get_option_g2_vary_nofs() ? 0 : size;
   if (PAN_ARCH == 15 && min_bin && size && vs->bin_size >= min_bin)
      return MAX2(size, 96);
   return size;
}
/* PANVK_G2_HSR_DISCARD (debug.mesa.panvk.g2.hsr.discard), experiment, default off. Bit 0: a
 * fragment shader that discards but writes no memory may still be culled by the HSR prepass (a
 * hidden fragment has no visible effect whether or not it would discard); the vendor driver sets
 * HSR can-be-culled on discard + depth-write draws. Bit 1: a draw whose HSR update is late does
 * not cull in the prepass (the prepass would have to run its shader to know its coverage). */
DEBUG_GET_ONCE_NUM_OPTION(g2_hsr_discard, "PANVK_G2_HSR_DISCARD", 0)
/* PANVK_G2_PK (debug.mesa.panvk.g2.pk), measurement, default 0: pixel kill modes as the
 * vendor driver sets them. Bit 0: a draw whose depth / stencil update is late (a shader that
 * can discard and writes depth or stencil) and whose kill is FORCE_EARLY uses WEAK_EARLY;
 * bit 1: a draw whose kill is WEAK_EARLY (depth / stencil tests always pass) uses FORCE_EARLY.
 * Bits 2 and 3 are the colour preload draw, in panvk_vX_cmd_frame_shaders.c. */
DEBUG_GET_ONCE_NUM_OPTION(g2_pk, "PANVK_G2_PK", 0)
#if PAN_ARCH == 15
/* PANVK_G2_SKIP_FS / PANVK_G2_SKIP_FS2 (debug.mesa.panvk.g2.skip.fs, .fs2), measurement only,
 * default 0: draws whose fragment shader binary has this size in bytes are dropped. The picture
 * is wrong; the point is to see how much of a frame's GPU time one shader accounts for. */
DEBUG_GET_ONCE_NUM_OPTION(g2_skip_fs, "PANVK_G2_SKIP_FS", 0)
DEBUG_GET_ONCE_NUM_OPTION(g2_skip_fs2, "PANVK_G2_SKIP_FS2", 0)
/* PANVK_G2_SKIP_FS_HASH / _HASH2 (debug.mesa.panvk.g2.skip.fs.hash, .hash2), measurement only,
 * default 0: like PANVK_G2_SKIP_FS, but matching the binary's hash as PANVK_G2_FS_PROFILE and
 * PANVK_G2_DUMP_BIN print it (_mesa_hash_data of the code, e.g. 0xd0e6c756). */
DEBUG_GET_ONCE_NUM_OPTION(g2_skip_fs_hash, "PANVK_G2_SKIP_FS_HASH", 0)
DEBUG_GET_ONCE_NUM_OPTION(g2_skip_fs_hash2, "PANVK_G2_SKIP_FS_HASH2", 0)
#endif
/* PANVK_G2_ZS_NODISCARD_HASH (debug.mesa.panvk.g2.zs.nodiscard.hash), measurement only,
 * default 0: for draws whose fragment binary has this hash (as PANVK_G2_SKIP_FS_HASH), the
 * DCD early-ZS state is computed as if the shader could not discard: ZS update early when the
 * discard was the only reason for late, shader_modifies_coverage off. The picture is wrong
 * if the shader really discards. Occlusion queries (also PANVK_G2_FS_PROFILE's) do not block
 * it: without a discard, counting at the early update is exact. The first draw with each resulting state logs one
 * "panvk-zsnd" line (logcat) with the state with and without the switch. */
#if PAN_ARCH == 15
DEBUG_GET_ONCE_NUM_OPTION(g2_zs_nodiscard_hash, "PANVK_G2_ZS_NODISCARD_HASH", 0)

/* PANVK_G2_ZS_GUARD (debug.mesa.panvk.g2.zs.guard, default 0): for a fragment shader whose
 * discards all sit under a flag test of one FAU word (pan_nir_g2_discard_guard(), e.g. the
 * Xenia alpha test on xeFlags bit 0), draws where (word & mask) == 0 use the early-ZS state
 * and coverage flag of the shader without discard (earlyzs_lut_nd). A CPU-filled word is
 * tested when the draw is recorded. A promoted word is not known then: the command stream
 * loads it from the draw's FAU buffer and picks one of the two DCD_FLAGS_0/2 pairs.
 *   1: only when the early-ZS kill or update operation differs between the two variants
 *      (draws that write depth/stencil or count samples); other draws keep the
 *      conservative flags and emit nothing extra.
 *   2: whenever the flag words differ at all (also coverage-only and HSR differences).
 *   3: like 1, but the chosen variant only takes the pixel kill / ZS update operations of the
 *      no-discard flags; Shader Modifies Coverage and all of DCD_FLAGS_2 (HSR) stay as in the
 *      conservative flags, so each branch moves DCD0 only (measurement of the HSR cost).
 *   4: like 1, but only for draws that do not write depth (stencil-only updates, like the
 *      layered full-screen passes that exclude each other by stencil). An earlier depth update
 *      on alpha-tested geometry gave no fragment saving in LOR and cost position-shading time.
 * Draws of each kind are counted ("zsguard" trace with diagnostics, logcat with PANVK_G2_ZS_LOG);
 * with PANVK_G2_ZS_LOG, command-stream choices are also counted per fragment binary hash with
 * the depth/stencil write state, and the top 10 of each 20000 guarded draws are logged
 * ("panvk-zscs"). */
DEBUG_GET_ONCE_NUM_OPTION(g2_zs_guard, "PANVK_G2_ZS_GUARD", 1)
/* PANVK_G2_ZS_GUARD_FPK (debug.mesa.panvk.g2.zs.guard.fpk, default 0, needs PANVK_G2_ZS_GUARD):
 * the shader's static can_fpk is false whenever it can discard, so a draw the guard proved
 * discard-free still was not allowed to kill earlier fragments (forward pixel kill).
 *   bit 0: the no-discard flags recompute "allow forward pixel to kill" without the discard
 *          term (the other terms, shader depth/stencil/coverage writes and output reads, and
 *          the per-draw blend / attachment conditions, stay).
 *   bit 1: at guard levels 1 and 4, a draw whose two variants differ only in that bit also
 *          takes the choice (without it only draws whose kill/update operations differ do). */
DEBUG_GET_ONCE_NUM_OPTION(g2_zs_guard_fpk, "PANVK_G2_ZS_GUARD_FPK", 0)
/* PANVK_G2_ZS_LOG=<fs hash> (default 0): after 3000 draws with that fragment binary, log the
 * next 40 draws from the first draw of a frame's group of them, and the zsguard counts every
 * 5000 guarded draws, to logcat ("panvk-zslog" / "panvk-zsguard": shader, early-ZS, coverage
 * and stencil state of each draw). */
DEBUG_GET_ONCE_NUM_OPTION(g2_zs_log, "PANVK_G2_ZS_LOG", 0)
#endif

#if PAN_ARCH >= 13

/* PANVK_G2_LOG_RT / PANVK_G2_FLAGS0_XOR, read once: render target diagnostics. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_log_rt_opt, "PANVK_G2_LOG_RT", false)
DEBUG_GET_ONCE_NUM_OPTION(g2_flags0_xor_opt, "PANVK_G2_FLAGS0_XOR", 0)
static inline bool g2_log_rt(void) { return debug_get_option_g2_log_rt_opt(); }
static inline uint32_t g2_flags0_xor(void) { return (uint32_t)debug_get_option_g2_flags0_xor_opt(); }
/* PANVK_G2_CRC_INTERSECT (debug.mesa.panvk.g2.crc.intersect), default 1: a
 * render target with a CRC table no longer turns the INTERSECT pre-frame modes into ALWAYS.
 * TSIX-2033 is about clean-tile write, and on v11+ a CRC target does not set it (an invalid
 * CRC is handled by changing crc_init). The vendor driver pairs CRC read/write with
 * "Pre Frame 1: Intersect" when no buffer has clean-tile write. Without this, turning CRC on
 * preloads every tile of every pass that loads, which costs more than the skipped writes save. */
DEBUG_GET_ONCE_NUM_OPTION(g2_crc_intersect_opt, "PANVK_G2_CRC_INTERSECT", 1)
/* PANVK_G2_UNUSED_ATT (debug.mesa.panvk.g2.unused.att), default 3 (bits 0 and 1). Games keep attachments
 * bound with LOAD/STORE on passes that never touch them (the depth buffer on post-processing
 * passes, G-buffer targets a decal pass does not write). Decided when the pass ends:
 * bit 0: depth/stencil loaded from the image they are stored to, and nothing recorded can
 *        change them: no write-back.
 * bit 1: in addition no draw tests depth or stencil and nothing of them is written back: the
 *        depth/stencil preload shader does not run.
 * bit 2: the same for a colour attachment no draw's shader writes or reads: no preload and no
 *        write-back for it.
 * bit 3: a colour attachment with loadOp DONT_CARE that nothing writes or reads is not written
 *        back either (its contents are undefined after the pass in any case).
 * bit 4: for bit 1, a depth test with compareOp ALWAYS or NEVER, or a stencil test that is
 *        ALWAYS on both faces, does not count as a use: with nothing written, the result does
 *        not depend on the stored values. The vendor driver drops the depth buffer from such
 *        TOTK passes (chain226 capture).
 * bit 5: skip the unused plane of separate, single-sample depth and stencil attachments. */
DEBUG_GET_ONCE_NUM_OPTION(g2_unused_att_opt, "PANVK_G2_UNUSED_ATT", 3)
/* PANVK_G2_FBD_WRITE (debug.mesa.panvk.g2.fbd.write), default 0. The vendor driver enables
 * colour write-back in the frame descriptor (Fragment Flags 0, Color Write Enable, one bit per
 * target) and leaves Write Enable in the render target descriptors off; the clean-tile write
 * enables sit in Fragment Flags 2 the same way. We set the per-descriptor bits.
 * bit 0: move the colour write enables to the frame descriptor.
 * bit 1: move the colour clean-tile write enables there and set the depth/stencil ones.
 * bit 2: Dithering Enable off in the render target descriptors (the vendor leaves it off). */
DEBUG_GET_ONCE_NUM_OPTION(g2_fbd_write_opt, "PANVK_G2_FBD_WRITE", 0)
/* PANVK_G2_EMPTY_CLEAR (debug.mesa.panvk.g2.empty.clear), default 2 (bit 1). TOTK title
 * (412.8 MHz, DDR 2750): GPU_ACTIVE per triangle -6.4%, 0 flushes, picture unchanged.
 * bit 0: a pass with no draw whose attachments are all colour, cleared, stored to linear
 *        images and cover them whole is not run at all. TOTK clears its swapchain image
 *        (3408x2272, linear) in such a pass and loads it a few passes later; the vendor
 *        driver writes one swapchain image less per frame than we do. The image keeps its
 *        old contents, so the output can be wrong wherever the later pass does not draw.
 * bit 1: the correct form, for Android swapchain images without storage or input
 *        attachment usage, cleared and later loaded in COLOR_ATTACHMENT_OPTIMAL (or
 *        ATTACHMENT_OPTIMAL): the pass is not run and the next pass that loads the image whole
 *        clears it instead. In those layouts only a colour attachment can access the image, so
 *        the clear is issued for real at whatever lets anything else see it first: an image
 *        barrier on it to another layout, a pass using it any other way, a secondary command
 *        buffer, or the end of the command buffer.
 * bit 2: test only, with bit 0 or 1: any image, not only linear Android swapchain images
 *        (vulkan_unatt modes 5-8 check the deferred clear with it). */
DEBUG_GET_ONCE_NUM_OPTION(g2_empty_clear_opt, "PANVK_G2_EMPTY_CLEAR", 2)
static inline bool g2_crc_intersect(void) { return debug_get_option_g2_crc_intersect_opt() != 0; }

#if PAN_ARCH == 15
/* PANVK_G2_EMPTY_CLEAR bit 0: is the pass that is ending one with no draw that only clears
 * whole linear colour images? any_mod: whole colour images in any layout (bit 1, whose
 * g2_defer_empty_clear() takes only Android swapchain images; with PANVK_G2_WSI_AFBC those
 * are AFBC). */
static bool
g2_empty_linear_clear(const struct panvk_cmd_buffer *cmdbuf, bool any_mod)
{
   const struct panvk_rendering_state *r = &cmdbuf->state.gfx.render;
   const struct pan_fb_layout *fb = &r->fb.layout;

   const bool any_image = any_mod || (debug_get_option_g2_empty_clear_opt() & 4);

   if (!(debug_get_option_g2_empty_clear_opt() & 3) || r->fbds.gpu ||
       cmdbuf->state.g2_pending_clear.flushing ||
       r->oq.last != cmdbuf->state.gfx.occlusion_query.syncobj ||
       (r->flags & (VK_RENDERING_RESUMING_BIT | VK_RENDERING_SUSPENDING_BIT)) ||
       r->layer_count != 1 || fb->z_format != PIPE_FORMAT_NONE ||
       r->fb.load.z.in_bounds_load != PAN_FB_LOAD_NONE ||
       r->fb.load.s.in_bounds_load != PAN_FB_LOAD_NONE || fb->rt_count == 0)
      return false;

   unsigned n = 0;
   for (unsigned rt = 0; rt < fb->rt_count; rt++) {
      if (fb->rt_formats[rt] == PIPE_FORMAT_NONE)
         continue;
      const struct pan_fb_load_target *l = &r->fb.load.rts[rt];
      const struct pan_fb_store_target *st = &r->fb.store.rts[rt];
      if (l->in_bounds_load != PAN_FB_LOAD_CLEAR || !st->store || !st->iview ||
          r->color_attachments.resolve[rt].mode != VK_RESOLVE_MODE_NONE)
         return false;
      const struct pan_image *img = pan_image_view_get_color_plane(st->iview).image;
      if (!img || (!any_image && img->props.modifier != DRM_FORMAT_MOD_LINEAR) ||
          img->props.extent_px.width != fb->width_px ||
          img->props.extent_px.height != fb->height_px ||
          fb->render_area_px.min_x != 0 || fb->render_area_px.min_y != 0 ||
          fb->render_area_px.max_x + 1 != fb->width_px ||
          fb->render_area_px.max_y + 1 != fb->height_px)
         return false;
      n++;
   }
   return n > 0;
}

static bool
g2_attachment_layout(VkImageLayout l)
{
   return l == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
          l == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
}

/* Bit 1: can the clear pass that is ending be deferred? Records it if so. */
static bool
g2_defer_empty_clear(struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_rendering_state *r = &cmdbuf->state.gfx.render;
   const struct pan_fb_layout *fb = &r->fb.layout;

   if (!(debug_get_option_g2_empty_clear_opt() & 2) || cmdbuf->state.g2_pending_clear.img ||
       fb->rt_count != 1 || r->fb.nr_samples > 1)
      return false;

   struct panvk_image_view *iview = r->color_attachments.iviews[0];
   if (!iview || r->color_attachments.preload_iviews[0])
      return false;
   struct panvk_image *img = container_of(iview->vk.image, struct panvk_image, vk);
   if (panvk_g2_diagnostics)
      panvk_g2_trace("emptyclear check layout=%d anb=%d usage=%#x vfmt=%d ifmt=%d layers=%u",
                     (int)cmdbuf->state.g2_rt_layout[0],
                     (int)vk_image_is_android_native_buffer(&img->vk), (unsigned)img->vk.usage,
                     (int)iview->vk.format, (int)img->vk.format, iview->vk.layer_count);
   if (!g2_attachment_layout(cmdbuf->state.g2_rt_layout[0]) ||
       (!vk_image_is_android_native_buffer(&img->vk) &&
        !(debug_get_option_g2_empty_clear_opt() & 4)) ||
       (img->vk.usage & (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)) ||
       iview->vk.format != img->vk.format || iview->vk.layer_count != 1)
      return false;

   cmdbuf->state.g2_pending_clear.img = img;
   cmdbuf->state.g2_pending_clear.level = iview->vk.base_mip_level;
   cmdbuf->state.g2_pending_clear.layer = iview->vk.base_array_layer;
   for (unsigned c = 0; c < 4; c++)
      cmdbuf->state.g2_pending_clear.color[c] = r->fb.load.rts[0].clear.color.ui[c];
   return true;
}

void
panvk_per_arch(g2_flush_pending_clear)(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_image *img = cmdbuf->state.g2_pending_clear.img;
   if (!img)
      return;

   cmdbuf->state.g2_pending_clear.img = NULL;
   VkClearColorValue color;
   for (unsigned c = 0; c < 4; c++)
      color.uint32[c] = cmdbuf->state.g2_pending_clear.color[c];
   const VkImageSubresourceRange range = {
      .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
      .baseMipLevel = cmdbuf->state.g2_pending_clear.level,
      .levelCount = 1,
      .baseArrayLayer = cmdbuf->state.g2_pending_clear.layer,
      .layerCount = 1,
   };
   if (panvk_g2_diagnostics)
      panvk_g2_trace("emptyclear flush %ux%u", img->vk.extent.width, img->vk.extent.height);
   cmdbuf->state.g2_pending_clear.flushing = true;
   panvk_per_arch(CmdClearColorImage)(panvk_cmd_buffer_to_handle(cmdbuf),
                                      panvk_image_to_handle(img),
                                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, &color, 1, &range);
   cmdbuf->state.g2_pending_clear.flushing = false;
}

void
panvk_per_arch(g2_pending_clear_barrier)(struct panvk_cmd_buffer *cmdbuf,
                                         const VkDependencyInfo *info)
{
   const struct panvk_image *pimg = cmdbuf->state.g2_pending_clear.img;
   if (!pimg)
      return;

   for (uint32_t i = 0; i < info->imageMemoryBarrierCount; i++) {
      const VkImageMemoryBarrier2 *ib = &info->pImageMemoryBarriers[i];
      VK_FROM_HANDLE(panvk_image, img, ib->image);
      if (img == pimg &&
          !(g2_attachment_layout(ib->newLayout) && ib->oldLayout == ib->newLayout &&
            ib->srcQueueFamilyIndex == ib->dstQueueFamilyIndex)) {
         panvk_per_arch(g2_flush_pending_clear)(cmdbuf);
         return;
      }
   }
}

/* Bit 1, at the start of a pass: returns the colour attachment whose load turns into the
 * deferred clear, or -1. Any other use of the image issues the clear first. */
static int
g2_pending_clear_begin(struct panvk_cmd_buffer *cmdbuf, const VkRenderingInfo *info)
{
   struct panvk_image *pimg = cmdbuf->state.g2_pending_clear.img;
   if (!pimg)
      return -1;

   int convert = -1;
   bool flush = false, overwrite = false;
   const bool resuming = info->flags & VK_RENDERING_RESUMING_BIT;

   for (uint32_t i = 0; i < info->colorAttachmentCount; i++) {
      const VkRenderingAttachmentInfo *att = &info->pColorAttachments[i];
      VK_FROM_HANDLE(panvk_image_view, iview, att->imageView);
      VK_FROM_HANDLE(panvk_image_view, riview, att->resolveImageView);
      if (riview && att->resolveMode != VK_RESOLVE_MODE_NONE &&
          container_of(riview->vk.image, struct panvk_image, vk) == pimg)
         flush = true;
      if (!iview || container_of(iview->vk.image, struct panvk_image, vk) != pimg)
         continue;

      const uint32_t w = u_minify(pimg->vk.extent.width, iview->vk.base_mip_level);
      const uint32_t h = u_minify(pimg->vk.extent.height, iview->vk.base_mip_level);
      const bool whole =
         !resuming && iview->vk.base_mip_level == cmdbuf->state.g2_pending_clear.level &&
         iview->vk.base_array_layer == cmdbuf->state.g2_pending_clear.layer &&
         iview->vk.layer_count == 1 && info->layerCount == 1 && info->viewMask == 0 &&
         iview->vk.format == pimg->vk.format && info->renderArea.offset.x == 0 &&
         info->renderArea.offset.y == 0 && info->renderArea.extent.width == w &&
         info->renderArea.extent.height == h && g2_attachment_layout(att->imageLayout) &&
         att->resolveMode == VK_RESOLVE_MODE_NONE && convert < 0;
      if (whole && att->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD &&
          att->storeOp == VK_ATTACHMENT_STORE_OP_STORE)
         convert = i;
      else if (whole && (att->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ||
                         (att->loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE &&
                          att->storeOp != VK_ATTACHMENT_STORE_OP_NONE)))
         overwrite = true;
      else
         flush = true;
   }

   if (flush) {
      panvk_per_arch(g2_flush_pending_clear)(cmdbuf);
      return -1;
   }
   if (convert >= 0 || overwrite)
      cmdbuf->state.g2_pending_clear.img = NULL;
   if (panvk_g2_diagnostics && (convert >= 0 || overwrite))
      panvk_g2_trace("emptyclear %s", convert >= 0 ? "convert" : "overwritten");
   return convert;
}
#endif

static bool
g2_can_pipeline_zs(const struct pan_fb_layout *fb)
{
   if (pan_fb_can_pipeline_zs(fb))
      return true;
   if (PAN_ARCH != 15 || debug_get_option_g2_hsr() < 2)
      return false;
   return sizeof(float) * fb->sample_count * fb->tile_size_px <= fb->tile_z_budget_B;
}
#endif
#include "panfrost/lib/kmod/kbase_kmod.h"
#include "panvk_cmd_frame_shaders.h"
#include "panvk_cmd_meta.h"
#include "panvk_cmd_precomp.h"
#include "panvk_cmd_ts.h"
#include "panvk_device.h"
#include "panvk_entrypoints.h"
#include "panvk_image.h"
#include "panvk_image_view.h"
#include "panvk_instance.h"
#include "panvk_instr.h"
#include "panvk_priv_bo.h"
#include "panvk_query_pool.h"
#include "panvk_shader.h"
#include "panvk_tracepoints.h"

#include "pan_desc.h"
#include "pan_earlyzs.h"
#include "pan_encoder.h"
#include "pan_format.h"
#include "pan_jc.h"
#include "pan_props.h"
#include "pan_samples.h"
#include "pan_shader.h"

#include "util/bitscan.h"
#include "util/os_time.h"
#include "util/simple_mtx.h"
#include "vk_android.h"
#include "vk_format.h"
#include "vk_meta.h"
#include "vk_pipeline_layout.h"
#include "vk_render_pass.h"
#include "poly/geometry.h"

#if PAN_ARCH == 15
#define PANVK_IDVS_SHADING_MODE                                                 \
   (cmdbuf->state.g2_idvs_early_hw                                              \
       ? MALI_IDVS_SHADING_MODE_EARLY : MALI_IDVS_SHADING_MODE_DEFERRED)
#else
#define PANVK_IDVS_SHADING_MODE                                                 \
   (PAN_ARCH >= 15 ? MALI_IDVS_SHADING_MODE_DEFERRED : MALI_IDVS_SHADING_MODE_EARLY)
#endif

#if PAN_ARCH == 15
#define G2_FSPROF_SLOTS 8192
#define G2_FSPROF_OVERFLOW (G2_FSPROF_SLOTS - 1)

struct g2_fsprof {
   simple_mtx_t lock;
   struct panvk_priv_bo *bo;
   int64_t period;
   int64_t start_ns, last_ns;
   uint64_t draws_seen;
   uint32_t id;
   uint32_t count;
   struct {
      uint32_t hash, bytes;
      uint64_t draws, verts;
   } slots[G2_FSPROF_SLOTS];
};

void
panvk_per_arch(device_init_fsprof)(struct panvk_device *dev)
{
   const int64_t period = debug_get_option_g2_fs_profile();
   if (!period)
      return;

   struct g2_fsprof *prof = vk_zalloc(&dev->vk.alloc, sizeof(*prof), 8,
                                      VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!prof)
      return;

   const size_t size = G2_FSPROF_SLOTS * sizeof(uint64_t);
   if (panvk_priv_bo_create(dev, size, 0, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE,
                            &prof->bo) != VK_SUCCESS) {
      vk_free(&dev->vk.alloc, prof);
      return;
   }

   memset(prof->bo->addr.host, 0, size);
   simple_mtx_init(&prof->lock, mtx_plain);
   static uint32_t next_id;
   prof->id = p_atomic_inc_return(&next_id);
   prof->count = 1;
   prof->period = period;
   prof->start_ns = prof->last_ns = os_time_get_nano();
   dev->g2_fsprof = prof;
}

static void
g2_fsprof_dump(const struct g2_fsprof *prof, int64_t now, bool final)
{
   char path[96];

   snprintf(path, sizeof(path), "/storage/emulated/0/Download/panvk-fsprof/%d-%u.txt",
            (int)getpid(), prof->id);
   FILE *f = fopen(path, "a");
   if (!f)
      return;

   const uint64_t *samples = prof->bo->addr.host;

   fprintf(f, "T %" PRId64 " slots %u %s overflow %" PRIu64 "\n",
           (now - prof->start_ns) / 1000000, prof->count,
           final ? "final" : "partial", prof->slots[G2_FSPROF_OVERFLOW].draws);
   for (unsigned i = 0; i < prof->count; i++) {
      if (!prof->slots[i].draws)
         continue;

      fprintf(f, "%08x %u %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
              prof->slots[i].hash, prof->slots[i].bytes, p_atomic_read(&samples[i]),
              prof->slots[i].draws, prof->slots[i].verts);
   }
   fclose(f);
}

void
panvk_per_arch(device_finish_fsprof)(struct panvk_device *dev)
{
   struct g2_fsprof *prof = dev->g2_fsprof;
   if (!prof)
      return;

   if (prof->draws_seen && !vk_device_is_lost(&dev->vk))
      g2_fsprof_dump(prof, os_time_get_nano(), true);

   simple_mtx_destroy(&prof->lock);
   panvk_priv_bo_unref(prof->bo);
   vk_free(&dev->vk.alloc, prof);
}

/* PANVK_G2_PASS_PROF=1 (debug.mesa.panvk.g2.pass.prof, with PANVK_G2_DIAGNOSTICS), measuring only:
 * GPU timestamps around the tiling and the fragment job of every render pass, in a ring of slots.
 * Every five seconds the newest PPROF_DUMP finished ones and what the CPU did (panvk_g2_cpu_mark())
 * go to the trace file, a line each, for tools/analysis/pprof.py and pprof_frames.py. Pass merging works as without it. */
DEBUG_GET_ONCE_NUM_OPTION(g2_pass_prof, "PANVK_G2_PASS_PROF", 0)
#define PPROF_SLOTS 32768
#define PPROF_DUMP 24576
#define PPROF_DRAWS 2048
#define PPROF_COVERAGE 65536

enum { PPROF_FRAG_BEGIN, PPROF_FRAG_END, PPROF_VT_BEGIN, PPROF_VT_END, PPROF_TS_COUNT };

struct g2_pprof {
   struct panvk_priv_bo *bo;
   uint32_t next, dumped;
   int64_t last_ns;
   struct {
      uint16_t w, h, tile;
      uint8_t rts, loads, stores, why;
      uint32_t draws, passes, fmt;
   } info[PPROF_SLOTS];
   /* PANVK_G2_PASS_PROF=2: the last draws, for g2_pprof_dump_draws(). 3 also makes every draw wait
    * for the vertex work before it and stores the time and the arguments of the draw before. */
   struct panvk_priv_bo *draw_bo;
   struct panvk_priv_bo *coverage_bo;
   uint32_t next_coverage, dumped_coverage;
   uint32_t next_draw;
   struct {
      uint32_t slot, hash, bytes, instrs, ls, attribs, flags;
      struct panvk_draw_info draw;
   } draw[PPROF_DRAWS];
};

struct g2_pprof_draw_gpu {
   uint64_t begin;
   uint32_t prev[6];
};

/* With what the arguments of the indirect ones hold now: one line for each draw command. */
static void
g2_pprof_dump_draws(const struct g2_pprof *prof)
{
   const uint32_t next = p_atomic_read(&prof->next_draw);
   const struct g2_pprof_draw_gpu *gpu = prof->draw_bo ? prof->draw_bo->addr.host : NULL;
   char text[8192];
   int length = 0;

   for (uint32_t i = next - MIN2(next, PPROF_DRAWS / 2); i != next; i++) {
      __typeof__(prof->draw[0]) d = prof->draw[i % PPROF_DRAWS];
      uint32_t count = 1, used = 0, max = 0;
      uint64_t verts = (uint64_t)d.draw.vertex.count * d.draw.instance.count;
      uint64_t inst = d.draw.instance.count;

      if (d.draw.indirect.buffer_dev_addr) {
         count = d.draw.indirect.draw_count;
         if (d.draw.indirect.count_buffer_dev_addr) {
            uint32_t n = 0;
            panvk_per_arch(g2_mark_read)(d.draw.indirect.count_buffer_dev_addr, &n, 4);
            count = MIN2(n, count);
         }
         verts = inst = 0;
         for (uint32_t k = 0; k < MIN2(count, 4096); k++) {
            uint32_t a[2] = {0};
            panvk_per_arch(g2_mark_read)(d.draw.indirect.buffer_dev_addr +
                                            (uint64_t)k * d.draw.indirect.stride, a, 8);
            verts += (uint64_t)a[0] * a[1];
            inst += a[1];
            used += a[0] && a[1];
            max = MAX2(max, a[0]);
         }
      }
      length += snprintf(text + length, sizeof(text) - length,
                         " pprofdraw %u %08x b%u i%u ls%u at%u fl%u ix%u prim%u ind%u max%u n%u used%u "
                         "inst%" PRIu64 " idx%" PRIu64 " big%u t%" PRIu64 " p%ux%u\n",
                         d.slot, d.hash, d.bytes, d.instrs, d.ls, d.attribs, d.flags, d.draw.index.index_size,
                         d.draw.prim, d.draw.indirect.buffer_dev_addr != 0, d.draw.indirect.draw_count,
                         count, used, inst, verts, max,
                         gpu ? gpu[i % PPROF_DRAWS].begin : 0,
                         gpu ? gpu[i % PPROF_DRAWS].prev[0] : 0,
                         gpu ? gpu[i % PPROF_DRAWS].prev[1] : 0);
      if (length > (int)sizeof(text) - 256) {
         panvk_g2_trace_block(text, length);
         length = 0;
      }
   }
   panvk_g2_trace_block(text, length);
}

static void
g2_pprof_wait(uint64_t from_ns, uint64_t to_ns, int ret)
{
   panvk_g2_cpu_mark('W', from_ns, to_ns, ret != 0);
}

void
panvk_per_arch(device_init_pprof)(struct panvk_device *dev)
{
   if (!debug_get_option_g2_pass_prof() || !panvk_g2_diagnostics)
      return;

   struct g2_pprof *prof =
      vk_zalloc(&dev->vk.alloc, sizeof(*prof), 8, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!prof)
      return;
   if (panvk_priv_bo_create(dev, PPROF_SLOTS * PPROF_TS_COUNT * sizeof(uint64_t), 0,
                            VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &prof->bo) != VK_SUCCESS) {
      vk_free(&dev->vk.alloc, prof);
      return;
   }
   if (debug_get_option_g2_pass_prof() == 3)
      panvk_priv_bo_create(dev, PPROF_DRAWS * sizeof(struct g2_pprof_draw_gpu), 0,
                           VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &prof->draw_bo);
   if (panvk_g2_profile_pid && debug_get_option_g2_pass_prof() == 4) {
      const size_t size = PPROF_COVERAGE * sizeof(uint64_t);
      if (panvk_priv_bo_create(dev, size, 0, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE,
                               &prof->coverage_bo) == VK_SUCCESS)
         memset(prof->coverage_bo->addr.host, 0, size);
   }
   prof->last_ns = os_time_get_nano();
   dev->g2_pprof = prof;
   panvk_g2_cpu_marks = true;
   pan_kmod_kbase_wait_hook = g2_pprof_wait;
}

void
panvk_per_arch(device_finish_pprof)(struct panvk_device *dev)
{
   if (!dev->g2_pprof)
      return;
   panvk_priv_bo_unref(dev->g2_pprof->bo);
   panvk_priv_bo_unref(dev->g2_pprof->draw_bo);
   panvk_priv_bo_unref(dev->g2_pprof->coverage_bo);
   vk_free(&dev->vk.alloc, dev->g2_pprof);
   dev->g2_pprof = NULL;
}

void
panvk_per_arch(g2_pprof_dump)(const struct panvk_device *dev)
{
   struct g2_pprof *prof = dev->g2_pprof;
   const int64_t now = os_time_get_nano();

   const int64_t last = prof ? p_atomic_read(&prof->last_ns) : 0;
   if (!prof || !panvk_g2_dumping() ||
       now - last < (panvk_g2_profile_pid ? 100000000ll : 5000000000ll) ||
       p_atomic_cmpxchg(&prof->last_ns, last, now) != last)
      return;
   /* The newest ones may not have run yet. */
   const uint32_t next = p_atomic_read(&prof->next);
   if (panvk_g2_profile_pid ? next == prof->dumped : next < 1024)
      return;
   const uint32_t end = panvk_g2_profile_pid ? next : next - 768;
   const uint32_t begin = end - MIN2(end - MIN2(prof->dumped, end), PPROF_DUMP);
   prof->dumped = end;
   char text[8192];
   int length = 0;
   panvk_g2_trace("pprof begin freq=%" PRIu64, dev->kmod.dev->props.timestamp_frequency);
   for (uint32_t i = begin; i != end; i++) {
      const uint32_t s = i % PPROF_SLOTS;
      const uint64_t *ts = (const uint64_t *)prof->bo->addr.host + s * PPROF_TS_COUNT;
      __typeof__(prof->info[0]) in = prof->info[s];

      length += snprintf(text + length, sizeof(text) - length,
                         " pprof %u %ux%u t%u rt%u z%u ld%x st%x f%u d%u p%u w%u %" PRIu64
                         " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n", i, in.w, in.h, in.tile,
                         in.rts & 15, in.rts >> 4, in.loads, in.stores, in.fmt, in.draws,
                         in.passes, in.why, ts[PPROF_FRAG_BEGIN], ts[PPROF_FRAG_END],
                         ts[PPROF_VT_BEGIN], ts[PPROF_VT_END]);
      if (length > (int)sizeof(text) - 256) {
         panvk_g2_trace_block(text, length);
         length = 0;
      }
   }
   panvk_g2_trace_block(text, length);
   if (prof->coverage_bo) {
      const uint64_t *samples = prof->coverage_bo->addr.host;
      const uint32_t stop = MIN2(p_atomic_read(&prof->next_coverage), PPROF_COVERAGE);
      length = 0;
      for (uint32_t i = prof->dumped_coverage; i < stop; i++) {
         length += snprintf(text + length, sizeof(text) - length,
                            " coverage %u %" PRIu64 "\n", i + 1, p_atomic_read(&samples[i]));
         if (length > (int)sizeof(text) - 64) {
            panvk_g2_trace_block(text, length);
            length = 0;
         }
      }
      panvk_g2_trace_block(text, length);
      prof->dumped_coverage = stop;
   }
   if (!panvk_g2_profile_pid && debug_get_option_g2_pass_prof() >= 2)
      g2_pprof_dump_draws(prof);
   panvk_g2_cpu_mark_dump();
}

static uint32_t
g2_pprof_slot(struct panvk_cmd_buffer *cmdbuf)
{
   struct g2_pprof *prof = to_panvk_device(cmdbuf->vk.base.device)->g2_pprof;

   if (!cmdbuf->state.g2_pprof.slot) {
      const uint32_t s = (p_atomic_inc_return(&prof->next) - 1) % PPROF_SLOTS;

      memset((uint64_t *)prof->bo->addr.host + s * PPROF_TS_COUNT, 0,
             PPROF_TS_COUNT * sizeof(uint64_t));
      memset(&prof->info[s], 0, sizeof(prof->info[s]));
      cmdbuf->state.g2_pprof.slot = s + 1;
   }
   return cmdbuf->state.g2_pprof.slot - 1;
}

static void
g2_pprof_stamp(struct panvk_cmd_buffer *cmdbuf, struct cs_builder *b, unsigned what,
               struct cs_async_op async)
{
   const struct g2_pprof *prof = to_panvk_device(cmdbuf->vk.base.device)->g2_pprof;
   if (!prof || !panvk_g2_recording())
      return;

   struct cs_index addr = cs_scratch_reg64(b, CS_REG_SCRATCH_COUNT - 2);

   if (!async.indirect)
      async.signal_slot = SB_ID(DEFERRED_SYNC);
   cs_move64_to(b, addr, prof->bo->addr.dev +
                            (g2_pprof_slot(cmdbuf) * PPROF_TS_COUNT + what) * sizeof(uint64_t));
   cs_store_state(b, addr, 0, MALI_CS_STATE_TIMESTAMP, async);
}

/* PANVK_G2_PASS_PROF=2 and 3. Flags: 1 stores memory, 2 stores a position only, 4 the shaded varyings
 * come with the vertices. */
static uint64_t
g2_pprof_draw(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader_variant *vs,
              const struct panvk_shader_variant *fs, const struct panvk_draw_info *draw)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct g2_pprof *prof = dev->g2_pprof;
   if (likely(!prof) || !panvk_g2_recording() || debug_get_option_g2_pass_prof() < 2)
      return 0;

   uint64_t sample_addr = 0;
   const uint32_t i = (p_atomic_inc_return(&prof->next_draw) - 1) % PPROF_DRAWS;
   __typeof__(prof->draw[0]) *d = &prof->draw[i];
   d->slot = g2_pprof_slot(cmdbuf);
   d->hash = vs->bin_ptr ? _mesa_hash_data(vs->bin_ptr, vs->bin_size) : 0;
   d->bytes = vs->bin_size;
   d->instrs = vs->info.stats.valhall.instrs;
   d->ls = (uint32_t)vs->info.stats.valhall.ls;
   d->attribs = util_bitcount(cmdbuf->vk.dynamic_graphics_state.vi->attributes_valid);
   d->flags = vs->info.writes_global | (cmdbuf->state.gfx.fs.shader == NULL) << 1 |
              cmdbuf->state.g2_idvs_early_hw << 2;
   d->draw = *draw;
   if (panvk_g2_profile_pid) {
      char suffix[32] = {0};
      if (debug_get_option_g2_pass_prof() == 4) {
         uint32_t id = 0;
         if (prof->coverage_bo && !dev->g2_fsprof &&
             cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&
             cmdbuf->state.gfx.occlusion_query.mode == MALI_OCCLUSION_MODE_DISABLED &&
             !cmdbuf->state.gfx.occlusion_query.syncobj &&
             !cmdbuf->state.gfx.poly.last &&
             p_atomic_read(&prof->next_coverage) < PPROF_COVERAGE) {
            const uint32_t n = p_atomic_inc_return(&prof->next_coverage);
            if (n <= PPROF_COVERAGE) {
               id = n;
               sample_addr = prof->coverage_bo->addr.dev + (n - 1) * sizeof(uint64_t);
            }
         }
         snprintf(suffix, sizeof(suffix), " sample=%u", id);
      }
      const uint32_t hash = fs && fs->bin_ptr ? _mesa_hash_data(fs->bin_ptr, fs->bin_size) : 0;
      panvk_g2_trace("draw slot=%u vs=%08x bytes=%u flags=%u indirect=%u count=%u instances=%u "
                     "fs=%08x fbytes=%u fregs=%u ftls=%u finstrs=%u ftex=%u%s",
                     d->slot, d->hash, d->bytes, d->flags, !!draw->indirect.buffer_dev_addr,
                     draw->indirect.buffer_dev_addr ? draw->indirect.draw_count : draw->vertex.count,
                     draw->indirect.buffer_dev_addr ? 0 : draw->instance.count, hash,
                     fs ? fs->bin_size : 0, fs ? fs->info.work_reg_count : 0,
                     fs ? fs->info.tls_size : 0, fs ? fs->info.stats.valhall.instrs : 0,
                     fs ? (unsigned)fs->info.stats.valhall.t : 0, suffix);
   }

   if (prof->draw_bo) {
      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
      struct cs_index addr = cs_scratch_reg64(b, CS_REG_SCRATCH_COUNT - 2);

      cs_wait_slots(b, dev->csf.sb.all_iters_mask);
      cs_move64_to(b, addr, prof->draw_bo->addr.dev + i * sizeof(struct g2_pprof_draw_gpu));
      cs_store(b, cs_sr_reg_tuple(b, IDVS, INDEX_COUNT, 5), addr, BITFIELD_MASK(5),
               offsetof(struct g2_pprof_draw_gpu, prev));
      cs_flush_stores(b);
      struct cs_async_op now = cs_now();
      now.signal_slot = SB_ID(DEFERRED_SYNC);
      cs_store_state(b, addr, 0, MALI_CS_STATE_TIMESTAMP, now);
   }
   return sample_addr;
}

/* The fragment job of the slot is recorded. */
static void
g2_pprof_done(struct panvk_cmd_buffer *cmdbuf)
{
   struct g2_pprof *prof = to_panvk_device(cmdbuf->vk.base.device)->g2_pprof;
   if (!prof)
      return;
   if (!panvk_g2_recording()) {
      memset(&cmdbuf->state.g2_pprof, 0, sizeof(cmdbuf->state.g2_pprof));
      return;
   }

   const struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   const struct pan_fb_layout *fb = &render->fb.layout;
   __typeof__(prof->info[0]) *in = &prof->info[g2_pprof_slot(cmdbuf)];

   in->w = fb->width_px;
   in->h = fb->height_px;
   in->tile = MIN2(fb->tile_size_px, UINT16_MAX);
   in->rts = fb->rt_count | (fb->z_format != PIPE_FORMAT_NONE) << 4 |
             (fb->s_format != PIPE_FORMAT_NONE) << 5;
   for (unsigned i = 0; i < MIN2(fb->rt_count, 6); i++) {
      in->loads |= (render->fb.load.rts[i].in_bounds_load == PAN_FB_LOAD_IMAGE) << i;
      in->stores |= render->fb.store.rts[i].store << i;
   }
   in->loads |= (render->fb.load.z.in_bounds_load == PAN_FB_LOAD_IMAGE) << 6 |
                (render->fb.load.s.in_bounds_load == PAN_FB_LOAD_IMAGE) << 7;
   in->stores |= render->fb.store.zs.store << 6 | render->fb.store.s.store << 7;
   in->fmt = fb->rt_count ? fb->rt_formats[0] : fb->z_format;
   in->draws = cmdbuf->state.g2_pprof.draws;
   in->passes = cmdbuf->state.g2_pprof.passes;
   in->why = cmdbuf->state.g2_pprof.why;
   panvk_g2_trace("pprofjob slot=%u why=%u passes=%u draws=%u", cmdbuf->state.g2_pprof.slot - 1, in->why,
                  in->passes, in->draws);
   memset(&cmdbuf->state.g2_pprof, 0, sizeof(cmdbuf->state.g2_pprof));
}

/* PANVK_G2_VS_PROFILE=<seconds> (debug.mesa.panvk.g2.vs.profile), measuring only, default 0:
 * CPU-side count of the draws recorded per vertex shader binary (hash, bytes, the compiler's
 * instruction and load/store counts, draws, vertices x instances, indirect draws, whose vertex
 * count is unknown here). Every <seconds> (checked each 256 draws) the cumulative table is
 * appended to Download/panvk-fsprof/vs-<pid>.txt. Nothing changes on the GPU side. */
DEBUG_GET_ONCE_NUM_OPTION(g2_vs_profile, "PANVK_G2_VS_PROFILE", 0)
/* Measuring only: drop the draws whose vertex shader binary has this hash (the vs-<pid>.txt and
 * 0-<hash>.bin names). 0 (default) drops nothing. */
DEBUG_GET_ONCE_NUM_OPTION(g2_skip_vs_hash, "PANVK_G2_SKIP_VS_HASH", 0)
DEBUG_GET_ONCE_NUM_OPTION(g2_skip_vs_hash2, "PANVK_G2_SKIP_VS_HASH2", 0)
/* Pricing only: PANVK_G2_SPIN_DRAW_NS=N spins N ns on every draw recorded, to see what CPU time on
 * the thread that records costs the frame rate. 0 (default) does nothing. */
DEBUG_GET_ONCE_NUM_OPTION(g2_spin_draw_ns, "PANVK_G2_SPIN_DRAW_NS", 0)
/* PANVK_G2_TSD_PER_DRAW=1: draws whose vertex and fragment shaders use no stack get a thread
 * storage descriptor of size 0, like the vendor driver. 0 (default): every draw of a command
 * buffer points at one descriptor, sized for the largest stack in it. */
DEBUG_GET_ONCE_NUM_OPTION(g2_tsd_per_draw, "PANVK_G2_TSD_PER_DRAW", 0)
/* Measuring only: drop the draws in any of these classes. 1 no fragment shader, 2 vertex shader
 * writes memory, 4 fragment shader and no vertex memory write, 8 instanced, 16 indirect,
 * 32 vertex shader uses the stack, 64 extended position FIFO. 0 (default) drops nothing. */
DEBUG_GET_ONCE_NUM_OPTION(g2_skip_class, "PANVK_G2_SKIP_CLASS", 0)
/* Measuring only: drop draws that have a fragment shader and at least this many bytes of generic
 * varyings per vertex. 0 (default) drops nothing. */
DEBUG_GET_ONCE_NUM_OPTION(g2_skip_vary, "PANVK_G2_SKIP_VARY", 0)

#define G2_VSPROF_SLOTS 2048

static struct {
   simple_mtx_t lock;
   int64_t start_ns, last_ns;
   uint64_t draws_seen;
   uint32_t count;
   struct {
      uint32_t hash, bytes, instrs, ls;
      uint64_t draws, verts, indirect;
   } slots[G2_VSPROF_SLOTS];
} g2_vsprof = { .lock = SIMPLE_MTX_INITIALIZER, .count = 1 };

static void
g2_vsprof_draw(const struct panvk_shader_variant *vs, const struct panvk_draw_info *draw)
{
   const int64_t period = debug_get_option_g2_vs_profile();
   if (period <= 0 || !vs)
      return;

   simple_mtx_lock(&g2_vsprof.lock);
   struct panvk_shader_variant *w = (struct panvk_shader_variant *)vs;
   if (!w->g2_prof_slot || w->g2_prof_bin != vs->bin_ptr) {
      unsigned i = 0;
      if (vs->bin_ptr && vs->bin_size) {
         const uint32_t hash = _mesa_hash_data(vs->bin_ptr, vs->bin_size);
         for (i = 1; i < g2_vsprof.count; i++) {
            if (g2_vsprof.slots[i].hash == hash && g2_vsprof.slots[i].bytes == vs->bin_size)
               break;
         }
         if (i == g2_vsprof.count && i < G2_VSPROF_SLOTS) {
            g2_vsprof.slots[i].hash = hash;
            g2_vsprof.slots[i].bytes = vs->bin_size;
            g2_vsprof.slots[i].instrs = vs->info.stats.valhall.instrs;
            g2_vsprof.slots[i].ls = (uint32_t)vs->info.stats.valhall.ls;
            g2_vsprof.count++;
         } else if (i == G2_VSPROF_SLOTS) {
            i = 0;
         }
      }
      w->g2_prof_slot = i;
      w->g2_prof_bin = vs->bin_ptr;
   }

   const unsigned slot = w->g2_prof_slot;
   g2_vsprof.slots[slot].draws++;
   if (draw->indirect.buffer_dev_addr)
      g2_vsprof.slots[slot].indirect++;
   else
      g2_vsprof.slots[slot].verts +=
         (uint64_t)draw->vertex.count * MAX2(draw->instance.count, 1);

   const int64_t now = os_time_get_nano();
   if (!g2_vsprof.start_ns)
      g2_vsprof.start_ns = g2_vsprof.last_ns = now;
   if (!(++g2_vsprof.draws_seen & 255) && (now - g2_vsprof.last_ns) / 1000000000 >= period) {
      g2_vsprof.last_ns = now;
      char path[96];
      snprintf(path, sizeof(path), "/storage/emulated/0/Download/panvk-fsprof/vs-%d.txt",
               (int)getpid());
      FILE *f = fopen(path, "a");
      if (f) {
         fprintf(f, "T %" PRId64 " slots %u\n", (now - g2_vsprof.start_ns) / 1000000,
                 g2_vsprof.count);
         for (unsigned i = 0; i < g2_vsprof.count; i++) {
            if (g2_vsprof.slots[i].draws)
               fprintf(f, "%08x %u %u %u %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
                       g2_vsprof.slots[i].hash, g2_vsprof.slots[i].bytes,
                       g2_vsprof.slots[i].instrs, g2_vsprof.slots[i].ls,
                       g2_vsprof.slots[i].draws, g2_vsprof.slots[i].verts,
                       g2_vsprof.slots[i].indirect);
         }
         fclose(f);
      }
   }
   simple_mtx_unlock(&g2_vsprof.lock);
}

static uint64_t
g2_fsprof_slot(struct g2_fsprof *prof, const struct panvk_shader_variant *fs,
               const struct panvk_draw_info *draw)
{
   unsigned slot = 0;

   simple_mtx_lock(&prof->lock);
   if (fs) {
      struct panvk_shader_variant *w = (struct panvk_shader_variant *)fs;

      if (!w->g2_prof_slot || w->g2_prof_bin != fs->bin_ptr) {
         unsigned i = G2_FSPROF_OVERFLOW;
         if (fs->bin_ptr && fs->bin_size) {
            const uint32_t hash = _mesa_hash_data(fs->bin_ptr, fs->bin_size);
            for (i = 1; i < prof->count; i++) {
               if (prof->slots[i].hash == hash && prof->slots[i].bytes == fs->bin_size)
                  break;
            }
            if (i == prof->count && i < G2_FSPROF_OVERFLOW) {
               prof->slots[i].hash = hash;
               prof->slots[i].bytes = fs->bin_size;
               prof->count++;
            }
         }
         w->g2_prof_slot = i;
         w->g2_prof_bin = fs->bin_ptr;
      }
      slot = w->g2_prof_slot;
   }

   prof->slots[slot].draws++;
   prof->slots[slot].verts += (uint64_t)draw->vertex.count * MAX2(draw->instance.count, 1);
   prof->draws_seen++;

   if (prof->period < 0) {
      const uint64_t interval = 0 - (uint64_t)prof->period;
      if (!(prof->draws_seen % interval))
         g2_fsprof_dump(prof, os_time_get_nano(), false);
   } else if (!(prof->draws_seen & 1023)) {
      const int64_t now = os_time_get_nano();
      if ((now - prof->last_ns) / 1000000000 >= prof->period) {
         prof->last_ns = now;
         g2_fsprof_dump(prof, now, false);
      }
   }
   simple_mtx_unlock(&prof->lock);
   return prof->bo->addr.dev + slot * sizeof(uint64_t);
}
#endif

static bool
render_needs_zs_crc_ext(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   struct pan_fb_desc_info info = {
      .fb = &render->fb.layout,
      .store = &render->fb.store,
   };
   struct pan_fb_desc_info info_spill = {
      .fb = &render->fb.layout,
      .store = &render->fb.spill.store,
   };

   return GENX(pan_fb_needs_zs_crc_ext)(&info) ||
          GENX(pan_fb_needs_zs_crc_ext)(&info_spill);
}

static bool
render_get_crc_info(struct panvk_cmd_buffer *cmdbuf,
                    struct pan_fb_crc_rt_info *crc_info)
{
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   struct pan_fb_desc_info fbd_info = {
      .fb = &render->fb.layout,
      .store = &render->fb.store,
   };
   return GENX(pan_fb_get_crc_rt_info)(&fbd_info, crc_info);
}

static bool
render_needs_crc_patch(struct panvk_cmd_buffer *cmdbuf)
{
   struct pan_fb_crc_rt_info crc_info;
   return render_get_crc_info(cmdbuf, &crc_info);
}

#if PAN_ARCH < 14
static enum cs_reg_perm
provoking_vertex_fn_reg_perm_cb(struct cs_builder *b, unsigned reg)
{
   return CS_REG_RW;
}

#define PROVOKING_VERTEX_FN_MAX_SIZE 512

static size_t
generate_fn_set_fbds_provoking_vertex(struct panvk_device *dev,
                                      struct cs_buffer fn_mem, bool has_zs_ext,
                                      uint32_t rt_count,
                                      uint32_t *dump_region_size)
{
   const struct drm_panthor_csif_info *csif_info =
      panthor_kmod_get_csif_props(dev->kmod.dev);

   struct cs_builder b;
   struct cs_builder_conf conf = {
      .nr_registers = csif_info->cs_reg_count,
      .nr_kernel_registers = MAX2(csif_info->unpreserved_cs_reg_count, 4),
      .reg_perm = provoking_vertex_fn_reg_perm_cb,
      .ls_sb_slot = SB_ID(LS),
   };
   cs_builder_init(&b, &conf, fn_mem);

   struct cs_function function;
   struct cs_function_ctx function_ctx = {
      .ctx_reg = cs_subqueue_ctx_reg(&b),
      .dump_addr_offset =
         offsetof(struct panvk_cs_subqueue_context, reg_dump_addr),
   };

   cs_function_def(&b, &function, function_ctx) {
      uint32_t fbd_sz = get_fbd_size(has_zs_ext, rt_count);

      /* argument passed in by the caller */
      struct cs_index fbd_count = cs_scratch_reg32(&b, 0);

      /* normal scratch regs */
      struct cs_index scratch_reg = cs_scratch_reg32(&b, 1);
      struct cs_index fbd_addr = cs_scratch_reg64(&b, 2);

      cs_add_imm64(&b, fbd_addr, cs_sr_reg64(&b, FRAGMENT, FBD_POINTER), 0);

      cs_while(&b, MALI_CS_CONDITION_GREATER, fbd_count) {
         /* provoking_vertex flag is bit 14 of word 11 */
         unsigned offset = 11 * 4;
         cs_load32_to(&b, scratch_reg, fbd_addr, offset);
         cs_flush_loads(&b);
         cs_add_imm32(&b, scratch_reg, scratch_reg, -(1 << 14));
         cs_store32(&b, scratch_reg, fbd_addr, offset);
         cs_flush_stores(&b);

         cs_add_imm32(&b, fbd_count, fbd_count, -1);
         cs_add_imm64(&b, fbd_addr, fbd_addr, fbd_sz);
      }
   }

   assert(cs_is_valid(&b));
   cs_end(&b);
   cs_builder_fini(&b);

   *dump_region_size = function.dump_size;

   return function.length * sizeof(uint64_t);
}

static uint32_t
get_fn_set_fbds_provoking_vertex_idx(bool has_zs_ext, uint32_t rt_count)
{
   assert(rt_count >= 1 && rt_count <= MAX_RTS);
   uint32_t idx = has_zs_ext * MAX_RTS + (rt_count - 1);
   assert(idx < 2 * MAX_RTS);
   return idx;
}

static uint32_t
calc_fn_set_fbds_provoking_vertex_idx(struct panvk_cmd_buffer *cmdbuf)
{
   const bool has_zs_ext = render_needs_zs_crc_ext(cmdbuf);
   return get_fn_set_fbds_provoking_vertex_idx(
      has_zs_ext, cmdbuf->state.gfx.render.fb.layout.rt_count);
}

VkResult
panvk_per_arch(device_draw_context_init)(struct panvk_device *dev)
{
   dev->draw_ctx = vk_zalloc(&dev->vk.alloc,
            sizeof(struct panvk_device_draw_context),
            _Alignof(struct panvk_device_draw_context),
            VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (dev->draw_ctx == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   const uint32_t fns_bo_size = PROVOKING_VERTEX_FN_MAX_SIZE * 2 * MAX_RTS;
   VkResult result = panvk_priv_bo_create(
      dev, fns_bo_size,
      panvk_device_adjust_bo_flags(dev, PAN_KMOD_BO_FLAG_WB_MMAP),
      VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, &dev->draw_ctx->fns_bo);
   if (result != VK_SUCCESS)
      goto free_draw_ctx;

   for (uint32_t has_zs_ext = 0; has_zs_ext <= 1; has_zs_ext++) {
      for (uint32_t rt_count = 1; rt_count <= MAX_RTS; rt_count++) {
         uint32_t idx =
            get_fn_set_fbds_provoking_vertex_idx(has_zs_ext, rt_count);
         /* Check that we have calculated a fn_stride if we need it to offset
          * addresses. */
         assert(idx == 0 ||
                dev->draw_ctx->fn_set_fbds_provoking_vertex_stride != 0);
         size_t offset =
            idx * dev->draw_ctx->fn_set_fbds_provoking_vertex_stride;

         struct cs_buffer fn_mem = {
            .cpu = dev->draw_ctx->fns_bo->addr.host + offset,
            .gpu = dev->draw_ctx->fns_bo->addr.dev + offset,
            .capacity = PROVOKING_VERTEX_FN_MAX_SIZE / sizeof(uint64_t),
         };

         uint32_t dump_region_size;
         size_t fn_length =
            generate_fn_set_fbds_provoking_vertex(dev, fn_mem, has_zs_ext,
                                                  rt_count, &dump_region_size);

         /* All functions must have the same length */
         assert(idx == 0 ||
                fn_length == dev->draw_ctx->fn_set_fbds_provoking_vertex_stride);
         dev->draw_ctx->fn_set_fbds_provoking_vertex_stride = fn_length;
         dev->dump_region_size[PANVK_SUBQUEUE_VERTEX_TILER] =
            MAX2(dev->dump_region_size[PANVK_SUBQUEUE_VERTEX_TILER],
                 dump_region_size);
      }
   }

   panvk_priv_bo_flush(dev->draw_ctx->fns_bo, 0, fns_bo_size);

   return VK_SUCCESS;

free_draw_ctx:
   vk_free(&dev->vk.alloc, dev->draw_ctx);
   return result;
}

void
panvk_per_arch(device_draw_context_cleanup)(struct panvk_device *dev)
{
   panvk_priv_bo_unref(dev->draw_ctx->fns_bo);
   vk_free(&dev->vk.alloc, dev->draw_ctx);
}
#endif /* PAN_ARCH < 14 */

static uint32_t
vs_attribs_read(const struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_shader *vs = cmdbuf->state.gfx.vs.shader;
   const struct panvk_shader_variant *sw = panvk_shader_sw_variant(vs);
   const uint64_t read = panvk_shader_hw_variant(vs)->info.attributes_read |
                         (sw ? sw->info.attributes_read : 0);

   STATIC_ASSERT(MAX_VS_ATTRIBS == 32);
   return read >> VERT_ATTRIB_GENERIC0;
}

#if PAN_ARCH == 15
static uint32_t
g2_used_vbs(const struct panvk_cmd_buffer *cmdbuf)
{
   if (unlikely(cmdbuf->state.gfx.poly.last || cmdbuf->state.gfx.gs.shader ||
                panvk_shader_xfb_variant(cmdbuf->state.gfx.vs.shader)))
      return UINT32_MAX;

   return cmdbuf->state.gfx.vi.used_vbs;
}
#endif

static void
prepare_vi(struct panvk_cmd_buffer *cmdbuf)
{
   /* The strides are looked at too: an instance attribute with stride 0 does not move with the
    * base instance. */
   if (!(PAN_ARCH == 15 && gfx_state_dirty(cmdbuf, VS)) &&
       !dyn_gfx_state_dirty(cmdbuf, VI) &&
       !dyn_gfx_state_dirty(cmdbuf, VI_BINDINGS_VALID) &&
       !dyn_gfx_state_dirty(cmdbuf, VI_BINDING_STRIDES))
      return;

   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_vertex_input_state *vi = dyns->vi;

   uint32_t attribs = vi->attributes_valid;
#if PAN_ARCH == 15
   cmdbuf->state.gfx.vi.attribs_read = vs_attribs_read(cmdbuf);
   attribs &= cmdbuf->state.gfx.vi.attribs_read;
   uint32_t used_vbs = 0;
#endif

   cmdbuf->state.gfx.vi.attribs_changing_on_base_instance = 0;
   u_foreach_bit(i, attribs) {
#if PAN_ARCH == 15
      if (vi->attributes[i].binding >= MAX_VBS)
         continue;
      used_vbs |= BITFIELD_BIT(vi->attributes[i].binding);
#endif
      const struct vk_vertex_binding_state *binding =
         &vi->bindings[vi->attributes[i].binding];
      const uint32_t stride =
         dyns->vi_binding_strides[vi->attributes[i].binding];

      if (binding->input_rate == VK_VERTEX_INPUT_RATE_INSTANCE && stride != 0) {
         cmdbuf->state.gfx.vi.attribs_changing_on_base_instance |=
            BITFIELD_BIT(i);
      }
   }
#if PAN_ARCH == 15
   cmdbuf->state.gfx.vi.used_vbs = used_vbs;
#endif
}

static void
emit_vs_attrib(struct panvk_cmd_buffer *cmdbuf,
               uint32_t attrib_idx, uint32_t vb_desc_offset,
               struct mali_attribute_packed *desc)
{
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_vertex_input_state *vi = dyns->vi;
   const struct vk_vertex_attribute_state *attrib_info =
      &vi->attributes[attrib_idx];
   const struct vk_vertex_binding_state *buf_info =
      &vi->bindings[attrib_info->binding];
   const uint32_t stride = dyns->vi_binding_strides[attrib_info->binding];
   bool per_instance = buf_info->input_rate == VK_VERTEX_INPUT_RATE_INSTANCE;
   enum pipe_format f = vk_format_to_pipe_format(attrib_info->format);
   unsigned buf_idx = vb_desc_offset + attrib_info->binding;

   pan_pack(desc, ATTRIBUTE, cfg) {
      cfg.offset = attrib_info->offset;

      if (per_instance)
         cfg.offset += cmdbuf->state.gfx.vi.base_instance * stride;

      cfg.format = GENX(pan_format_from_pipe_format)(f)->hw;
      cfg.table = 0;
      cfg.buffer_index = buf_idx;
      cfg.stride = stride;
      if (!per_instance) {
         /* Per-vertex */
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D;
         cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_VERTEX;
         cfg.offset_enable = true;
      } else if (buf_info->divisor == 1) {
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D;
         cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_INSTANCE;
      } else if (buf_info->divisor == 0) {
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D;
         /* HW doesn't support a zero divisor, but we can achieve the same by
          * not using a divisor and setting the stride to zero */
         cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_INSTANCE;
         cfg.stride = 0;
      } else if (util_is_power_of_two_or_zero(buf_info->divisor)) {
         /* Per-instance, POT divisor */
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D_POT_DIVISOR;
         cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_INSTANCE;
         cfg.divisor_r = __builtin_ctz(buf_info->divisor);
      } else {
         /* Per-instance, NPOT divisor */
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D_NPOT_DIVISOR;
         cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_INSTANCE;
         cfg.divisor_d = pan_compute_npot_divisor(
            buf_info->divisor, &cfg.divisor_r, &cfg.divisor_e);
      }
   }
}

#if PAN_ARCH == 15
static bool
g2_reuse_vs_sampler(struct panvk_cmd_buffer *cmdbuf, uint32_t repeat_count,
                    uint32_t attribs_read)
{
   struct panvk_shader_desc_state *desc = &cmdbuf->state.gfx.vs.desc;
   const uint32_t size = (MAX_VS_ATTRIBS + 1) * PANVK_DESCRIPTOR_SIZE;

   if (attribs_read || repeat_count != 1 || !desc->driver_set.dev_addr ||
       desc->driver_set.size < size ||
       cmdbuf->state.gfx.vs.shader->desc_info.dyn_bufs.count)
      return false;

   desc->driver_set.size = size;
   gfx_state_set_dirty(cmdbuf, DESC_STATE);
   return true;
}
#endif

static VkResult
prepare_vs_driver_set(struct panvk_cmd_buffer *cmdbuf, uint32_t repeat_count)
{
   /* The table has room for every attribute; those the shader does not read are left alone.
    * VERT_BIT_GENERIC_ALL stops at location 15 and is no use here. */
#if PAN_ARCH == 15
   const uint32_t attribs_read = cmdbuf->state.gfx.vi.attribs_read;
   if (g2_reuse_vs_sampler(cmdbuf, repeat_count, attribs_read))
      return VK_SUCCESS;
#else
   const uint32_t attribs_read = vs_attribs_read(cmdbuf);
#endif

   const struct panvk_shader_desc_info *vs_desc_info =
      &cmdbuf->state.gfx.vs.shader->desc_info;
   struct panvk_shader_desc_state *vs_desc_state = &cmdbuf->state.gfx.vs.desc;
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_vertex_input_state *vi = dyns->vi;

   uint32_t vb_mask = UINT32_MAX;
#if PAN_ARCH == 15
   vb_mask = g2_used_vbs(cmdbuf);
#endif
   if (vb_mask == UINT32_MAX) {
      uint32_t count = 0;
      u_foreach_bit(i, vi->attributes_valid) {
         if (PAN_ARCH != 15 || vi->attributes[i].binding < MAX_VBS)
            count = MAX2(vi->attributes[i].binding + 1, count);
      }
      vb_mask = BITFIELD_MASK(count);
   }
   const uint32_t vb_count = util_last_bit(vb_mask);

   uint32_t vb_offset = vs_desc_info->dyn_bufs.count + MAX_VS_ATTRIBS + 1;
   uint32_t desc_count = vb_offset + vb_count;

   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.gfx.desc_state;
   struct pan_ptr driver_set = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, repeat_count * desc_count * PANVK_DESCRIPTOR_SIZE,
      PANVK_DESCRIPTOR_SIZE);
   struct panvk_opaque_desc *descs = driver_set.cpu;

   if (!driver_set.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   for (uint32_t r = 0; r < repeat_count; r++) {
      u_foreach_bit(i, attribs_read) {
         if ((vi->attributes_valid & BITFIELD_BIT(i)) &&
             (PAN_ARCH != 15 || vi->attributes[i].binding < MAX_VBS)) {
            emit_vs_attrib(cmdbuf, i, vb_offset,
                           (struct mali_attribute_packed *)(&descs[i]));
         } else {
            /* Write a specialized AttributeDescriptor and rely on OOB behavior */
            pan_cast_and_pack(&descs[i], ATTRIBUTE, cfg) {
               cfg.table = 17; /* Invalid table, ensuring OOB access */
               cfg.format = (MALI_R16F << 12) | MALI_RGB_COMPONENT_ORDER_RGBA;
            }
         }
      }

      /* Dummy sampler always comes right after the vertex attribs. */
      pan_cast_and_pack(&descs[MAX_VS_ATTRIBS], SAMPLER, cfg) {
         cfg.clamp_integer_array_indices = false;
      }

      panvk_per_arch(cmd_fill_dyn_bufs)(
         desc_state, vs_desc_info,
         (struct mali_buffer_packed *)(&descs[MAX_VS_ATTRIBS + 1]));

      u_foreach_bit(i, vb_mask) {
         const struct panvk_attrib_buf *vb = &cmdbuf->state.gfx.vb.bufs[i];
         const bool nulldesc = (vb->address == 0 && vb->size == 0);

         if ((vi->bindings_valid & BITFIELD_BIT(i)) && !nulldesc) {
            pan_cast_and_pack(&descs[vb_offset + i], BUFFER, cfg) {
               cfg.address = vb->address;
               cfg.size = vb->size;
            }

         } else {
            /* Write a NullDescriptor and rely on OOB behavior */
            pan_cast_and_pack(&descs[vb_offset + i], NULL_DESCRIPTOR, cfg)
               ;
         }
      }

      descs += desc_count;
   }

   vs_desc_state->driver_set.dev_addr = driver_set.gpu;
   vs_desc_state->driver_set.size = desc_count * PANVK_DESCRIPTOR_SIZE;
   gfx_state_set_dirty(cmdbuf, DESC_STATE);
   return VK_SUCCESS;
}

/* Only valid to call after prepare_vi() */
static bool
vs_desc_dirty(struct panvk_cmd_buffer *cmdbuf)
{
   /* If any of the attributes change on base instance and the base instance
    * has changed, we need to re-emit regardless of what API state is dirty.
    * prepare_draw() ensures that BASE_INSTANCE is always dirty for indirect
    * draws.
    */
   if (cmdbuf->state.gfx.vi.attribs_changing_on_base_instance &&
       gfx_state_dirty(cmdbuf, BASE_INSTANCE))
      return true;

   return dyn_gfx_state_dirty(cmdbuf, VI) ||
          dyn_gfx_state_dirty(cmdbuf, VI_BINDINGS_VALID) ||
          dyn_gfx_state_dirty(cmdbuf, VI_BINDING_STRIDES) ||
          gfx_state_dirty(cmdbuf, VB) || gfx_state_dirty(cmdbuf, VS) ||
          gfx_state_dirty(cmdbuf, DESC_STATE);
}

/* The descriptor sets changed and nothing else did: the vertex attributes and buffers of the last
 * draw can stay, they only have to be put into the new resource table. */
static bool
vs_driver_set_valid(struct panvk_cmd_buffer *cmdbuf)
{
   return cmdbuf->state.gfx.vs.desc.driver_set.dev_addr &&
          !cmdbuf->state.gfx.vs.shader->desc_info.dyn_bufs.count &&
          !cmdbuf->state.gfx.vi.attribs_changing_on_base_instance &&
          !dyn_gfx_state_dirty(cmdbuf, VI) &&
          !dyn_gfx_state_dirty(cmdbuf, VI_BINDINGS_VALID) &&
          !dyn_gfx_state_dirty(cmdbuf, VI_BINDING_STRIDES) &&
          !gfx_state_dirty(cmdbuf, VB) && !gfx_state_dirty(cmdbuf, VS);
}

static VkResult
prepare_vs_desc(struct panvk_cmd_buffer *cmdbuf,
                const struct panvk_draw_info *draw)
{
#if PAN_ARCH != 15
   prepare_vi(cmdbuf);
#endif

   if (!vs_desc_dirty(cmdbuf))
      return VK_SUCCESS;

   cmdbuf->state.gfx.vs.desc_repeat_count = 0;
   if (draw->indirect.buffer_dev_addr) {
      /* BASE_INSTANCE is always dirty for indirect draws so it's safe to look
       * at the draw info here.
       */
      assert(gfx_state_dirty(cmdbuf, BASE_INSTANCE));
      if (cmdbuf->state.gfx.vi.attribs_changing_on_base_instance)
         cmdbuf->state.gfx.vs.desc_repeat_count = draw->indirect.draw_count;
   }

   const uint32_t repeat_count =
      MAX2(cmdbuf->state.gfx.vs.desc_repeat_count, 1);

   VkResult result = VK_SUCCESS;
   if (!vs_driver_set_valid(cmdbuf))
      result = prepare_vs_driver_set(cmdbuf, repeat_count);
   if (result != VK_SUCCESS)
      return result;

   const struct panvk_shader_desc_info *vs_desc_info =
      &cmdbuf->state.gfx.vs.shader->desc_info;
   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.gfx.desc_state;
   struct panvk_shader_desc_state *vs_desc_state = &cmdbuf->state.gfx.vs.desc;

   result = panvk_per_arch(cmd_prepare_shader_res_table)(
      cmdbuf, desc_state, vs_desc_info, vs_desc_state, repeat_count);
   if (result != VK_SUCCESS)
      return result;

   return VK_SUCCESS;
}

/* A geometry or tessellation shader has the descriptor layout of a compute shader: the dummy
 * sampler, then the dynamic buffers. */
static VkResult
prepare_poly_desc(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader *shader,
                  struct panvk_shader_desc_state *gs_desc_state)
{
   if (!shader || (!gfx_state_dirty(cmdbuf, GS) && !gfx_state_dirty(cmdbuf, DESC_STATE)))
      return VK_SUCCESS;

   const struct panvk_shader_desc_info *info = &shader->desc_info;
   const struct panvk_descriptor_state *desc_state = &cmdbuf->state.gfx.desc_state;
   const uint32_t desc_count = info->dyn_bufs.count + 1;
   struct pan_ptr driver_set = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, desc_count * PANVK_DESCRIPTOR_SIZE, PANVK_DESCRIPTOR_SIZE);
   struct panvk_opaque_desc *descs = driver_set.cpu;

   if (!driver_set.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   pan_cast_and_pack(&descs[0], SAMPLER, cfg) {
      cfg.clamp_integer_array_indices = false;
   }
   panvk_per_arch(cmd_fill_dyn_bufs)(desc_state, info, (struct mali_buffer_packed *)(&descs[1]));

   gs_desc_state->driver_set.dev_addr = driver_set.gpu;
   gs_desc_state->driver_set.size = desc_count * PANVK_DESCRIPTOR_SIZE;
   return panvk_per_arch(cmd_prepare_shader_res_table)(cmdbuf, desc_state, info, gs_desc_state, 1);
}

static void
emit_varying_descs(const struct panvk_cmd_buffer *cmdbuf,
                   struct mali_attribute_packed *descs)
{
   const struct panvk_shader_variant *vs = get_hw_vs(cmdbuf);
   const struct panvk_shader_variant *fs =
      panvk_shader_only_variant(get_fs(cmdbuf));

   const struct pan_varying_layout *vs_layout = &vs->info.varyings.formats;
   const struct pan_varying_layout *fs_format = &fs->info.varyings.formats;
   pan_varying_layout_require_layout(vs_layout);
   pan_varying_layout_require_format(fs_format);

   for (uint32_t i = 0; i < fs_format->count; i++) {
      const struct pan_varying_slot *fs_slot =
         pan_varying_layout_slot_at(fs_format, i);

      /* Skip empty slots and special varyings. */
      if (!fs_slot || fs_slot->section != PAN_VARYING_SECTION_GENERIC)
         continue;

      unsigned offset = 0;
      enum pipe_format format = PIPE_FORMAT_NONE;

      const struct pan_varying_slot *vs_slot =
         pan_varying_layout_find_slot(vs_layout, fs_slot->location);
      if (vs_slot) {
         nir_alu_type base_type = nir_alu_type_get_base_type(fs_slot->alu_type);
         nir_alu_type bit_size = nir_alu_type_get_type_size(vs_slot->alu_type);

         offset = vs_slot->offset;
         format = pan_varying_format(base_type | bit_size, vs_slot->ncomps);
      }

      pan_pack(&descs[i], ATTRIBUTE, cfg) {
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_VERTEX_PACKET;
         cfg.offset_enable = false;
         cfg.format = GENX(pan_format_from_pipe_format)(format)->hw;
         cfg.table = 61;
         cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_VERTEX;
         cfg.offset = 1024 + offset;
         /* On v12+, the hardware-controlled buffer is at index 1 for varyings */
         cfg.buffer_index = PAN_ARCH >= 12 ? 1 : 0;
         cfg.attribute_stride = vs_layout->generic_size_B;
         cfg.packet_stride = vs_layout->generic_size_B + 16;
      }
   }
}

static VkResult
prepare_fs_driver_set(struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_shader_desc_info *fs_desc_info =
      &cmdbuf->state.gfx.fs.shader->desc_info;
   struct panvk_shader_desc_state *fs_desc_state = &cmdbuf->state.gfx.fs.desc;
   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.gfx.desc_state;
   /* If the shader is using LD_VAR_BUF[_IMM], we do not have to set up
    * Attribute Descriptors for varying loads. */
   const uint32_t desc_count =
      fs_desc_info->fs_varying_attr_desc_count +
      fs_desc_info->dyn_bufs.count + 1;
#if PAN_ARCH == 15
   if (desc_count == 1 && fs_desc_state->driver_set.dev_addr &&
       fs_desc_state->driver_set.size == PANVK_DESCRIPTOR_SIZE) {
      gfx_state_set_dirty(cmdbuf, DESC_STATE);
      return VK_SUCCESS;
   }
#endif
   struct pan_ptr driver_set = panvk_cmd_alloc_dev_mem(
      cmdbuf, desc, desc_count * PANVK_DESCRIPTOR_SIZE, PANVK_DESCRIPTOR_SIZE);
   struct panvk_opaque_desc *descs = driver_set.cpu;

   if (desc_count && !driver_set.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   if (fs_desc_info->fs_varying_attr_desc_count > 0)
      emit_varying_descs(cmdbuf, (struct mali_attribute_packed *)(&descs[0]));

   /* Dummy sampler always comes right after the varyings. */
   const uint32_t sampler_idx = fs_desc_info->fs_varying_attr_desc_count;
   pan_cast_and_pack(&descs[sampler_idx], SAMPLER, cfg) {
      cfg.clamp_integer_array_indices = false;
   }

   panvk_per_arch(cmd_fill_dyn_bufs)(
      desc_state, fs_desc_info,
      (struct mali_buffer_packed *)(&descs[sampler_idx + 1]));

   fs_desc_state->driver_set.dev_addr = driver_set.gpu;
   fs_desc_state->driver_set.size = desc_count * PANVK_DESCRIPTOR_SIZE;
   gfx_state_set_dirty(cmdbuf, DESC_STATE);
   return VK_SUCCESS;
}

static bool
fs_desc_dirty(struct panvk_cmd_buffer *cmdbuf)
{
   return fs_user_dirty(cmdbuf) ||
          gfx_state_dirty(cmdbuf, VS) ||
          gfx_state_dirty(cmdbuf, DESC_STATE);
}

static VkResult
prepare_fs_desc(struct panvk_cmd_buffer *cmdbuf)
{
   if (!fs_desc_dirty(cmdbuf))
      return VK_SUCCESS;

   const struct panvk_shader *fs = get_fs(cmdbuf);
   struct panvk_shader_desc_state *fs_desc_state = &cmdbuf->state.gfx.fs.desc;

   if (!fs) {
      memset(fs_desc_state, 0, sizeof(*fs_desc_state));
      return VK_SUCCESS;
   }

   const struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.gfx.desc_state;

   VkResult result = prepare_fs_driver_set(cmdbuf);
   if (result != VK_SUCCESS)
      return result;

   result = panvk_per_arch(cmd_prepare_shader_res_table)(
      cmdbuf, desc_state, &fs->desc_info, fs_desc_state, 1);
   if (result != VK_SUCCESS)
      return result;

   return VK_SUCCESS;
}

static VkResult
prepare_descs(struct panvk_cmd_buffer *cmdbuf,
              const struct panvk_draw_info *draw)
{
   const struct panvk_shader *vs = cmdbuf->state.gfx.vs.shader;
   const struct panvk_shader *fs = get_fs(cmdbuf);
   struct panvk_descriptor_state *desc_state =
      &cmdbuf->state.gfx.desc_state;
   VkResult result;

   const struct panvk_shader *gs = cmdbuf->state.gfx.gs.shader;
   const struct panvk_shader *tcs = cmdbuf->state.gfx.tess.tcs;
   const struct panvk_shader *tes = cmdbuf->state.gfx.tess.tes;

   if (gfx_state_dirty(cmdbuf, DESC_STATE) ||
       gfx_state_dirty(cmdbuf, VS) ||
       fs_user_dirty(cmdbuf)) {
      uint32_t used_set_mask = vs->desc_info.used_set_mask;
      used_set_mask |= fs ? fs->desc_info.used_set_mask : 0;
      used_set_mask |= gs ? gs->desc_info.used_set_mask : 0;
      used_set_mask |= tcs ? tcs->desc_info.used_set_mask : 0;
      used_set_mask |= tes ? tes->desc_info.used_set_mask : 0;

      result = panvk_per_arch(cmd_prepare_push_descs)(cmdbuf, desc_state,
                                                      used_set_mask);
      if (result != VK_SUCCESS)
         return result;
   }

   result = prepare_vs_desc(cmdbuf, draw);
   if (result != VK_SUCCESS)
      return result;

   if (unlikely(cmdbuf->state.gfx.poly.last)) {
      result = prepare_poly_desc(cmdbuf, gs, &cmdbuf->state.gfx.gs.desc);
      if (result == VK_SUCCESS)
         result = prepare_poly_desc(cmdbuf, tcs, &cmdbuf->state.gfx.tess.tcs_desc);
      if (result == VK_SUCCESS)
         result = prepare_poly_desc(cmdbuf, tes, &cmdbuf->state.gfx.tess.tes_desc);
      if (result != VK_SUCCESS)
         return result;
   }

   result = prepare_fs_desc(cmdbuf);
   if (result != VK_SUCCESS)
      return result;

   return VK_SUCCESS;
}

static bool
has_depth_att(struct panvk_cmd_buffer *cmdbuf)
{
   return (cmdbuf->state.gfx.render.bound_attachments &
           MESA_VK_RP_ATTACHMENT_DEPTH_BIT) != 0;
}

static bool
has_stencil_att(struct panvk_cmd_buffer *cmdbuf)
{
   return (cmdbuf->state.gfx.render.bound_attachments &
           MESA_VK_RP_ATTACHMENT_STENCIL_BIT) != 0;
}

static bool
writes_depth(struct panvk_cmd_buffer *cmdbuf)
{
   const struct vk_depth_stencil_state *ds =
      &cmdbuf->vk.dynamic_graphics_state.ds;

   return has_depth_att(cmdbuf) && ds->depth.test_enable &&
          ds->depth.write_enable && ds->depth.compare_op != VK_COMPARE_OP_NEVER;
}

static bool
writes_stencil(struct panvk_cmd_buffer *cmdbuf)
{
   const struct vk_depth_stencil_state *ds =
      &cmdbuf->vk.dynamic_graphics_state.ds;

   return has_stencil_att(cmdbuf) && ds->stencil.test_enable &&
          ((ds->stencil.front.write_mask &&
            (ds->stencil.front.op.fail != VK_STENCIL_OP_KEEP ||
             ds->stencil.front.op.pass != VK_STENCIL_OP_KEEP ||
             ds->stencil.front.op.depth_fail != VK_STENCIL_OP_KEEP)) ||
           (ds->stencil.back.write_mask &&
            (ds->stencil.back.op.fail != VK_STENCIL_OP_KEEP ||
             ds->stencil.back.op.pass != VK_STENCIL_OP_KEEP ||
             ds->stencil.back.op.depth_fail != VK_STENCIL_OP_KEEP)));
}

static bool
ds_test_always_passes(struct panvk_cmd_buffer *cmdbuf)
{
   const struct vk_depth_stencil_state *ds =
      &cmdbuf->vk.dynamic_graphics_state.ds;

   if (!has_depth_att(cmdbuf))
      return true;

   if (ds->depth.test_enable && ds->depth.compare_op != VK_COMPARE_OP_ALWAYS)
      return false;

   if (ds->stencil.test_enable &&
       (ds->stencil.front.op.compare != VK_COMPARE_OP_ALWAYS ||
        ds->stencil.back.op.compare != VK_COMPARE_OP_ALWAYS))
      return false;

   return true;
}

static inline enum mali_func
translate_compare_func(VkCompareOp comp)
{
   STATIC_ASSERT(VK_COMPARE_OP_NEVER == (VkCompareOp)MALI_FUNC_NEVER);
   STATIC_ASSERT(VK_COMPARE_OP_LESS == (VkCompareOp)MALI_FUNC_LESS);
   STATIC_ASSERT(VK_COMPARE_OP_EQUAL == (VkCompareOp)MALI_FUNC_EQUAL);
   STATIC_ASSERT(VK_COMPARE_OP_LESS_OR_EQUAL == (VkCompareOp)MALI_FUNC_LEQUAL);
   STATIC_ASSERT(VK_COMPARE_OP_GREATER == (VkCompareOp)MALI_FUNC_GREATER);
   STATIC_ASSERT(VK_COMPARE_OP_NOT_EQUAL == (VkCompareOp)MALI_FUNC_NOT_EQUAL);
   STATIC_ASSERT(VK_COMPARE_OP_GREATER_OR_EQUAL ==
                 (VkCompareOp)MALI_FUNC_GEQUAL);
   STATIC_ASSERT(VK_COMPARE_OP_ALWAYS == (VkCompareOp)MALI_FUNC_ALWAYS);

   return (enum mali_func)comp;
}

static enum mali_stencil_op
translate_stencil_op(VkStencilOp in)
{
   switch (in) {
   case VK_STENCIL_OP_KEEP:
      return MALI_STENCIL_OP_KEEP;
   case VK_STENCIL_OP_ZERO:
      return MALI_STENCIL_OP_ZERO;
   case VK_STENCIL_OP_REPLACE:
      return MALI_STENCIL_OP_REPLACE;
   case VK_STENCIL_OP_INCREMENT_AND_CLAMP:
      return MALI_STENCIL_OP_INCR_SAT;
   case VK_STENCIL_OP_DECREMENT_AND_CLAMP:
      return MALI_STENCIL_OP_DECR_SAT;
   case VK_STENCIL_OP_INCREMENT_AND_WRAP:
      return MALI_STENCIL_OP_INCR_WRAP;
   case VK_STENCIL_OP_DECREMENT_AND_WRAP:
      return MALI_STENCIL_OP_DECR_WRAP;
   case VK_STENCIL_OP_INVERT:
      return MALI_STENCIL_OP_INVERT;
   default:
      UNREACHABLE("Invalid stencil op");
   }
}

static enum mali_draw_mode
translate_prim(enum mesa_prim prim)
{
   switch (prim) {
   case MESA_PRIM_POINTS:
      return MALI_DRAW_MODE_POINTS;
   case MESA_PRIM_LINES:
      return MALI_DRAW_MODE_LINES;
   case MESA_PRIM_LINE_STRIP:
      return MALI_DRAW_MODE_LINE_STRIP;
   case MESA_PRIM_TRIANGLES:
      return MALI_DRAW_MODE_TRIANGLES;
   case MESA_PRIM_TRIANGLE_STRIP:
      return MALI_DRAW_MODE_TRIANGLE_STRIP;
   case MESA_PRIM_TRIANGLE_FAN:
      return MALI_DRAW_MODE_TRIANGLE_FAN;
   case MESA_PRIM_LINES_ADJACENCY:
      return MALI_DRAW_MODE_LINES_ADJACENCY;
   case MESA_PRIM_LINE_STRIP_ADJACENCY:
      return MALI_DRAW_MODE_LINE_STRIP_ADJACENCY;
   case MESA_PRIM_TRIANGLES_ADJACENCY:
      return MALI_DRAW_MODE_TRIANGLES_ADJACENCY;
   case MESA_PRIM_TRIANGLE_STRIP_ADJACENCY:
      return MALI_DRAW_MODE_TRIANGLE_STRIP_ADJACENCY;
   default:
      UNREACHABLE("Invalid primitive type");
   }
}

static VkResult
update_tls(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_tls_state *state = &cmdbuf->state.tls;
   const struct panvk_shader_variant *vs = get_hw_vs(cmdbuf);
   const struct panvk_shader_variant *fs =
      panvk_shader_only_variant(get_fs(cmdbuf));
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   if (!cmdbuf->state.gfx.tsd) {
      if (!state->desc.gpu) {
         state->desc = panvk_cmd_alloc_desc(cmdbuf, LOCAL_STORAGE);
         if (!state->desc.gpu)
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }

      cmdbuf->state.gfx.tsd = state->desc.gpu;

      cs_update_vt_ctx(b) {
#if PAN_ARCH >= 12
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_TSD),
                      state->desc.gpu);
         cs_move64_to(b, cs_sr_reg64(b, IDVS, FRAGMENT_TSD),
                      state->desc.gpu);
#else
         cs_move64_to(b, cs_sr_reg64(b, IDVS, TSD_0), state->desc.gpu);
#endif
      }
#if PAN_ARCH == 15
      cmdbuf->state.gfx.g2_tsd_regs = state->desc.gpu;
#endif
   }

#if PAN_ARCH == 15
   if (debug_get_option_g2_tsd_per_draw()) {
      uint64_t want = cmdbuf->state.gfx.tsd;

      if (!vs->info.tls_size && !(fs && fs->info.tls_size)) {
         if (!cmdbuf->state.gfx.g2_tsd_empty) {
            struct pan_ptr empty = panvk_cmd_alloc_desc(cmdbuf, LOCAL_STORAGE);
            if (!empty.gpu)
               return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            const struct pan_tls_info none = {0};
            GENX(pan_emit_tls)(&none, empty.cpu);
            cmdbuf->state.gfx.g2_tsd_empty = empty.gpu;
         }
         want = cmdbuf->state.gfx.g2_tsd_empty;
      }

      if (cmdbuf->state.gfx.g2_tsd_regs != want) {
         cs_update_vt_ctx(b) {
            cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_TSD), want);
            cs_move64_to(b, cs_sr_reg64(b, IDVS, FRAGMENT_TSD), want);
         }
         cmdbuf->state.gfx.g2_tsd_regs = want;
      }
   }
#endif

   state->info.tls.size =
      MAX3(vs->info.tls_size, fs ? fs->info.tls_size : 0, state->info.tls.size);
   if (unlikely(cmdbuf->state.gfx.poly.last)) {
      const struct panvk_shader *gs = cmdbuf->state.gfx.gs.shader;
      const struct panvk_shader_variant *stages[] = {
         panvk_shader_sw_variant(cmdbuf->state.gfx.vs.shader),
         panvk_shader_only_variant(cmdbuf->state.gfx.tess.tcs),
         panvk_shader_sw_variant(cmdbuf->state.gfx.tess.tes),
         gs ? &gs->variants[PANVK_GS_VARIANT_MAIN] : NULL,
      };

      for (uint32_t i = 0; i < ARRAY_SIZE(stages); i++) {
         if (stages[i])
            state->info.tls.size = MAX2(state->info.tls.size, stages[i]->info.tls_size);
      }
   }
   return VK_SUCCESS;
}

static enum mali_index_type
index_size_to_index_type(uint32_t size)
{
   switch (size) {
   case 0:
      return MALI_INDEX_TYPE_NONE;
   case 1:
      return MALI_INDEX_TYPE_UINT8;
   case 2:
      return MALI_INDEX_TYPE_UINT16;
   case 4:
      return MALI_INDEX_TYPE_UINT32;
   default:
      assert(!"Invalid index size");
      return MALI_INDEX_TYPE_NONE;
   }
}

static VkResult
build_blend(struct panvk_cmd_buffer *cmdbuf,
            const struct panvk_shader_variant *fs, uint64_t *bds_gpu)
{
   uint32_t bd_count = cmdbuf->state.gfx.render.fb.layout.rt_count;
   struct pan_ptr ptr = panvk_cmd_alloc_desc_array(cmdbuf, bd_count, BLEND);
   struct mali_blend_packed *bds = ptr.cpu;

   if (bd_count && !ptr.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   if (fs) {
      VkResult result = panvk_per_arch(blend_emit_descs)(cmdbuf, bds);
      if (result != VK_SUCCESS)
         return result;
   } else {
      for (unsigned i = 0; i < bd_count; i++) {
         pan_pack(&bds[i], BLEND, cfg) {
            cfg.enable = false;
            cfg.internal.mode = MALI_BLEND_MODE_OFF;
         }
      }
   }

   *bds_gpu = ptr.gpu;

   return VK_SUCCESS;
}

static VkResult
prepare_blend(struct panvk_cmd_buffer *cmdbuf)
{
   bool dirty = dyn_gfx_state_dirty(cmdbuf, MS_ALPHA_TO_ONE_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, CB_LOGIC_OP_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, CB_LOGIC_OP) ||
                dyn_gfx_state_dirty(cmdbuf, CB_ATTACHMENT_COUNT) ||
                dyn_gfx_state_dirty(cmdbuf, CB_COLOR_WRITE_ENABLES) ||
                dyn_gfx_state_dirty(cmdbuf, CB_BLEND_ENABLES) ||
                dyn_gfx_state_dirty(cmdbuf, CB_BLEND_EQUATIONS) ||
                dyn_gfx_state_dirty(cmdbuf, CB_WRITE_MASKS) ||
                dyn_gfx_state_dirty(cmdbuf, CB_BLEND_CONSTANTS) ||
                dyn_gfx_state_dirty(cmdbuf, COLOR_ATTACHMENT_MAP) ||
                fs_user_dirty(cmdbuf) || gfx_state_dirty(cmdbuf, RENDER_STATE);

   if (!dirty)
      return VK_SUCCESS;

   uint64_t bds_gpu;
   uint32_t bd_count = cmdbuf->state.gfx.render.fb.layout.rt_count;
   const struct panvk_shader_variant *fs =
      panvk_shader_only_variant(get_fs(cmdbuf));
   VkResult result = build_blend(cmdbuf, fs, &bds_gpu);
   if (result != VK_SUCCESS)
      return result;

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   cs_update_vt_ctx(b)
      cs_move64_to(b, cs_sr_reg64(b, IDVS, BLEND_DESC), bds_gpu | bd_count);

   return VK_SUCCESS;
}

#if PAN_ARCH >= 12
static void
prepare_vp(struct panvk_cmd_buffer *cmdbuf)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   const VkViewport *viewport =
      &cmdbuf->vk.dynamic_graphics_state.vp.viewports[0];
   const VkRect2D *scissor = &cmdbuf->vk.dynamic_graphics_state.vp.scissors[0];

   /* XXX: Switch scissor_array_enable to true and use array based variant
    * for future proofness */

   if (dyn_gfx_state_dirty(cmdbuf, VP_SCISSORS)) {
      struct mali_scissor_packed scissor_box;
      pan_pack(&scissor_box, SCISSOR, cfg) {
         assert(scissor->offset.x >= 0 && scissor->offset.y >= 0);

         int minx = scissor->offset.x;
         int miny = scissor->offset.y;
         int maxx = scissor->offset.x + scissor->extent.width;
         int maxy = scissor->offset.y + scissor->extent.height;

         /* Make sure we don't end up with a max < min when width/height is 0 */
         maxx = maxx > minx ? maxx - 1 : maxx;
         maxy = maxy > miny ? maxy - 1 : maxy;

         const int64_t reach = panvk_g2_live(PANVK_G2_LIVE_SCISSOR, INT32_MAX);
         maxx = MIN2(maxx, minx + reach);
         maxy = MIN2(maxy, miny + reach);

         /* Clamp scissor to valid range */
         cfg.scissor_minimum_x = CLAMP(minx, 0, UINT16_MAX);
         cfg.scissor_minimum_y = CLAMP(miny, 0, UINT16_MAX);
         cfg.scissor_maximum_x = CLAMP(maxx, 0, UINT16_MAX);
         cfg.scissor_maximum_y = CLAMP(maxy, 0, UINT16_MAX);
      }

      struct mali_scissor_packed *scissor_box_ptr = &scissor_box;
      cs_move64_to(b, cs_sr_reg64(b, IDVS, SCISSOR_BOX),
                   *((uint64_t *)scissor_box_ptr));
   }

   if (dyn_gfx_state_dirty(cmdbuf, VP_VIEWPORTS) ||
       dyn_gfx_state_dirty(cmdbuf, VP_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE) ||
       dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLIP_ENABLE) ||
       dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLAMP_ENABLE) ||
       dyn_gfx_state_dirty(cmdbuf, VP_DEPTH_CLAMP_RANGE)) {
      struct mali_viewport_packed mali_viewport;
      pan_pack(&mali_viewport, VIEWPORT, cfg) {
         /* The spec says "width must be greater than 0.0" */
         assert(viewport->width >= 0);
         int minx = (int)viewport->x;
         int maxx = (int)(viewport->x + viewport->width);

         /* Viewport height can be negative */
         int miny =
            MIN2((int)viewport->y, (int)(viewport->y + viewport->height));
         int maxy =
            MAX2((int)viewport->y, (int)(viewport->y + viewport->height));

         /* Make sure we don't end up with a max < min when width/height is 0 */
         maxx = maxx > minx ? maxx - 1 : maxx;
         maxy = maxy > miny ? maxy - 1 : maxy;

         /* Clamp viewport to valid range */
         cfg.min_x = CLAMP(minx, 0, UINT16_MAX);
         cfg.min_y = CLAMP(miny, 0, UINT16_MAX);
         cfg.max_x = CLAMP(maxx, 0, UINT16_MAX);
         cfg.max_y = CLAMP(maxy, 0, UINT16_MAX);

         float z_min, z_max;
         panvk_depth_range(&cmdbuf->state.gfx,
                           &cmdbuf->vk.dynamic_graphics_state.vp,
                           &z_min, &z_max);
         cfg.min_depth = z_min;
         cfg.max_depth = z_max;
      }

      uint64_t *mali_viewport_ptr = (uint64_t *)&mali_viewport;
      cs_move64_to(b, cs_sr_reg64(b, IDVS, VIEWPORT_HIGH),
                   mali_viewport_ptr[0]);
      cs_move64_to(b, cs_sr_reg64(b, IDVS, VIEWPORT_LOW),
                   mali_viewport_ptr[1]);
   }
}
#else
static void
prepare_vp(struct panvk_cmd_buffer *cmdbuf)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   const VkViewport *viewport =
      &cmdbuf->vk.dynamic_graphics_state.vp.viewports[0];
   const VkRect2D *scissor = &cmdbuf->vk.dynamic_graphics_state.vp.scissors[0];

   if (dyn_gfx_state_dirty(cmdbuf, VP_VIEWPORTS) ||
       dyn_gfx_state_dirty(cmdbuf, VP_SCISSORS)) {
      struct mali_scissor_packed scissor_box;
      pan_pack(&scissor_box, SCISSOR, cfg) {

         /* The spec says "width must be greater than 0.0" */
         assert(viewport->width >= 0);
         int minx = (int)viewport->x;
         int maxx = (int)(viewport->x + viewport->width);

         /* Viewport height can be negative */
         int miny =
            MIN2((int)viewport->y, (int)(viewport->y + viewport->height));
         int maxy =
            MAX2((int)viewport->y, (int)(viewport->y + viewport->height));

         assert(scissor->offset.x >= 0 && scissor->offset.y >= 0);
         minx = MAX2(scissor->offset.x, minx);
         miny = MAX2(scissor->offset.y, miny);
         maxx = MIN2(scissor->offset.x + scissor->extent.width, maxx);
         maxy = MIN2(scissor->offset.y + scissor->extent.height, maxy);

         /* Make sure we don't end up with a max < min when width/height is 0 */
         maxx = maxx > minx ? maxx - 1 : maxx;
         maxy = maxy > miny ? maxy - 1 : maxy;

         /* Clamp viewport scissor to valid range */
         cfg.scissor_minimum_x = CLAMP(minx, 0, UINT16_MAX);
         cfg.scissor_minimum_y = CLAMP(miny, 0, UINT16_MAX);
         cfg.scissor_maximum_x = CLAMP(maxx, 0, UINT16_MAX);
         cfg.scissor_maximum_y = CLAMP(maxy, 0, UINT16_MAX);
      }

      struct mali_scissor_packed *scissor_box_ptr = &scissor_box;
      cs_move64_to(b, cs_sr_reg64(b, IDVS, SCISSOR_BOX),
                   *((uint64_t *)scissor_box_ptr));
   }

   if (dyn_gfx_state_dirty(cmdbuf, VP_VIEWPORTS) ||
       dyn_gfx_state_dirty(cmdbuf, VP_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE) ||
       dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLIP_ENABLE) ||
       dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLAMP_ENABLE) ||
       dyn_gfx_state_dirty(cmdbuf, VP_DEPTH_CLAMP_RANGE)) {
      float z_min, z_max;
      panvk_depth_range(&cmdbuf->state.gfx,
                        &cmdbuf->vk.dynamic_graphics_state.vp, &z_min, &z_max);
      cs_move32_to(b, cs_sr_reg32(b, IDVS, LOW_DEPTH_CLAMP), fui(z_min));
      cs_move32_to(b, cs_sr_reg32(b, IDVS, HIGH_DEPTH_CLAMP), fui(z_max));
   }
}
#endif

static void
prepare_tiler_primitive_size(struct panvk_cmd_buffer *cmdbuf,
                             const struct panvk_draw_info *draw)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   float primitive_size;

   if (!dyn_gfx_state_dirty(cmdbuf, RS_LINE_WIDTH) &&
       !gfx_state_dirty(cmdbuf, VS) &&
       !gfx_state_dirty(cmdbuf, IDVS))
      return;

   switch (u_reduced_prim(cmdbuf->state.gfx.idvs.prim)) {
   /* From the Vulkan spec 1.3.293:
    *
    *    "If maintenance5 is enabled and a value is not written to a variable
    *    decorated with PointSize, a value of 1.0 is used as the size of
    *    points."
    *
    * If no point size is written, ensure that the size is always 1.0f.
    * On v13+, the point size default to 1.0f.
    */
#if PAN_ARCH < 13
   case MESA_PRIM_POINTS: {
      const struct panvk_shader_variant *vs = get_hw_vs(cmdbuf);

      if (vs->info.vs.writes_point_size)
         return;

      primitive_size = 1.0f;
      break;
   }
#endif
   case MESA_PRIM_LINES:
      primitive_size = cmdbuf->vk.dynamic_graphics_state.rs.line.width;
      break;
   default:
      return;
   }

#if PAN_ARCH >= 13
   cs_move32_to(b, cs_sr_reg32(b, IDVS, LINE_WIDTH),
                fui(primitive_size));
#else
   cs_move32_to(b, cs_sr_reg32(b, IDVS, PRIMITIVE_SIZE),
                fui(primitive_size));
#endif
}

static uint32_t
calc_enabled_layer_count(struct panvk_cmd_buffer *cmdbuf)
{
   return cmdbuf->state.gfx.render.view_mask ?
      util_bitcount(cmdbuf->state.gfx.render.view_mask) :
      cmdbuf->state.gfx.render.layer_count;
}

static uint32_t
calc_fbd_size(struct panvk_cmd_buffer *cmdbuf)
{
   const bool has_zs_ext = render_needs_zs_crc_ext(cmdbuf);
   return get_fbd_size(has_zs_ext, cmdbuf->state.gfx.render.fb.layout.rt_count);
}

static uint32_t
calc_render_descs_size(struct panvk_cmd_buffer *cmdbuf)
{
   uint32_t fbd_count = calc_enabled_layer_count(cmdbuf);
   uint32_t td_count = DIV_ROUND_UP(cmdbuf->state.gfx.render.layer_count,
                                    MAX_LAYERS_PER_TILER_DESC);

   /* v14+ supports a maximum of one tiler descriptor.
    * This should be enough since the driver reports maxFramebufferLayers
    * and maxMultiviewViewCount lower or equal to MAX_LAYERS_PER_TILER_DESC. */
   assert(PAN_ARCH < 14 || td_count <= 1);
   static_assert(
      PAN_ARCH < 14 || MAX_FRAMEBUFFER_LAYERS <= MAX_LAYERS_PER_TILER_DESC,
      "MAX_FRAMEBUFFER_LAYERS must be <= max amount of layers a Tiler descriptor can index");
   assert(pan_max_multiview_view_count(PAN_ARCH) <= MAX_LAYERS_PER_TILER_DESC);

   return (calc_fbd_size(cmdbuf) * fbd_count) +
          (td_count * pan_size(TILER_CONTEXT));
}

static void
cs_render_desc_ringbuf_reserve(struct cs_builder *b, uint32_t size)
{
   /* Make sure we don't allocate more than the ringbuf size. */
   assert(size <= RENDER_DESC_RINGBUF_SIZE);

   /* Make sure the allocation is 64-byte aligned. */
   assert(util_is_aligned(size, 64));

   struct cs_index ringbuf_sync = cs_scratch_reg64(b, 0);
   struct cs_index sz_reg = cs_scratch_reg32(b, 2);

   cs_load64_to(
      b, ringbuf_sync, cs_subqueue_ctx_reg(b),
      offsetof(struct panvk_cs_subqueue_context, render.desc_ringbuf.syncobj));

   /* Wait for the other end to release memory. */
   cs_move32_to(b, sz_reg, size - 1);
   cs_sync32_wait(b, false, MALI_CS_CONDITION_GREATER, sz_reg, ringbuf_sync);

   /* Decrement the syncobj to reflect the fact we're reserving memory. */
   cs_move32_to(b, sz_reg, -size);
   cs_sync32_add(b, false, MALI_CS_SYNC_SCOPE_CSG, sz_reg, ringbuf_sync,
                 cs_now());
}

static void
cs_render_desc_ringbuf_move_ptr(struct cs_builder *b, uint32_t size,
                                bool wrap_around)
{
   struct cs_index scratch_reg = cs_scratch_reg32(b, 0);
   struct cs_index ptr_lo = cs_scratch_reg32(b, 2);
   struct cs_index pos = cs_scratch_reg32(b, 4);

   cs_load_to(
      b, cs_scratch_reg_tuple(b, 2, 3), cs_subqueue_ctx_reg(b),
      BITFIELD_MASK(3),
      offsetof(struct panvk_cs_subqueue_context, render.desc_ringbuf.ptr));

   /* Update the relative position and absolute address. */
   cs_add_imm32(b, ptr_lo, ptr_lo, size);
   cs_add_imm32(b, pos, pos, size);

   /* Wrap-around. */
   if (likely(wrap_around)) {
      cs_add_imm32(b, scratch_reg, pos, -RENDER_DESC_RINGBUF_SIZE);

      cs_if(b, MALI_CS_CONDITION_GEQUAL, scratch_reg) {
         cs_add_imm32(b, ptr_lo, ptr_lo, -RENDER_DESC_RINGBUF_SIZE);
         cs_add_imm32(b, pos, pos, -RENDER_DESC_RINGBUF_SIZE);
      }
   }

   cs_store(
      b, cs_scratch_reg_tuple(b, 2, 3), cs_subqueue_ctx_reg(b),
      BITFIELD_MASK(3),
      offsetof(struct panvk_cs_subqueue_context, render.desc_ringbuf.ptr));
   cs_flush_stores(b);
}

static bool get_first_provoking_vertex(struct panvk_cmd_buffer *cmdbuf);

/* Write layer count information to the subqueue ctx so that it can be read by
 * secondary cmdbufs */
static void
prepare_layer_count_inherited_ctx(struct panvk_cmd_buffer *cmdbuf)
{
   /* If multiview is enabled, then the view mask is included in
    * VkCommandBufferInheritanceRenderingInfo, so the layer count will be
    * known at record-time in the secondary cmdbuf */
   if (cmdbuf->state.gfx.render.view_mask)
      return;

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   uint32_t layer_count = cmdbuf->state.gfx.render.layer_count;

#if PAN_ARCH >= 14
   struct cs_index layer_count_reg = cs_scratch_reg32(b, 0);
   cs_move32_to(b, layer_count_reg, layer_count);
   cs_store32(b, layer_count_reg, cs_subqueue_ctx_reg(b),
              offsetof(struct panvk_cs_subqueue_context, render.layer_count));
#else
   uint32_t td_count = DIV_ROUND_UP(layer_count, MAX_LAYERS_PER_TILER_DESC);
   uint32_t last_td_layers =
      layer_count - (td_count - 1) * MAX_LAYERS_PER_TILER_DESC;
   uint32_t last_td_view_mask = BITFIELD_RANGE(0, last_td_layers);

   /* For RUN_FULLSCREEN, HW expects 0 for all flags. Only scissor_array_enable
    * and the layer selection fields can be set to other values. */
   struct mali_primitive_flags_packed last_td_tiler_flags = {0};
   pan_pack(&last_td_tiler_flags, PRIMITIVE_FLAGS, cfg) {
      /* These default to non-zero */
      cfg.low_depth_cull = false;
      cfg.high_depth_cull = false;
      cfg.view_mask = last_td_view_mask;
   }

   /* The two fields are adjacent, so we can issue a single * write */
   STATIC_ASSERT(
      offsetof(struct panvk_cs_subqueue_context, render.last_td_fullscreen_tiler_flags) ==
      offsetof(struct panvk_cs_subqueue_context, render.td_count) + 4);

   struct cs_index values = cs_scratch_reg64(b, 0);
   struct cs_index td_count_reg = cs_extract32(b, values, 0);
   struct cs_index last_td_tiler_flags_reg = cs_extract32(b, values, 1);

   cs_move32_to(b, td_count_reg, td_count);
   cs_move32_to(b, last_td_tiler_flags_reg, last_td_tiler_flags.opaque[0]);

   cs_store64(b, values, cs_subqueue_ctx_reg(b),
              offsetof(struct panvk_cs_subqueue_context, render.td_count));
#endif
}

static VkResult
get_tiler_desc(struct panvk_cmd_buffer *cmdbuf)
{
   assert(cmdbuf->state.gfx.render.invalidate_inherited_ctx ||
          !inherits_render_ctx(cmdbuf));

   if (cmdbuf->state.gfx.render.tiler)
      return VK_SUCCESS;

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(cmdbuf->vk.base.device->physical);
   const bool tracing_enabled = PANVK_DEBUG(TRACE);
   struct pan_tiler_features tiler_features =
      pan_query_tiler_features(&phys_dev->kmod.dev->props);
   bool simul_use =
      cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
   struct pan_ptr tiler_desc = {0};
   struct mali_tiler_context_packed tiler_tmpl;
   uint32_t td_count = DIV_ROUND_UP(cmdbuf->state.gfx.render.layer_count,
                                    MAX_LAYERS_PER_TILER_DESC);

   if (!simul_use) {
      tiler_desc = panvk_cmd_alloc_desc_array(cmdbuf, td_count, TILER_CONTEXT);
      if (!tiler_desc.gpu)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   const struct pan_fb_layout *fb = &cmdbuf->state.gfx.render.fb.layout;

   /* At this point, we should know sample count and the tile size should have
    * been calculated */
   assert(fb->sample_count > 0 && fb->tile_size_px > 0);

   pan_pack(&tiler_tmpl, TILER_CONTEXT, cfg) {
      ASSERTED unsigned max_levels = tiler_features.max_levels;
      assert(max_levels >= 2);

      /* The tiler chunk start with a header of 64 bytes */
      cfg.hierarchy_mask = panvk_select_tiler_hierarchy_mask(
         phys_dev, &cmdbuf->state.gfx, phys_dev->csf.tiler.chunk_size - 64);
#if PAN_ARCH >= 12
      /* PANVK_G2_HIER_MASK (debug.mesa.panvk.g2.hier.mask, default 0): when the generic
       * choice is 0 (the hardware picks the levels), write this mask instead. The vendor
       * driver writes 0xAC (172) for TOTK's passes; 0 is said to mean 0xAC on v12, which is
       * not verified on v15. */
      if (cfg.hierarchy_mask == 0 && debug_get_option_g2_hier_mask())
         cfg.hierarchy_mask = debug_get_option_g2_hier_mask();
#endif
      cfg.fb_width = fb->width_px;
      cfg.fb_height = fb->height_px;

#if PAN_ARCH >= 12
      cfg.effective_tile_size = fb->tile_size_px;
#endif

      cfg.sample_pattern = pan_sample_pattern(fb->sample_count);

      cfg.first_provoking_vertex = get_first_provoking_vertex(cmdbuf);

      /* This will be overloaded. */
      cfg.layer_count = 1;

#if PAN_ARCH < 14
      cfg.layer_offset = 0;
#endif
   }

   /* When simul_use=true, the tiler descriptors are allocated from the
    * descriptor ringbuf. We set state.gfx.render.tiler to a non-NULL
    * value to satisfy the is_tiler_desc_allocated() tests, but we want
    * it to point to a faulty address so that we can easily detect if it's
    * used in the command stream/framebuffer descriptors. */
   cmdbuf->state.gfx.render.tiler =
      simul_use ? 0xdeadbeefdeadbeefull : tiler_desc.gpu;

   struct cs_index tiler_ctx_addr = cs_sr_reg64(b, IDVS, TILER_CTX);

   if (simul_use) {
      uint32_t descs_sz = calc_render_descs_size(cmdbuf);

      cs_render_desc_ringbuf_reserve(b, descs_sz);

      /* Reserve ringbuf mem. */
      cs_update_vt_ctx(b) {
         cs_load64_to(b, tiler_ctx_addr, cs_subqueue_ctx_reg(b),
                      offsetof(struct panvk_cs_subqueue_context,
                               render.desc_ringbuf.ptr));
      }

      cs_render_desc_ringbuf_move_ptr(b, descs_sz, !tracing_enabled);
   } else {
      cs_update_vt_ctx(b) {
         cs_move64_to(b, tiler_ctx_addr, tiler_desc.gpu);
      }
   }

   /* Reset the polygon list. */
   cs_move64_to(b, cs_scratch_reg64(b, 0), 0);

   /* Lay out words 2, 3 and 5, so they can be stored along the other updates.
    * Word 4 contains layer information and will be updated in the loop. */
   cs_move64_to(b, cs_scratch_reg64(b, 2),
                tiler_tmpl.opaque[2] | (uint64_t)tiler_tmpl.opaque[3] << 32);
   cs_move32_to(b, cs_scratch_reg32(b, 5), tiler_tmpl.opaque[5]);

   /* Load the tiler_heap and geom_buf from the context. */
   cs_load_to(b, cs_scratch_reg_tuple(b, 6, 4), cs_subqueue_ctx_reg(b),
              BITFIELD_MASK(4),
              offsetof(struct panvk_cs_subqueue_context, render.tiler_heap));

   /* If we don't know what provoking vertex mode the application wants yet,
    * leave space to patch it later */
   if (cmdbuf->state.gfx.render.first_provoking_vertex == U_TRISTATE_UNSET) {
      cs_maybe(b, &cmdbuf->state.gfx.render.maybe_set_tds_provoking_vertex)
         /* provoking_vertex flag is bit 18 of word 2 */
         cs_add_imm32(b, cs_scratch_reg32(b, 2), cs_scratch_reg32(b, 2),
                      -(1 << 18));
   }

   /* Fill extra fields with zeroes so we can reset the completed
    * top/bottom and private states. */
   cs_move64_to(b, cs_scratch_reg64(b, 10), 0);
   cs_move64_to(b, cs_scratch_reg64(b, 12), 0);
   cs_move64_to(b, cs_scratch_reg64(b, 14), 0);

   /* Take care of the tiler desc with layer_offset=0 outside of the loop. */
   cs_move32_to(b, cs_scratch_reg32(b, 4),
                MIN2(cmdbuf->state.gfx.render.layer_count - 1,
                     MAX_LAYERS_PER_TILER_DESC - 1));

   /* Replace words 0:13 and 24:31. */
   cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
            BITFIELD_MASK(16), 0);
   cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
            BITFIELD_RANGE(0, 2) | BITFIELD_RANGE(10, 6), 64);
   cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
            BITFIELD_RANGE(0, 2) | BITFIELD_RANGE(10, 6), 96);

   uint32_t remaining_layers =
      td_count > 1
         ? cmdbuf->state.gfx.render.layer_count % MAX_LAYERS_PER_TILER_DESC
         : 0;
   uint32_t full_td_count =
      cmdbuf->state.gfx.render.layer_count / MAX_LAYERS_PER_TILER_DESC;

   if (remaining_layers) {
      int32_t layer_offset =
         -(cmdbuf->state.gfx.render.layer_count - remaining_layers) &
         BITFIELD_MASK(9);

      /* If the last tiler descriptor is not full, we emit it outside of the
       * loop to pass the right layer count. All this would be a lot simpler
       * if we had OR/AND instructions, but here we are. */
      cs_update_vt_ctx(b)
         cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                      pan_size(TILER_CONTEXT) * full_td_count);
      cs_move32_to(b, cs_scratch_reg32(b, 4),
                   (layer_offset << 8) | (remaining_layers - 1));
      cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
               BITFIELD_MASK(16), 0);
      cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
               BITFIELD_RANGE(0, 2) | BITFIELD_RANGE(10, 6), 64);
      cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
               BITFIELD_RANGE(0, 2) | BITFIELD_RANGE(10, 6), 96);

      cs_update_vt_ctx(b)
         cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                      -pan_size(TILER_CONTEXT));
   } else if (full_td_count > 1) {
      cs_update_vt_ctx(b)
         cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                      pan_size(TILER_CONTEXT) * (full_td_count - 1));
   }

   if (full_td_count > 1) {
      struct cs_index counter_reg = cs_scratch_reg32(b, 17);
      uint32_t layer_offset =
         (-MAX_LAYERS_PER_TILER_DESC * (full_td_count - 1)) & BITFIELD_MASK(9);

      cs_move32_to(b, counter_reg, full_td_count - 1);
      cs_move32_to(b, cs_scratch_reg32(b, 4),
                   (layer_offset << 8) | (MAX_LAYERS_PER_TILER_DESC - 1));

      /* We iterate the remaining full tiler descriptors in reverse order, so we
       * can start from the smallest layer offset, and increment it by
       * MAX_LAYERS_PER_TILER_DESC << 8 at each iteration. Again, the split is
       * mostly due to the lack of AND instructions, and the fact layer_offset
       * is a 9-bit signed integer inside a 32-bit word, which ADD32 can't deal
       * with unless the number we add is positive.
       */
      cs_while(b, MALI_CS_CONDITION_GREATER, counter_reg) {
         /* Replace words 0:13 and 24:31. */
         cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
                  BITFIELD_MASK(16), 0);
         cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
                  BITFIELD_RANGE(0, 2) | BITFIELD_RANGE(10, 6), 64);
         cs_store(b, cs_scratch_reg_tuple(b, 0, 16), tiler_ctx_addr,
                  BITFIELD_RANGE(0, 2) | BITFIELD_RANGE(10, 6), 96);

         cs_add_imm32(b, cs_scratch_reg32(b, 4), cs_scratch_reg32(b, 4),
                      MAX_LAYERS_PER_TILER_DESC << 8);

         cs_add_imm32(b, counter_reg, counter_reg, -1);
         cs_update_vt_ctx(b)
            cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                         -pan_size(TILER_CONTEXT));
      }
   }

   prepare_layer_count_inherited_ctx(cmdbuf);

   /* Flush all stores to tiler_ctx_addr. */
   cs_flush_stores(b);

   cs_next_iter_sb(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER,
                   cs_scratch_reg_tuple(b, 0, 2));

   cs_vt_start(b, cs_now());
#if PAN_ARCH == 15
   g2_pprof_stamp(cmdbuf, b, PPROF_VT_BEGIN, cs_now());
#endif
   return VK_SUCCESS;
}

static struct pan_tiler_context
get_tiler_context(struct panvk_cmd_buffer *cmdbuf, uint32_t layer)
{
   struct pan_tiler_context tiler_ctx = {
      .valhall.layer_offset = layer - (layer % MAX_LAYERS_PER_TILER_DESC),
   };

   if (!(cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) &&
       (cmdbuf->state.gfx.render.tiler != 0)) {
      uint32_t td_idx = layer / MAX_LAYERS_PER_TILER_DESC;

      tiler_ctx.valhall.desc =
         cmdbuf->state.gfx.render.tiler + (td_idx * pan_size(TILER_CONTEXT));
   }

   return tiler_ctx;
}

#if PAN_ARCH >= 14
static void
init_layer_fragment_state(const struct pan_fb_desc_info *info,
                          const struct pan_ptr fbd, const bool has_zs_crc_ext)
{
   const struct pan_fb_layout *fb = info->fb;
   const struct pan_fb_load *load = info->load;
   const struct pan_fb_store *store = info->store;
   const struct pan_fb_clean_tile ct = GENX(pan_fb_get_clean_tile)(info);

   struct panvk_fb_layer_state fbd_data = {0};
   fbd_data.tiler = info->tiler_ctx->valhall.desc;

   /* layer_index in flags0 is used to select the right primitive list in
    * the tiler context, and frame_arg is the value that's passed to the
    * fragment shader through r62-r63, which we use to pass gl_Layer. Since
    * the layer_idx only takes 8-bits, we might use the extra 56-bits we
    * have in frame_argument to pass other information to the fragment
    * shader at some point.
    */
   fbd_data.frame_argument = info->layer;

   /* Layer offset is unused on v14+. */
   assert(info->tiler_ctx->valhall.layer_offset == 0);

   struct pan_fb_crc_rt_info crc_info;
   const bool has_crc = GENX(pan_fb_get_crc_rt_info)(info, &crc_info);
   /* Not when others can write its memory (panvk_g2_alias_add()). */
   bool crc_read = false;
   if (has_crc) {
      const struct pan_image *img =
         pan_image_view_get_color_plane(store->rts[crc_info.rt].iview).image;
      const bool narrow_clear =
         PAN_ARCH == 15 && drm_is_afbc(img->props.modifier) && load &&
         pan_target_has_clear(&load->rts[crc_info.rt]) &&
         (((fb->width_px - 1) & 15) < 4 || ((fb->height_px - 1) & 15) < 4);
      crc_read = !narrow_clear && !p_atomic_read(&img->props.crc_shared);
   }
   pan_pack(&fbd_data.flags0, FRAGMENT_FLAGS_0, cfg) {
      const bool force_clean_tile =
         ct.rts || ct.zs || ct.s || (has_crc && !g2_crc_intersect());
      cfg.pre_frame_0 = pan_fix_frame_shader_mode(info->frame_shaders.modes[0],
                                                  force_clean_tile);
      cfg.pre_frame_1 = pan_fix_frame_shader_mode(info->frame_shaders.modes[1],
                                                  force_clean_tile);
      cfg.post_frame = info->frame_shaders.modes[2];

      /* Enabling prepass without pipelineing is generally not good for
       * performance, so disable HSR in that case.
       */
      cfg.hsr_prepass_enable =
         info->allow_hsr_prepass && g2_can_pipeline_zs(fb);
      cfg.hsr_prepass_interleaving_enable = g2_can_pipeline_zs(fb);
      cfg.hsr_prepass_filter_enable = true;
      cfg.hsr_hierarchical_optimizations_enable = true;

      cfg.internal_layer_index = info->layer;
   }

   pan_pack(&fbd_data.flags2, FRAGMENT_FLAGS_2, cfg) {
      if (fb->s_format != PIPE_FORMAT_NONE) {
         cfg.s_clear =
            load && pan_target_has_clear(&load->s) ? load->s.clear.stencil : 0;
         cfg.s_write_enable = store && store->s.store;
      }

      if (fb->z_format != PIPE_FORMAT_NONE) {
         cfg.z_internal_format = pan_get_z_internal_format(fb->z_format);
         cfg.z_write_enable = store && store->zs.store;
      } else {
         cfg.z_internal_format = MALI_Z_INTERNAL_FORMAT_D24;
         assert(!store || !store->zs.store);
      }

      if (has_crc) {
         cfg.crc_read_enable = crc_read;
         cfg.crc_write_enable = true;
         cfg.empty_tile_write_enable = true;
         cfg.empty_tile_read_enable = crc_read && fb->rt_count == 1;
      }
   }
   /* PANVK_G2_FLAGS0_XOR: hex mask XORed into FRAGMENT_FLAGS_0, to compare
    * with the vendor driver. Default 0. */
   fbd_data.flags0.opaque[0] ^= g2_flags0_xor();
   if (g2_log_rt())
      mesa_logi("panvk-rt: flags0 %08x flags2 %08x", fbd_data.flags0.opaque[0],
                fbd_data.flags2.opaque[0]);

   fbd_data.z_clear =
      util_bitpack_float(fb->z_format != PIPE_FORMAT_NONE && load && load &&
                               pan_target_has_clear(&load->z)
                            ? load->z.clear.depth
                            : 0);

   fbd_data.dcd_pointer = info->frame_shaders.dcd_pointer;

   /* Set the DBD and RTD pointers. Both must be 64-bytes aligned. */
   {
      uint64_t out_gpu_addr =
         fbd.gpu + ALIGN_POT(sizeof(struct panvk_fb_layer_state), 64);

      if (has_zs_crc_ext) {
         fbd_data.dbd_pointer = out_gpu_addr;
         assert(fbd_data.dbd_pointer % 64 == 0);
         out_gpu_addr += pan_size(ZS_CRC_EXTENSION);
      }

      fbd_data.rtd_pointer = out_gpu_addr;
      assert(fbd_data.rtd_pointer % 64 == 0);
   }

#if PAN_ARCH == 15
   const unsigned fbd_write = debug_get_option_g2_fbd_write_opt();
   if (fbd_write) {
      /* Write Enable is bit 0, Dithering Enable bit 15 and Clean Tile Write Enable bit 31 of
       * the second word in every render target layout. */
      uint32_t *rtd = (uint32_t *)((uint8_t *)fbd.cpu +
                                   ALIGN_POT(sizeof(struct panvk_fb_layer_state), 64) +
                                   (has_zs_crc_ext ? pan_size(ZS_CRC_EXTENSION) : 0));
      uint32_t write = 0, clean = 0;

      for (unsigned rt = 0; rt < fb->rt_count; rt++, rtd += pan_size(RENDER_TARGET) / 4) {
         if ((fbd_write & 1) && (rtd[1] & 1)) {
            write |= BITFIELD_BIT(rt);
            rtd[1] &= ~1u;
         }
         if ((fbd_write & 2) && (rtd[1] & BITFIELD_BIT(31))) {
            clean |= BITFIELD_BIT(rt);
            rtd[1] &= ~BITFIELD_BIT(31);
         }
         if (fbd_write & 4)
            rtd[1] &= ~BITFIELD_BIT(15);
      }

      pan_unpack(&fbd_data.flags0, FRAGMENT_FLAGS_0, f0);
      f0.color_write_enable |= write;
      pan_pack(&fbd_data.flags0, FRAGMENT_FLAGS_0, cfg) {
         cfg = f0;
      }

      pan_unpack(&fbd_data.flags2, FRAGMENT_FLAGS_2, f2);
      f2.color_clean_tile_write_enable |= clean;
      if (fbd_write & 2) {
         f2.z_clean_tile_write_enable = ct.zs;
         f2.s_clean_tile_write_enable = ct.s;
      }
      pan_pack(&fbd_data.flags2, FRAGMENT_FLAGS_2, cfg) {
         cfg = f2;
      }
   }
#endif

   memcpy(fbd.cpu, &fbd_data, sizeof(fbd_data));
}
#endif /* PAN_ARCH >= 14 */

#if PAN_ARCH == 10
static void
patch_crc_valid(struct cs_builder *b, const struct pan_fb_crc_rt_info *crc_info,
                uint32_t crc_fbd_flags, uint32_t crc_rtd_flags,
                struct cs_index fbd_ptr_reg, uint64_t fb_size,
                uint32_t fbd_stride, uint32_t enabled_layer_count)
{
   if (crc_info->rt == -1 || !crc_info->header_addr)
      return;

   /* Patch FBD with CRC state immediately before use. Invalid state uses
    * write-only initialization; valid state enables TE. */
   struct cs_index header_addr_reg = cs_scratch_reg64(b, 2);
   struct cs_index fbd_flags = cs_scratch_reg32(b, 4);
   struct cs_index rtd_flags = cs_scratch_reg32(b, 5);
   struct cs_index valid = cs_scratch_reg32(b, 6);

   const int flags_offset = 12 * sizeof(uint32_t);
   const int crc_rt_flags_offset = fb_size + pan_size(ZS_CRC_EXTENSION) +
                                   crc_info->rt * pan_size(RENDER_TARGET) +
                                   sizeof(uint32_t);

   const uint32_t valid_fbd_flags = crc_fbd_flags;
   const uint32_t invalid_fbd_flags = (valid_fbd_flags & BITFIELD_MASK(28)) |
                                      BITFIELD_BIT(29) | /* ETE write */
                                      BITFIELD_BIT(31);  /* CRC write */

   const uint32_t valid_rtd_flags = crc_rtd_flags;
   const uint32_t invalid_rtd_flags =
      valid_rtd_flags | BITFIELD_BIT(31); /* Clean-tile write */

   cs_move64_to(b, header_addr_reg, crc_info->header_addr);
   cs_load32_to(b, valid, header_addr_reg, PAN_CRC_VALID_OFFSET);

   /* Invalid: initialize CRC and ETE by setting write only. */
   cs_move32_to(b, fbd_flags, invalid_fbd_flags);
   cs_move32_to(b, rtd_flags, invalid_rtd_flags);
   /* Valid: enable both read and write. */
   cs_if(b, MALI_CS_CONDITION_NEQUAL, valid) {
      cs_move32_to(b, fbd_flags, valid_fbd_flags);
      cs_move32_to(b, rtd_flags, valid_rtd_flags);
   }

   for (uint32_t i = 0; i < enabled_layer_count; i++) {
      /* Store new CRC/ETE read/write flags to the FBD. */
      cs_store32(b, fbd_flags, fbd_ptr_reg, flags_offset);
      cs_store32(b, rtd_flags, fbd_ptr_reg, crc_rt_flags_offset);

      if (i + 1 < enabled_layer_count)
         cs_add_imm64(b, fbd_ptr_reg, fbd_ptr_reg, fbd_stride);
   }
}

static void
mark_crc_valid_after_fragment(struct cs_builder *b,
                              struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct pan_fb_crc_rt_info crc_info;
   if (!pan_fb_is_fully_covered(&cmdbuf->state.gfx.render.fb.layout) ||
       !render_get_crc_info(cmdbuf, &crc_info))
      return;

   struct cs_index state_addr_reg = cs_scratch_reg64(b, 0);
   struct cs_index valid = cs_scratch_reg32(b, 3);
   cs_move64_to(b, state_addr_reg, crc_info.header_addr);
   cs_load32_to(b, valid, state_addr_reg, PAN_CRC_VALID_OFFSET);

   cs_if(b, MALI_CS_CONDITION_EQUAL, valid) {
      cs_wait_slots(b, dev->csf.sb.all_iters_mask);

      struct cs_index counter_reg = cs_scratch_reg32(b, 4);
      cs_load32_to(b, counter_reg, cs_subqueue_ctx_reg(b),
                   TILER_OOM_CTX_FIELD_OFFSET(counter));

      cs_if(b, MALI_CS_CONDITION_EQUAL, counter_reg) {
         cs_move32_to(b, valid, 1);
         cs_store32(b, valid, state_addr_reg, PAN_CRC_VALID_OFFSET);
      }

      cs_flush_stores(b);
   }
}
#endif /* PAN_ARCH == 10 */

#if PAN_ARCH >= 11
static void
patch_crc_init(struct cs_builder *b, struct pan_fb_desc_info *fbd_info,
               struct cs_index fbd_ptr_reg, uint64_t fb_size,
               uint32_t fbd_stride, uint32_t enabled_layer_count)
{
   struct pan_fb_crc_rt_info crc_info;
   if (!GENX(pan_fb_get_crc_rt_info)(fbd_info, &crc_info))
      return;

   struct cs_index header_addr = cs_scratch_reg64(b, 2);
   struct cs_index crc_init = cs_scratch_reg32(b, 4);
   struct cs_index mask = cs_scratch_reg32(b, 5);
   struct cs_index clear_color_lo = cs_scratch_reg32(b, 6);

   const int crc_clear_color_lo_offset = fb_size + 2 * sizeof(uint32_t);

   cs_move64_to(b, header_addr, crc_info.header_addr);
   cs_load32_to(b, crc_init, header_addr, PAN_CRC_INIT_OFFSET);

   cs_move32_to(b, mask, PAN_CRC_INIT_MASK);
   cs_and32(b, crc_init, crc_init, mask);
   cs_not32(b, mask, mask);

   /* CRC reads and writes stay enabled; changing crc_init invalidates
    * previously generated CRC values.
    */
   for (uint32_t i = 0; i < enabled_layer_count; i++) {
      cs_load32_to(b, clear_color_lo, fbd_ptr_reg, crc_clear_color_lo_offset);
      cs_and32(b, clear_color_lo, clear_color_lo, mask);
      cs_or32(b, clear_color_lo, clear_color_lo, crc_init);
      cs_store32(b, clear_color_lo, fbd_ptr_reg, crc_clear_color_lo_offset);

      if (i + 1 < enabled_layer_count)
         cs_add_imm64(b, fbd_ptr_reg, fbd_ptr_reg, fbd_stride);
   }
}
#endif /* PAN_ARCH >= 11 */

static void
invalidate_unselected_crc_rts(struct cs_builder *b,
                              const struct pan_fb_desc_info *info)
{
   struct pan_fb_crc_rt_info crc_info;
   bool has_crc_rt = GENX(pan_fb_get_crc_rt_info)(info, &crc_info);

   for (uint32_t i = 0; i < info->fb->rt_count; i++) {
      const struct pan_fb_store_target *rt = &info->store->rts[i];

      if (!rt->store || !rt->crc_header_addr)
         continue;

      if (has_crc_rt && crc_info.rt == i)
         continue;

      panvk_per_arch(cmd_invalidate_crc)(b, rt->crc_header_addr);
   }
}

static VkResult
get_fb_descs(struct panvk_cmd_buffer *cmdbuf)
{
   assert(cmdbuf->state.gfx.render.invalidate_inherited_ctx ||
          !inherits_render_ctx(cmdbuf));

   if (cmdbuf->state.gfx.render.fbds.gpu ||
       !cmdbuf->state.gfx.render.layer_count)
      return VK_SUCCESS;

   uint32_t view_mask_temp = cmdbuf->state.gfx.render.view_mask;
   uint32_t enabled_layer_count = calc_enabled_layer_count(cmdbuf);
   uint32_t fbd_sz = calc_fbd_size(cmdbuf);
   uint32_t fbds_sz = enabled_layer_count * fbd_sz;

#if PAN_ARCH >= 14
   const unsigned fbds_alignment = alignof(struct panvk_fb_layer_state);
#else
   const unsigned fbds_alignment = pan_alignment(FRAMEBUFFER);
#endif
   cmdbuf->state.gfx.render.fbds =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, fbds_sz, fbds_alignment);
   if (!cmdbuf->state.gfx.render.fbds.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;

   /* At this point, we should know sample count and the tile size should have
    * been calculated */
   assert(render->fb.layout.sample_count > 0);
   assert(render->fb.layout.tile_size_px > 0);
   const uint8_t sample_count = render->fb.layout.sample_count;

   bool simul_use =
      cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;

   /* The only bit we patch in FBDs is the tiler pointer and CRC. If tiler
    * is not involved (clear job) with no CRC, or if the update can happen in
    * place (not simultaneous use of the command buffer), we can avoid the copy.
    *
    * According to VUID-VkSubmitInfo2KHR-commandBuffer-06192 and
    * VUID-VkSubmitInfo2KHR-commandBuffer-06010, suspend/resume operations
    * can't cross the vkQueueSubmit2() boundary, so no need to dynamically
    * allocate descriptors in that case:
    * "
    *   If any commandBuffer member of an element of pCommandBufferInfos
    *   contains any suspended render pass instances, they must be resumed by a
    *   render pass instance later in submission order within
    *   pCommandBufferInfos.
    *
    *   If any commandBuffer member of an element of pCommandBufferInfos
    *   contains any resumed render pass instances, they must be suspended by a
    *   render pass instance earlier in submission order within
    *   pCommandBufferInfos.
    * "
    */
#if PAN_ARCH == 10
   struct pan_fb_crc_rt_info crc_info;
   const bool has_crc_patch = render_get_crc_info(cmdbuf, &crc_info);
   uint32_t crc_fbd_flags = 0;
   uint32_t crc_rtd_flags = 0;
#elif PAN_ARCH >= 11
   const bool has_crc_patch = render_needs_crc_patch(cmdbuf);
#endif
   const bool copy_fbds =
      simul_use && (cmdbuf->state.gfx.render.tiler || has_crc_patch);
   const bool has_zs_crc_ext = render_needs_zs_crc_ext(cmdbuf);
   struct pan_ptr fbds = cmdbuf->state.gfx.render.fbds;
   uint32_t fbd_flags = 0;

   /* We prepare all FB descriptors upfront. For multiview, only create FBDs
    * for enabled views. */
   bool multiview = cmdbuf->state.gfx.render.view_mask;

   struct pan_tiler_context tiler_ctx;
   struct pan_fb_desc_info fbd_info = {
      .fb = &render->fb.layout,
      .load = &render->fb.load,
      .store = &render->fb.store,
      .force_zs_crc_ext = has_zs_crc_ext,
      .sample_pos_array_pointer = dev->sample_positions->addr.dev +
         pan_sample_positions_offset(pan_sample_pattern(sample_count)),
      .provoking_vertex_first = get_first_provoking_vertex(cmdbuf),
      .allow_hsr_prepass = PAN_ARCH >= 13 && (PANVK_DEBUG(HSR_PREPASS) ||
                                              (PAN_ARCH == 15 && debug_get_option_g2_hsr() >= 1 &&
                                               g2_hsr_pass_allowed(&render->fb.layout))),
      .tiler_ctx = &tiler_ctx,
   };

   VkResult result = panvk_per_arch(cmd_get_frame_shaders)(
      cmdbuf, fbd_info.fb, fbd_info.load, &render->fb.resolve,
      &fbd_info.frame_shaders);
   if (result != VK_SUCCESS)
      return result;

#if PAN_ARCH >= 14
   const unsigned fb_sz = ALIGN_POT(sizeof(struct panvk_fb_layer_state), 64);
#else
   const unsigned fb_sz = pan_size(FRAMEBUFFER);
#endif
   for (uint32_t i = 0; i < enabled_layer_count; i++) {
      uint32_t layer_idx = multiview ? u_bit_scan(&view_mask_temp) : i;

      fbd_info.layer = layer_idx;
      tiler_ctx = get_tiler_context(cmdbuf, layer_idx);

      const struct pan_ptr fbd = pan_ptr_offset(fbds, fbd_sz * i);
      const struct pan_fb_descs fb_descs = {
#if PAN_ARCH <= 13
         .fbd = fbd.cpu,
#endif
         .zs_crc = has_zs_crc_ext ? fbd.cpu + fb_sz : NULL,
         .rts = has_zs_crc_ext ? fbd.cpu + fb_sz + pan_size(ZS_CRC_EXTENSION)
                               : fbd.cpu + fb_sz,
      };
      uint32_t new_fbd_flags = GENX(pan_emit_fb_desc)(&fbd_info, &fb_descs);
#if PAN_ARCH >= 14
      init_layer_fragment_state(&fbd_info, fbd, has_zs_crc_ext);
#endif

      /* Make sure all FBDs have the same flags. */
      assert(i == 0 || new_fbd_flags == fbd_flags);
      fbd_flags = new_fbd_flags;
#if PAN_ARCH == 10
      if (has_crc_patch) {
         uint32_t fbd_word = fb_descs.fbd->opaque[12];
         uint32_t rtd_word = fb_descs.rts[crc_info.rt].opaque[1];

         assert(i == 0 || fbd_word == crc_fbd_flags);
         assert(i == 0 || rtd_word == crc_rtd_flags);

         crc_fbd_flags = fbd_word;
         crc_rtd_flags = rtd_word;
      }
#endif
   }

#if PAN_ARCH >= 14
   /* fbd_flags is unused on v14+. */
   assert(!fbd_flags);
#endif

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);
   invalidate_unselected_crc_rts(b, &fbd_info);

   for (uint32_t ir_pass = 0; ir_pass < PANVK_IR_PASS_COUNT; ir_pass++) {
      struct pan_ptr ir_fbds =
         panvk_cmd_alloc_dev_mem(cmdbuf, desc, fbds_sz, fbds_alignment);

      if (!ir_fbds.gpu)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;

      uint32_t ir_view_mask_temp = cmdbuf->state.gfx.render.view_mask;
      const struct pan_fb_store *ir_store = ir_pass == PANVK_IR_LAST_PASS
                                               ? &render->fb.store
                                               : &render->fb.spill.store;
#if PAN_ARCH == 10
      /* IR processes only part of the original render and cannot maintain
       * the full-frame CRC table, so disable CRC and ETE in copied FBDs.
       */
      struct pan_fb_store ir_store_without_crc = *ir_store;

      for (uint32_t rt = 0; rt < fbd_info.fb->rt_count; rt++)
         ir_store_without_crc.rts[rt].crc_header_addr = 0;

      ir_store = &ir_store_without_crc;
#endif
      for (uint32_t i = 0; i < enabled_layer_count; i++) {
         uint32_t layer_idx = multiview ? u_bit_scan(&ir_view_mask_temp) : i;

         fbd_info.layer = layer_idx;
         tiler_ctx = get_tiler_context(cmdbuf, layer_idx);
         fbd_info.load = ir_pass == PANVK_IR_FIRST_PASS
                            ? &render->fb.load
                            : &render->fb.spill.load;
         fbd_info.store = ir_store;

         VkResult result = panvk_per_arch(cmd_get_frame_shaders)(
            cmdbuf, fbd_info.fb, fbd_info.load,
            ir_pass == PANVK_IR_LAST_PASS ? &render->fb.resolve : NULL,
            &fbd_info.frame_shaders);
         if (result != VK_SUCCESS)
            return result;

         const struct pan_ptr fbd = pan_ptr_offset(ir_fbds, fbd_sz * i);
         const struct pan_fb_descs fb_descs = {
#if PAN_ARCH <= 13
            .fbd = fbd.cpu,
#endif
            .zs_crc = has_zs_crc_ext ? fbd.cpu + fb_sz : NULL,
            .rts = has_zs_crc_ext ? fbd.cpu + fb_sz + pan_size(ZS_CRC_EXTENSION)
                                  : fbd.cpu + fb_sz,
         };
         ASSERTED uint32_t new_fbd_flags =
            GENX(pan_emit_fb_desc)(&fbd_info, &fb_descs);
#if PAN_ARCH >= 14
         init_layer_fragment_state(&fbd_info, fbd, has_zs_crc_ext);
#endif

         /* Make sure all FBDs have the same flags. */
         assert(new_fbd_flags == fbd_flags);
      }

      static_assert(ARRAY_SIZE(cmdbuf->state.gfx.render.ir.fbds) == PANVK_IR_PASS_COUNT,
                    "ir.fbds array size must match PANVK_IR_PASS_COUNT");
      cmdbuf->state.gfx.render.ir.fbds[ir_pass] = ir_fbds.gpu;
   }

   /* Incremental-rendering loop might set fbd_info.load/store to spill nodes.
    * Set it back to the regular nodes here for CRC patching later. */
   fbd_info.load = &render->fb.load;
   fbd_info.store = &render->fb.store;

   /* Wait for IR info push to complete */
   cs_wait_slot(b, SB_ID(LS));

   if (copy_fbds) {
      struct cs_index cur_tiler = cs_reg64(b, PANVK_CS_REG_TILER_DESC_PTR);
      struct cs_index dst_fbd_ptr = cs_sr_reg64(b, FRAGMENT, FBD_POINTER);
      struct cs_index fbd_idx = cs_reg32(b, 60);
      struct cs_index src_fbd_ptr = cs_reg64(b, 64);
      struct cs_index remaining_layers_in_td = cs_reg32(b, 61);
      uint32_t td_count = DIV_ROUND_UP(cmdbuf->state.gfx.render.layer_count,
                                       MAX_LAYERS_PER_TILER_DESC);

      cs_update_frag_ctx(b) {
         cs_load64_to(b, cur_tiler, cs_subqueue_ctx_reg(b),
                      offsetof(struct panvk_cs_subqueue_context,
                               render.desc_ringbuf.ptr));
         cs_add_imm64(b, dst_fbd_ptr, cur_tiler,
                      pan_size(TILER_CONTEXT) * td_count);
      }

      cs_move64_to(b, src_fbd_ptr, fbds.gpu);

      /* Copy FBDs for layer regular pass */
      cs_move32_to(b, remaining_layers_in_td, MAX_LAYERS_PER_TILER_DESC);
      cs_move32_to(b, fbd_idx, enabled_layer_count);
      cs_while(b, MALI_CS_CONDITION_GREATER, fbd_idx) {
         cs_add_imm32(b, fbd_idx, fbd_idx, -1);

         /* Our loop is copying 64-bytes at a time, so make sure the
          * framebuffer size is aligned on 64-bytes. */
         assert(fbd_sz == ALIGN_POT(fbd_sz, 64));

#if PAN_ARCH >= 14
         for (uint32_t fbd_off = 0; fbd_off < fbd_sz; fbd_off += 64) {
            cs_load_to(b, cs_scratch_reg_tuple(b, 0, 16), src_fbd_ptr,
                       BITFIELD_MASK(16), fbd_off);

            /* Point the copied layer state at its copied tiler, DBD, and RTDs. */
            if (fbd_off == 0) {
               const unsigned dbd_reg =
                  offsetof(struct panvk_fb_layer_state, dbd_pointer) /
                  sizeof(uint32_t);
               const unsigned rtd_reg =
                  offsetof(struct panvk_fb_layer_state, rtd_pointer) /
                  sizeof(uint32_t);

               cs_add_imm64(b, cs_scratch_reg64(b, 0), cur_tiler, 0);

               if (has_zs_crc_ext) {
                  cs_add_imm64(b, cs_scratch_reg64(b, dbd_reg), dst_fbd_ptr,
                               fb_sz);
               } else {
                  cs_move64_to(b, cs_scratch_reg64(b, dbd_reg), 0);
               }

               cs_add_imm64(
                  b, cs_scratch_reg64(b, rtd_reg), dst_fbd_ptr,
                  fb_sz + (has_zs_crc_ext ? pan_size(ZS_CRC_EXTENSION) : 0));
            }

            cs_store(b, cs_scratch_reg_tuple(b, 0, 16), dst_fbd_ptr,
                     BITFIELD_MASK(16), fbd_off);
         }
#else
         bool unset_provoking_vertex =
            cmdbuf->state.gfx.render.first_provoking_vertex == U_TRISTATE_UNSET;
         for (uint32_t fbd_off = 0; fbd_off < fbd_sz; fbd_off += 64) {
            if (fbd_off == 0) {
               cs_load_to(b, cs_scratch_reg_tuple(b, 0, 14), src_fbd_ptr,
                          BITFIELD_MASK(14), fbd_off);

               /* Patch the Tiler pointer. */
               cs_add_imm64(b, cs_scratch_reg64(b, 14), cur_tiler, 0);

               /* If we don't know what provoking vertex mode the
                * application wants yet, leave space to patch it later. */
               if (unset_provoking_vertex) {
                  /* Provoking_vertex flag is bit 14 of word 11 */
                  struct cs_index word = cs_scratch_reg32(b, 11);
                  cs_maybe(
                     b,
                     &cmdbuf->state.gfx.render.maybe_set_fbds_provoking_vertex)
                     cs_add_imm32(b, word, word, -(1 << 14));
               }
            } else {
               cs_load_to(b, cs_scratch_reg_tuple(b, 0, 16), src_fbd_ptr,
                          BITFIELD_MASK(16), fbd_off);
            }
            cs_store(b, cs_scratch_reg_tuple(b, 0, 16), dst_fbd_ptr,
                     BITFIELD_MASK(16), fbd_off);
         }
#endif

         /* Finish stores to pass_dst_fbd_ptr. */
         cs_flush_stores(b);

         if (has_crc_patch) {
            struct cs_index fbd_ptr_reg = cs_scratch_reg64(b, 0);
            cs_move_reg64(b, fbd_ptr_reg, dst_fbd_ptr);
#if PAN_ARCH == 10
            /* Patch CRC read/write flags based on valid state. */
            patch_crc_valid(b, &crc_info, crc_fbd_flags, crc_rtd_flags,
                            fbd_ptr_reg, fb_sz, fbd_sz, 1);
#elif PAN_ARCH >= 11
            /* Patch CRC init for the copied descriptor. */
            patch_crc_init(b, &fbd_info, fbd_ptr_reg, fb_sz, fbd_sz, 1);
#endif
            cs_flush_stores(b);
         }

         cs_add_imm64(b, src_fbd_ptr, src_fbd_ptr, fbd_sz);
         cs_update_frag_ctx(b)
            cs_add_imm64(b, dst_fbd_ptr, dst_fbd_ptr, fbd_sz);

         cs_add_imm32(b, remaining_layers_in_td, remaining_layers_in_td, -1);
         cs_if(b, MALI_CS_CONDITION_LEQUAL, remaining_layers_in_td) {
            cs_update_frag_ctx(b)
               cs_add_imm64(b, cur_tiler, cur_tiler, pan_size(TILER_CONTEXT));
            cs_move32_to(b, remaining_layers_in_td,
                         MAX_LAYERS_PER_TILER_DESC);
         }
      }

      cs_update_frag_ctx(b) {
         uint32_t full_td_count =
            cmdbuf->state.gfx.render.layer_count / MAX_LAYERS_PER_TILER_DESC;

         /* If the last tiler descriptor is not full, cur_tiler points to the
          * last tiler descriptor, not the FBD that follows. */
         if (full_td_count < td_count)
            cs_add_imm64(b, dst_fbd_ptr, cur_tiler,
                         fbd_flags + pan_size(TILER_CONTEXT));
         else
            cs_add_imm64(b, dst_fbd_ptr, cur_tiler, fbd_flags);

         cs_add_imm64(b, cur_tiler, cur_tiler,
                      -(full_td_count * pan_size(TILER_CONTEXT)));
      }
   } else {
      if (has_crc_patch) {
         struct cs_index fbd_ptr_reg = cs_scratch_reg64(b, 0);
         cs_move64_to(b, fbd_ptr_reg, fbds.gpu);
#if PAN_ARCH == 10
         patch_crc_valid(b, &crc_info, crc_fbd_flags, crc_rtd_flags,
                         fbd_ptr_reg, fb_sz, fbd_sz, enabled_layer_count);
#elif PAN_ARCH >= 11
         patch_crc_init(b, &fbd_info, fbd_ptr_reg, fb_sz, fbd_sz,
                        enabled_layer_count);
#endif
         cs_flush_stores(b);
      }

      cs_update_frag_ctx(b) {
         cs_move64_to(b, cs_sr_reg64(b, FRAGMENT, FBD_POINTER),
                      fbds.gpu | fbd_flags);
         cs_move64_to(b, cs_reg64(b, PANVK_CS_REG_TILER_DESC_PTR),
                      cmdbuf->state.gfx.render.tiler);
      }

#if PAN_ARCH < 14
      /* If we don't know what provoking vertex mode the application wants yet,
       * leave space to patch it later */
      if (cmdbuf->state.gfx.render.first_provoking_vertex == U_TRISTATE_UNSET) {
         uint32_t fbd_count = calc_enabled_layer_count(cmdbuf);
         /* passed to fn_set_fbds_provoking_vertex */
         struct cs_index fbd_count_reg = cs_scratch_reg32(b, 0);
         cs_move32_to(b, fbd_count_reg, fbd_count);

         struct cs_index length_reg = cs_scratch_reg32(b, 1);
         struct cs_index addr_reg = cs_scratch_reg64(b, 2);
         uint32_t fn_idx = calc_fn_set_fbds_provoking_vertex_idx(cmdbuf);
         uint32_t fn_stride =
            dev->draw_ctx->fn_set_fbds_provoking_vertex_stride;
         uint64_t fn_addr =
            dev->draw_ctx->fns_bo->addr.dev + fn_idx * fn_stride;
         cs_move64_to(b, addr_reg, fn_addr);
         cs_move32_to(b, length_reg, fn_stride);

         cs_maybe(b, &cmdbuf->state.gfx.render.maybe_set_fbds_provoking_vertex)
            cs_call(b, addr_reg, length_reg);
      }
#endif
   }

   return VK_SUCCESS;
}

static bool
get_first_provoking_vertex(struct panvk_cmd_buffer *cmdbuf)
{
   switch (cmdbuf->state.gfx.render.first_provoking_vertex) {
      case U_TRISTATE_NO:
         return false;
      case U_TRISTATE_YES:
         return true;
      /* If we don't know the provoking vertex mode yet, guess that it will
       * be PROVOKING_VERTEX_MODE_FIRST. This is the vulkan default, and so
       * likely to be right more often. */
      case U_TRISTATE_UNSET:
         return true;
      default:
         UNREACHABLE("Invalid u_tristate");
   }
}

static void
set_provoking_vertex_mode(struct panvk_cmd_buffer *cmdbuf,
                          enum u_tristate first_provoking_vertex)
{
   struct panvk_cmd_graphics_state *state = &cmdbuf->state.gfx;

   if (first_provoking_vertex != U_TRISTATE_UNSET) {
      /* If this is not the first draw, first_provoking_vertex should match
       * the one from the previous draws. Unfortunately, we can't check it
       * when the render pass is inherited. */
      assert(state->render.first_provoking_vertex == U_TRISTATE_UNSET ||
             state->render.first_provoking_vertex == first_provoking_vertex);
      state->render.first_provoking_vertex = first_provoking_vertex;
   }

   /* If the application uses PROVOKING_VERTEX_MODE_LAST after we previously
    * emitted FBDs/TDs with the wrong mode set, patch the CS to flip the
    * provoking vertex mode bits. */
   if (state->render.first_provoking_vertex == U_TRISTATE_NO &&
       state->render.maybe_set_tds_provoking_vertex)
   {
      struct cs_builder *b =
         panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
      cs_patch_maybe(b, state->render.maybe_set_tds_provoking_vertex);
      state->render.maybe_set_tds_provoking_vertex = NULL;
   }
   if (state->render.first_provoking_vertex == U_TRISTATE_NO &&
       state->render.maybe_set_fbds_provoking_vertex) {
      struct cs_builder *b =
         panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);
      cs_patch_maybe(b, state->render.maybe_set_fbds_provoking_vertex);
      state->render.maybe_set_fbds_provoking_vertex = NULL;
   }
}

static VkResult
get_render_ctx(struct panvk_cmd_buffer *cmdbuf)
{
   panvk_per_arch(cmd_select_tile_size)(cmdbuf);

   VkResult result = get_tiler_desc(cmdbuf);
   if (result != VK_SUCCESS)
      return result;

   return get_fb_descs(cmdbuf);
}

static void
prepare_vs(struct panvk_cmd_buffer *cmdbuf,
           const struct panvk_shader_variant *vs)
{
   const bool gs = cmdbuf->state.gfx.poly.last != NULL;
   struct panvk_shader_desc_state *vs_desc_state =
      cmdbuf->state.gfx.gs.shader ? &cmdbuf->state.gfx.gs.desc
      : gs                        ? &cmdbuf->state.gfx.tess.tes_desc
                                  : &cmdbuf->state.gfx.vs.desc;
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   cs_update_vt_ctx(b) {
      if (gs || vs_desc_dirty(cmdbuf))
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_SRT),
                      vs_desc_state->res_table);

#if PAN_ARCH >= 12
      if (gfx_state_dirty(cmdbuf, VS) ||
          gfx_state_dirty(cmdbuf, IDVS)) {
         const uint64_t spd_addr =
            cmdbuf->state.gfx.idvs.prim == MESA_PRIM_POINTS
            ? panvk_priv_mem_dev_addr(vs->spds.all_points)
            : panvk_priv_mem_dev_addr(vs->spds.all_triangles);
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_SPD), spd_addr);
      }
#else
      if (gfx_state_dirty(cmdbuf, VS) ||
          gfx_state_dirty(cmdbuf, IDVS)) {
         const uint64_t pos_spd_addr =
            cmdbuf->state.gfx.idvs.prim == MESA_PRIM_POINTS
            ? panvk_priv_mem_dev_addr(vs->spds.pos_points)
            : panvk_priv_mem_dev_addr(vs->spds.pos_triangles);
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_POS_SPD), pos_spd_addr);
      }

      if (gfx_state_dirty(cmdbuf, VS))
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_VARY_SPD),
                      panvk_priv_mem_dev_addr(vs->spds.var));
#endif
   }
}

static void
prepare_fs(struct panvk_cmd_buffer *cmdbuf,
           const struct panvk_shader_variant *fs)
{
   struct panvk_shader_desc_state *fs_desc_state = &cmdbuf->state.gfx.fs.desc;
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   cs_update_vt_ctx(b) {
      if (fs_desc_dirty(cmdbuf))
         cs_move64_to(b, cs_sr_reg64(b, IDVS, FRAGMENT_SRT),
                      fs ? fs_desc_state->res_table : 0);
      if (fs_user_dirty(cmdbuf))
         cs_move64_to(b, cs_sr_reg64(b, IDVS, FRAGMENT_SPD),
                      fs ? panvk_priv_mem_dev_addr(fs->spd) : 0);
   }
}

#if PAN_ARCH == 15
/* PAN_G2_BDA_PUSH: copy the constants the shader reads through user push
 * constant pointers into its FAU buffer (see g2_promote_bda_consts()). The
 * pointers are known now, so the addresses are immediates; the command stream
 * does the copy when it reaches this draw, after any earlier waits. Loads are
 * batched into the scratch registers, then stored with one wait. */
static bool
g2_promo_run_is_size(const struct panvk_g2_promo_run *run)
{
   return run->src == PANVK_G2_PROMO_DYN_SIZE || run->src == PANVK_G2_PROMO_SET_SIZE;
}

/* The size word of the bound buffer's descriptor, as a shader would read it: what
 * cmd_fill_dyn_bufs() writes for a dynamic buffer, the set's own descriptor otherwise. */
static uint32_t
g2_promo_buf_size(const struct panvk_descriptor_state *desc_state,
                  const struct panvk_g2_promo_run *run)
{
   const struct panvk_descriptor_set *set =
      run->ptr_word < MAX_SETS ? desc_state->sets[run->ptr_word] : NULL;

   if (!set)
      return 0;
   if (run->src == PANVK_G2_PROMO_DYN_UBO) {
      if (run->src_index >= MAX_DYNAMIC_BUFFERS)
         return 0;
      const bool is_ssbo =
         desc_state->dyn_ssbos[run->ptr_word] & BITFIELD_BIT(run->src_index);
      return align(set->dyn_bufs[run->src_index].size, is_ssbo ? 4 : 16);
   }
   if (!set->descs.host || run->src_index >= set->desc_count)
      return 0;
   struct mali_buffer_packed packed;
   memcpy(&packed,
          (const uint8_t *)set->descs.host + (size_t)run->src_index * PANVK_DESCRIPTOR_SIZE,
          sizeof(packed));
   pan_unpack(&packed, BUFFER, desc);
   return desc.size;
}

static uint64_t
g2_ubo_source(const struct panvk_descriptor_state *desc_state,
              const struct panvk_g2_promo_run *run, uint64_t *size)
{
   *size = 0;
   switch (run->src) {
   case PANVK_G2_PROMO_DYN_UBO: {
      const struct panvk_descriptor_set *set =
         run->ptr_word < MAX_SETS ? desc_state->sets[run->ptr_word] : NULL;
      if (!set || run->src_index >= MAX_DYNAMIC_BUFFERS ||
          !set->dyn_bufs[run->src_index].dev_addr)
         return 0;
      *size = set->dyn_bufs[run->src_index].size;
      return set->dyn_bufs[run->src_index].dev_addr +
             desc_state->dyn_buf_offsets[run->ptr_word][run->src_index];
   }
   case PANVK_G2_PROMO_SET_UBO: {
      const struct panvk_descriptor_set *set =
         run->ptr_word < MAX_SETS ? desc_state->sets[run->ptr_word] : NULL;
      if (!set || !set->descs.host || run->src_index >= set->desc_count)
         return 0;
      struct mali_buffer_packed packed;
      memcpy(&packed,
             (const uint8_t *)set->descs.host + (size_t)run->src_index * PANVK_DESCRIPTOR_SIZE,
             sizeof(packed));
      pan_unpack(&packed, BUFFER, desc);
      *size = desc.size;
      return desc.address;
   }
   default:
      return 0;
   }
}

/* Where a promoted run is read from, and how many of its words lie inside what is bound
 * (PAN_G2_UBO_PUSH: the rest reads zero). 0 when nothing can be read. */
static uint64_t
g2_promo_run_src_ds(const struct panvk_cmd_buffer *cmdbuf,
                    const struct panvk_descriptor_state *desc_state,
                    const struct panvk_g2_promo_run *run, unsigned *words)
{
   *words = 0;
   /* A size word: no source in memory, the result is the value itself (*words stays 0). */
   if (g2_promo_run_is_size(run)) {
      struct panvk_g2_promo_run buf = *run;
      buf.src = run->src == PANVK_G2_PROMO_DYN_SIZE ? PANVK_G2_PROMO_DYN_UBO
                                                    : PANVK_G2_PROMO_SET_UBO;
      return g2_promo_buf_size(desc_state, &buf);
   }
   if (run->src == PANVK_G2_PROMO_PUSH_PTR) {
      uint64_t addr = ((const uint64_t *)cmdbuf->state.push_constants.data)[run->ptr_word];
      *words = addr ? run->nwords : 0;
      return addr;
   }
   uint64_t size;
   uint64_t addr = g2_ubo_source(desc_state, run, &size);
   if (!addr || size <= run->src_off)
      return 0;
   *words = MIN2((uint64_t)run->nwords, (size - run->src_off) / 4);
   return *words ? addr : 0;
}

static uint64_t
g2_promo_run_src(const struct panvk_cmd_buffer *cmdbuf,
                 const struct panvk_g2_promo_run *run, unsigned *words)
{
   return g2_promo_run_src_ds(cmdbuf, &cmdbuf->state.gfx.desc_state, run, words);
}

/* known_ptrs, known_words: what g2_promo_run_src_ds() gave for each run already, or NULL. */
static void
g2_copy_promoted_consts_ds(struct panvk_cmd_buffer *cmdbuf, struct cs_builder *b,
                           const struct panvk_descriptor_state *desc_state,
                           const struct panvk_shader_variant *shader,
                           struct pan_ptr fau, uint32_t repeat_count,
                           const uint64_t *known_ptrs, const uint32_t *known_words)
{
   const uint32_t nruns = shader->fau.promo_count;
   if (!nruns || !fau.gpu)
      return;

   uint64_t resolved_ptrs[PANVK_G2_MAX_PROMO_RUNS];
   uint32_t resolved_words[PANVK_G2_MAX_PROMO_RUNS];
   if (!known_ptrs) {
      for (uint32_t i = 0; i < nruns; i++)
         resolved_ptrs[i] = g2_promo_run_src_ds(cmdbuf, desc_state, &shader->fau.promo[i],
                                                &resolved_words[i]);
      known_ptrs = resolved_ptrs;
      known_words = resolved_words;
   }

   const unsigned data_regs = 40;
   struct cs_index src = cs_scratch_reg64(b, 40);
   struct cs_index dst = cs_scratch_reg64(b, 42);
   bool any = false;

   for (uint32_t r = 0; r < repeat_count; r++) {
      const uint64_t fau_gpu =
         fau.gpu + (uint64_t)r * shader->fau.total_count * sizeof(uint64_t);
      uint32_t *fau_cpu =
         (uint32_t *)((uint8_t *)fau.cpu +
                      (size_t)r * shader->fau.total_count * sizeof(uint64_t));
      unsigned first = 0, reg = 0;
      uint64_t cur_ptr = 0;

      cs_move64_to(b, dst, fau_gpu);
      for (uint32_t i = 0; i <= nruns; i++) {
         const struct panvk_g2_promo_run *run =
            i < nruns ? &shader->fau.promo[i] : NULL;

         /* Flush the batch: one wait for its loads, then the stores. */
         if (!run || reg + run->nwords > data_regs) {
            unsigned breg = 0;
            for (uint32_t j = first; j < i;) {
               const struct panvk_g2_promo_run *q = &shader->fau.promo[j];
               if (!known_words[j++])
                  continue;

               unsigned end_word = q->fau_word + q->nwords;
               while (j < i && shader->fau.promo[j].fau_word == end_word && known_words[j])
                  end_word += shader->fau.promo[j++].nwords;

               for (unsigned word = q->fau_word; word < end_word;) {
                  const unsigned count =
                     MIN2(end_word - word, CS_MAX_REG_TUPLE_SIZE);
                  cs_store(b, cs_scratch_reg_tuple(b, breg, count), dst,
                           BITFIELD_MASK(count), word * 4);
                  breg += count;
                  word += count;
               }
            }
            first = i;
            reg = 0;
            if (!run)
               break;
            /* The next loads reuse the registers these stores read. */
            cs_flush_stores(b);
         }

         const uint64_t ptr = known_ptrs[i];
         if (g2_promo_run_is_size(run)) {
            fau_cpu[run->fau_word] = (uint32_t)ptr;
            continue;
         }
         if (!ptr) {
            /* A null pointer is never read by a valid draw; give zeros. */
            memset(fau_cpu + run->fau_word, 0, run->nwords * 4);
            continue;
         }

         if (cur_ptr != ptr) {
            cs_move64_to(b, src, ptr);
            cur_ptr = ptr;
         }
         cs_load_to(b, cs_scratch_reg_tuple(b, reg, known_words[i]), src,
                    BITFIELD_MASK(known_words[i]), run->src_off);
         /* Words beyond the bound range read zero. */
         for (unsigned w = known_words[i]; w < run->nwords; w++)
            cs_move32_to(b, cs_scratch_reg32(b, reg + w), 0);
         reg += run->nwords;
         any = true;
      }
   }

   if (any)
      cs_flush_stores(b);
}

static void
g2_copy_indexed_ubo(struct cs_builder *b, const struct panvk_descriptor_state *ds,
                    const struct panvk_shader_fau_info *fau, uint64_t gpu,
                    uint32_t repeat_count, bool vec3)
{
   const struct panvk_g2_indexed_ubo *idx = &fau->indexed;
   const struct panvk_g2_promo_run *run = &idx->buffer;
   uint64_t size;
   const uint64_t addr = g2_ubo_source(ds, run, &size);
   const unsigned words = addr ? MIN2(size, UINT32_MAX) / 4 : 0;
   /* Keep the 16-byte column stride, but never fetch the padding of
    * a vec3. CS load/store masks select registers, not memory offsets.
    */
   const unsigned step = vec3 ? 4 : run->nwords;
   const unsigned width = vec3 ? 3 : run->nwords;
   const unsigned columns = (words + (vec3 ? 1 : 0)) / 4;
   struct cs_index base = cs_scratch_reg64(b, 16);
   struct cs_index index = cs_scratch_reg64(b, 18);
   struct cs_index offset = cs_scratch_reg64(b, 20);
   struct cs_index low = cs_extract32(b, offset, 0);
   struct cs_index check = cs_scratch_reg32(b, 22);
   struct cs_index ptr = cs_scratch_reg64(b, 24);
   struct cs_index dst = cs_scratch_reg64(b, 26);

   cs_move64_to(b, dst, gpu);
   if (words) {
      cs_load32_to(b, cs_extract32(b, index, 0), dst, idx->index_word * 4);
      cs_move32_to(b, cs_extract32(b, index, 1), 0);
      cs_move64_to(b, base, addr);
      cs_umul64(b, offset, index, idx->stride);
      cs_move32_to(b, cs_extract32(b, offset, 1), 0);
      cs_add_imm32(b, low, low, (int32_t)run->src_off);
      cs_rshift_imm_u32(b, check, low, 4);
      cs_add_imm32(b, check, check, (int32_t)(run->nwords / 4) - (int32_t)columns);
      cs_if(b, MALI_CS_CONDITION_LEQUAL, check) {
         cs_add64(b, ptr, base, offset);
         for (unsigned i = 0; i < run->nwords; i += step)
            cs_load_to(b, cs_scratch_reg_tuple(b, i, width), ptr,
                       BITFIELD_MASK(width), i * 4);
      }
      cs_else(b) {
         for (unsigned i = 0; i < run->nwords; i += 4) {
            if (i)
               cs_add_imm32(b, low, low, 16);
            cs_move64_to(b, cs_scratch_reg64(b, i), 0);
            cs_move64_to(b, cs_scratch_reg64(b, i + 2), 0);
            cs_rshift_imm_u32(b, check, low, 4);
            cs_add_imm32(b, check, check, -(int32_t)(words / 4));
            cs_if(b, MALI_CS_CONDITION_LESS, check) {
               cs_add64(b, ptr, base, offset);
               const unsigned count = vec3 ? 3 : 4;
               cs_load_to(b, cs_scratch_reg_tuple(b, i, count), ptr,
                          BITFIELD_MASK(count), 0);
            }
            if (words % 4) {
               cs_if(b, MALI_CS_CONDITION_EQUAL, check) {
                  cs_add64(b, ptr, base, offset);
                  cs_load_to(b, cs_scratch_reg_tuple(b, i, words % 4), ptr,
                             BITFIELD_MASK(words % 4), 0);
               }
            }
         }
      }
   } else {
      for (unsigned i = 0; i < run->nwords; i += 2)
         cs_move64_to(b, cs_scratch_reg64(b, i), 0);
   }
   for (unsigned i = 0; i < repeat_count; i++) {
      if (i)
         cs_add_imm64(b, dst, dst, fau->total_count * sizeof(uint64_t));
      for (unsigned w = 0; w < run->nwords; w += step)
         cs_store(b, cs_scratch_reg_tuple(b, w, width), dst,
                  BITFIELD_MASK(width), (run->fau_word + w) * 4);
   }
   cs_flush_stores(b);
}

/* stage: whose g2_promo_last holds the sources of this draw, -1 if none does. */
static void
g2_copy_promoted_consts(struct panvk_cmd_buffer *cmdbuf, struct cs_builder *b,
                        const struct panvk_shader_variant *shader,
                        struct pan_ptr fau, uint32_t repeat_count, int stage)
{
   const __typeof__(cmdbuf->state.g2_promo_last[0]) *l =
      stage >= 0 ? &cmdbuf->state.g2_promo_last[stage] : NULL;

   g2_copy_promoted_consts_ds(cmdbuf, b, &cmdbuf->state.gfx.desc_state, shader, fau,
                              repeat_count, l ? l->ptrs : NULL, l ? l->words : NULL);
   if (shader->fau.indexed.stride && fau.gpu && repeat_count)
      g2_copy_indexed_ubo(b, &cmdbuf->state.gfx.desc_state, &shader->fau,
                          fau.gpu, repeat_count, shader->info.stage == MESA_SHADER_FRAGMENT);
}

/* PAN_G2_UBO_PUSH bit 4: a compute shader's promoted words, copied by the compute subqueue
 * itself right before the dispatch, after the waits barriers recorded for it. */
void
panvk_per_arch(g2_copy_compute_promoted)(struct panvk_cmd_buffer *cmdbuf,
                                         struct cs_builder *b,
                                         const struct panvk_shader_variant *shader,
                                         struct pan_ptr fau)
{
   g2_copy_promoted_consts_ds(cmdbuf, b, &cmdbuf->state.compute.desc_state, shader, fau, 1,
                              NULL, NULL);
}

/* PAN_G2_TEX_SIZE_FAU: the words g2_tex_size_hoist() moved out of the shader, computed from
 * the bound set's host copy of the descriptor exactly as the shader did: 16-bit field 0 zero
 * means a null descriptor (size 0), otherwise size = field + 1. The compiler only accepted
 * sets whose descriptors cannot change after the draw is recorded. */
static void
g2_fill_tex_size(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader_variant *shader,
                 struct pan_ptr fau)
{
   const struct pan_g2_texsz *t = &shader->fau.texsz;
   uint32_t *words = fau.cpu;

   for (unsigned i = 0; i < t->count; i++) {
      const struct pan_g2_texsz_word *w = &t->w[i];
      const unsigned s = w->table - 1;
      const struct panvk_descriptor_set *set =
         s < MAX_SETS ? cmdbuf->state.gfx.desc_state.sets[s] : NULL;
      uint32_t n = 0;

      if (set && set->descs.host &&
          w->offset + PANVK_DESCRIPTOR_SIZE <= set->desc_count * PANVK_DESCRIPTOR_SIZE) {
         uint16_t f[4];
         memcpy(f, (const uint8_t *)set->descs.host + w->offset, sizeof(f));
         n = f[0] ? (uint32_t)f[w->field] + 1 : 0;
      }
      switch (w->kind) {
      case PAN_G2_TEXSZ_F32:
         words[w->word] = fui((float)n * w->scale);
         break;
      case PAN_G2_TEXSZ_RCP:
         words[w->word] = fui(1.0f / ((float)n * w->scale));
         break;
      default:
         words[w->word] = n;
         break;
      }
   }
}

/* PAN_G2_PILOT: evaluate the shader's pilot program (g2_pilot_hoist()) and store its
 * results in the FAU buffer. Leaves that are promoted constants are read through the same
 * pointer as the copy above; every other FAU word was filled in when the buffer was
 * prepared, so its value is an immediate. */
static void
g2_emit_pilot(struct panvk_cmd_buffer *cmdbuf, struct cs_builder *b,
              const struct panvk_shader_variant *shader, struct pan_ptr fau)
{
   const struct pan_g2_pilot *p = &shader->fau.pilot;
   if (!p->op_count || !fau.gpu)
      return;

   const uint32_t *fau_cpu = fau.cpu;
   struct cs_index src = cs_scratch_reg64(b, PAN_G2_PILOT_REGS);
   struct cs_index dst = cs_scratch_reg64(b, PAN_G2_PILOT_REGS + 2);
   uint64_t cur_ptr = 0;

   for (unsigned l = 0; l < p->leaf_count; l++) {
      const unsigned word = p->leaf_word[l];
      const struct panvk_g2_promo_run *run = NULL;

      for (unsigned r = 0; r < shader->fau.promo_count; r++) {
         const struct panvk_g2_promo_run *q = &shader->fau.promo[r];
         if (word >= q->fau_word && word < (unsigned)q->fau_word + q->nwords) {
            run = q;
            break;
         }
      }

      struct cs_index reg = cs_scratch_reg32(b, l);
      unsigned in_range = 0;
      const uint64_t ptr = run ? g2_promo_run_src(cmdbuf, run, &in_range) : 0;
      if (!run || g2_promo_run_is_size(run)) {
         cs_move32_to(b, reg, fau_cpu[word]);
      } else if (!ptr || word - run->fau_word >= in_range) {
         cs_move32_to(b, reg, 0);
      } else {
         if (cur_ptr != ptr) {
            cur_ptr = ptr;
            cs_move64_to(b, src, cur_ptr);
         }
         cs_load32_to(b, reg, src, run->src_off + (word - run->fau_word) * 4);
      }
   }

   cs_move64_to(b, dst, fau.gpu);
   for (unsigned i = 0; i < p->op_count; i++) {
      const struct pan_g2_pilot_op *op = &p->ops[i];
      struct cs_index d = cs_scratch_reg32(b, op->dst);
      struct cs_index x = cs_scratch_reg32(b, op->a);
      struct cs_index y = cs_scratch_reg32(b, op->b);

      switch (op->op) {
      case PAN_G2_PILOT_MOVI:
         cs_move32_to(b, d, op->imm);
         break;
      case PAN_G2_PILOT_AND:
         cs_and32(b, d, x, y);
         break;
      case PAN_G2_PILOT_OR:
         cs_or32(b, d, x, y);
         break;
      case PAN_G2_PILOT_XOR:
         cs_xor32(b, d, x, y);
         break;
      case PAN_G2_PILOT_ADD:
         cs_add32(b, d, x, y);
         break;
      case PAN_G2_PILOT_SUB:
         cs_sub32(b, d, x, y);
         break;
      case PAN_G2_PILOT_UMIN:
         cs_umin32(b, d, x, y);
         break;
      case PAN_G2_PILOT_NOT:
         cs_not32(b, d, x);
         break;
      case PAN_G2_PILOT_SHL:
         cs_lshift_imm32(b, d, x, op->imm);
         break;
      case PAN_G2_PILOT_SHR:
         cs_rshift_imm_u32(b, d, x, op->imm);
         break;
      case PAN_G2_PILOT_STORE:
         cs_store32(b, x, dst, op->imm * 4);
         break;
      case PAN_G2_PILOT_FLUSH:
         cs_flush_stores(b);
         break;
      default:
         UNREACHABLE("pilot op");
      }
   }

   cs_flush_stores(b);
}
#endif

#if PAN_ARCH == 15
/* PANVK_G2_PROMO_REUSE=1 (default since chain283): a draw whose push uniforms are not dirty keeps the previous draw's
 * uniform block when the shader is the same, its promoted words come from the same addresses
 * and no dependency was recorded in between. Remembers this draw's sources either way and says
 * so in *known. */
DEBUG_GET_ONCE_NUM_OPTION(g2_promo_reuse, "PANVK_G2_PROMO_REUSE", 1)

static bool
g2_promo_reuse(struct panvk_cmd_buffer *cmdbuf, unsigned stage,
               const struct panvk_shader_variant *shader, bool dirty, uint64_t cur_fau,
               bool *known)
{
   __typeof__(cmdbuf->state.g2_promo_last[0]) *l = &cmdbuf->state.g2_promo_last[stage];
   uint32_t n = shader->fau.promo_count;

   STATIC_ASSERT(ARRAY_SIZE(l->ptrs) == PANVK_G2_MAX_PROMO_RUNS);
   *known = false;
   if (!debug_get_option_g2_promo_reuse() || !n)
      return false;

   if (shader->fau.indexed.stride && n == PANVK_G2_MAX_PROMO_RUNS) {
      l->shader = NULL;
      return false;
   }

   bool hit = !dirty && l->fau && l->fau == cur_fau && l->shader == shader &&
              l->gen == cmdbuf->state.g2_write_gen;
   for (uint32_t i = 0; i < n; i++) {
      unsigned words;
      const uint64_t ptr = g2_promo_run_src(cmdbuf, &shader->fau.promo[i], &words);
      if (hit && l->ptrs[i] == ptr && l->words[i] == words)
         continue;
      hit = false;
      l->ptrs[i] = ptr;
      l->words[i] = words;
   }

   if (shader->fau.indexed.stride) {
      uint64_t size;
      const uint64_t ptr =
         g2_ubo_source(&cmdbuf->state.gfx.desc_state, &shader->fau.indexed.buffer, &size);
      const uint32_t words = MIN2(size, UINT32_MAX) / 4;
      if (!hit || l->ptrs[n] != ptr || l->words[n] != words) {
         hit = false;
         l->ptrs[n] = ptr;
         l->words[n] = words;
      }
   }

   if (!hit) {
      l->shader = shader;
      l->gen = cmdbuf->state.g2_write_gen;
      l->fau = 0;
   }
   *known = true;
   return hit;
}
#endif

#if PAN_ARCH == 15
/* PANVK_G2_IND_FAU: the vertex shader of a multi-draw indirect reads the first vertex or the base
 * instance from its FAU, so every draw needs one of its own. 0 (Android): the CPU writes, and the
 * command stream fills in the promoted constants of, one for each of maxDrawCount draws, which
 * GPU-driven renderers set to thousands and then draw a few dozen. 1: the CPU writes one, and the
 * loop over the draws copies it for each draw there is; see g2_indirect_fau_copy(). */
DEBUG_GET_ONCE_BOOL_OPTION(g2_ind_fau, "PANVK_G2_IND_FAU", !DETECT_OS_ANDROID)
DEBUG_GET_ONCE_BOOL_OPTION(g2_indirect_skip_empty, "PANVK_G2_INDIRECT_SKIP_EMPTY", false)

static bool
g2_indirect_fau(const struct panvk_draw_info *draw)
{
   return draw->indirect.draw_count > 1 && debug_get_option_g2_ind_fau();
}
#endif

static VkResult
prepare_push_uniforms(struct panvk_cmd_buffer *cmdbuf,
                      const struct panvk_draw_info *draw,
                      const struct panvk_shader_variant *vs,
                      const struct panvk_shader_variant *fs)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   VkResult result;

   uint32_t vs_repeat_count = 1;
   if (draw->indirect.buffer_dev_addr) {
      /* For indirect draws, VS_PUSH_UNIFORMS are always dirty so it's safe to
       * look at the draw info here.
       */
      assert(gfx_state_dirty(cmdbuf, VS_PUSH_UNIFORMS));
      if (shader_uses_sysval(vs, graphics, vs.first_vertex) ||
          shader_uses_sysval(vs, graphics, vs.base_instance))
         vs_repeat_count = draw->indirect.draw_count;
#if PAN_ARCH == 15
      if (g2_indirect_fau(draw))
         vs_repeat_count = 1;
#endif
   }

   if (gfx_state_dirty(cmdbuf, VS_PUSH_UNIFORMS) ||
       (PAN_ARCH == 15 && vs->fau.promo_count)) {
#if PAN_ARCH == 15
      const bool vs_dirty = gfx_state_dirty(cmdbuf, VS_PUSH_UNIFORMS);
      bool known = false;

      if (vs_repeat_count == 1 &&
          g2_promo_reuse(cmdbuf, 0, vs, vs_dirty, cmdbuf->state.gfx.vs.push_uniforms,
                         &known)) {
         panvk_g2_rec_stat(PANVK_G2_REC_PROMO_REUSE);
      } else {
         if (vs_repeat_count != 1)
            cmdbuf->state.g2_promo_last[0].shader = NULL;
#endif
      struct pan_ptr push_uniforms;
      result = panvk_per_arch(cmd_prepare_gfx_push_uniforms)(
         cmdbuf, vs, &push_uniforms, vs_repeat_count);
      if (result != VK_SUCCESS)
         return result;
      cmdbuf->state.gfx.vs.push_uniforms = push_uniforms.gpu;
#if PAN_ARCH == 15
      g2_copy_promoted_consts(cmdbuf, b, vs, push_uniforms, vs_repeat_count, known ? 0 : -1);
      if (vs->fau.promo_count) {
         panvk_g2_rec_stat(PANVK_G2_REC_PROMO_COPY);
         if (vs_repeat_count == 1)
            cmdbuf->state.g2_promo_last[0].fau = push_uniforms.gpu;
      }
      }
#endif

      cs_update_vt_ctx(b) {
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_FAU),
                      cmdbuf->state.gfx.vs.push_uniforms |
                         ((uint64_t)vs->fau.total_count << 56));
      }
   }

   if (fs_user_dirty(cmdbuf) || gfx_state_dirty(cmdbuf, FS_PUSH_UNIFORMS) ||
       (PAN_ARCH == 15 && fs &&
        (fs->fau.promo_count || fs->fau.pilot.op_count || fs->fau.texsz.count))) {
      uint64_t fau_ptr = 0;

      if (fs) {
#if PAN_ARCH == 15
         /* Words the CPU fills or the pilot computes are not covered: only plain copies. */
         const bool fs_dirty = fs_user_dirty(cmdbuf) ||
                               gfx_state_dirty(cmdbuf, FS_PUSH_UNIFORMS) ||
                               fs->fau.pilot.op_count || fs->fau.texsz.count;
         bool known = false;

         if (g2_promo_reuse(cmdbuf, 1, fs, fs_dirty, cmdbuf->state.gfx.fs.push_uniforms,
                            &known)) {
            panvk_g2_rec_stat(PANVK_G2_REC_PROMO_REUSE);
         } else {
#endif
         struct pan_ptr push_uniforms;
         result = panvk_per_arch(cmd_prepare_gfx_push_uniforms)(
            cmdbuf, fs, &push_uniforms, 1);
         if (result != VK_SUCCESS)
            return result;
         cmdbuf->state.gfx.fs.push_uniforms = push_uniforms.gpu;
         cmdbuf->state.gfx.fs.g2_fau_cpu = push_uniforms.cpu;
#if PAN_ARCH == 15
         g2_fill_tex_size(cmdbuf, fs, push_uniforms);
         g2_copy_promoted_consts(cmdbuf, b, fs, push_uniforms, 1, known ? 1 : -1);
         g2_emit_pilot(cmdbuf, b, fs, push_uniforms);
         if (fs->fau.promo_count) {
            panvk_g2_rec_stat(PANVK_G2_REC_PROMO_COPY);
            cmdbuf->state.g2_promo_last[1].fau = push_uniforms.gpu;
         }
         }
#endif

         fau_ptr = cmdbuf->state.gfx.fs.push_uniforms |
                   ((uint64_t)fs->fau.total_count << 56);
      }

      cs_update_vt_ctx(b)
         cs_move64_to(b, cs_sr_reg64(b, IDVS, FRAGMENT_FAU), fau_ptr);
   }

   return VK_SUCCESS;
}

static VkResult
build_zsd(struct panvk_cmd_buffer *cmdbuf, struct pan_earlyzs_state earlyzs,
          const struct vk_rasterization_state *rs, uint64_t *zsd_gpu)
{
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_depth_stencil_state *ds = &dyns->ds;
   bool test_s = has_stencil_att(cmdbuf) && ds->stencil.test_enable;
   bool test_z = has_depth_att(cmdbuf) && ds->depth.test_enable;
   const struct panvk_shader_variant *fs =
      panvk_shader_only_variant(get_fs(cmdbuf));

   struct pan_ptr zsd = panvk_cmd_alloc_desc(cmdbuf, DEPTH_STENCIL);
   if (!zsd.gpu)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   pan_cast_and_pack(zsd.cpu, DEPTH_STENCIL, cfg) {
      cfg.stencil_test_enable = test_s;
      if (test_s) {
         cfg.front_compare_function =
            translate_compare_func(ds->stencil.front.op.compare);
         cfg.front_stencil_fail =
            translate_stencil_op(ds->stencil.front.op.fail);
         cfg.front_depth_fail =
            translate_stencil_op(ds->stencil.front.op.depth_fail);
         cfg.front_depth_pass = translate_stencil_op(ds->stencil.front.op.pass);
         cfg.back_compare_function =
            translate_compare_func(ds->stencil.back.op.compare);
         cfg.back_stencil_fail = translate_stencil_op(ds->stencil.back.op.fail);
         cfg.back_depth_fail =
            translate_stencil_op(ds->stencil.back.op.depth_fail);
         cfg.back_depth_pass = translate_stencil_op(ds->stencil.back.op.pass);
      }

      cfg.stencil_from_shader = fs ? fs->info.fs.writes_stencil : 0;
      cfg.front_write_mask = ds->stencil.front.write_mask;
      cfg.back_write_mask = ds->stencil.back.write_mask;
      cfg.front_value_mask = ds->stencil.front.compare_mask;
      cfg.back_value_mask = ds->stencil.back.compare_mask;
      cfg.front_reference_value = ds->stencil.front.reference;
      cfg.back_reference_value = ds->stencil.back.reference;

      cfg.depth_cull_enable = vk_rasterization_state_depth_clip_enable(rs);
      if (rs->depth_clamp_enable)
         cfg.depth_clamp_mode = MALI_DEPTH_CLAMP_MODE_BOUNDS;

      if (fs) {
#if PAN_ARCH == 10
         cfg.shader_read_only_z_s = earlyzs.shader_readonly_zs;
#elif PAN_ARCH == 11
         cfg.separated_dependency_tracking = true;
#endif
         cfg.depth_source = pan_depth_source(&fs->info);
      }

      cfg.depth_write_enable = test_z && ds->depth.write_enable;
      cfg.depth_bias_enable = rs->depth_bias.enable;
      cfg.depth_function = test_z ? translate_compare_func(ds->depth.compare_op)
                                  : MALI_FUNC_ALWAYS;
      cfg.depth_units = rs->depth_bias.constant_factor;
      cfg.depth_factor = rs->depth_bias.slope_factor;
      cfg.depth_bias_clamp = rs->depth_bias.clamp;
   }

   *zsd_gpu = zsd.gpu;

   return VK_SUCCESS;
}

static VkResult
prepare_ds(struct panvk_cmd_buffer *cmdbuf, struct pan_earlyzs_state earlyzs)
{
   bool dirty = dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_TEST_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_WRITE_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_COMPARE_OP) ||
                dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_TEST_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_OP) ||
                dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_COMPARE_MASK) ||
                dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_WRITE_MASK) ||
                dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_REFERENCE) ||
                dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLAMP_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLIP_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_BIAS_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_BIAS_FACTORS) ||
                dyn_gfx_state_dirty(cmdbuf, MS_ALPHA_TO_COVERAGE_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, INPUT_ATTACHMENT_MAP) ||
                fs_user_dirty(cmdbuf) || gfx_state_dirty(cmdbuf, OQ);

   if (!dirty)
      return VK_SUCCESS;

   uint64_t zsd_gpu;
   const struct vk_rasterization_state *rs =
      &cmdbuf->vk.dynamic_graphics_state.rs;
   VkResult result = build_zsd(cmdbuf, earlyzs, rs, &zsd_gpu);
   if (result != VK_SUCCESS)
      return result;

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   cs_update_vt_ctx(b)
      cs_move64_to(b, cs_sr_reg64(b, IDVS, ZSD), zsd_gpu);

   return VK_SUCCESS;
}

static VkResult
wrap_prev_oq(struct panvk_cmd_buffer *cmdbuf)
{
   uint64_t last_syncobj = cmdbuf->state.gfx.render.oq.last;

   if (!last_syncobj)
      return VK_SUCCESS;

   /* We need to signal n_views consecutive queries for multiview. */
   const uint32_t n_views =
      MAX2(1, util_bitcount(cmdbuf->state.gfx.render.view_mask));

#if PAN_ARCH == 15
   if (panvk_per_arch(g2_oq_defer)(cmdbuf, last_syncobj, n_views)) {
      cmdbuf->state.gfx.render.oq.last = 0;
      return VK_SUCCESS;
   }
#endif

   for (uint32_t view_idx = 0; view_idx < n_views; ++view_idx) {
      struct pan_ptr new_oq_node = panvk_cmd_alloc_dev_mem(
         cmdbuf, desc, sizeof(struct panvk_cs_occlusion_query), 8);


      if (!new_oq_node.gpu)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;

      cmdbuf->state.gfx.render.oq.chain = new_oq_node.gpu;

      struct panvk_cs_occlusion_query *oq = new_oq_node.cpu;

      *oq = (struct panvk_cs_occlusion_query){
         .node = {.next = 0},
         .syncobj = last_syncobj + view_idx * sizeof(struct panvk_query_available_obj),
      };

      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);
      struct cs_index new_node_ptr = cs_scratch_reg64(b, 0);
      cs_move64_to(b, new_node_ptr, new_oq_node.gpu);
      cs_single_link_list_add_tail(
         b, cs_subqueue_ctx_reg(b),
         offsetof(struct panvk_cs_subqueue_context, render.oq_chain), new_node_ptr,
         offsetof(struct panvk_cs_occlusion_query, node),
         cs_scratch_reg_tuple(b, 10, 4));
   }

   return VK_SUCCESS;
}

static VkResult
prepare_oq(struct panvk_cmd_buffer *cmdbuf)
{
   if (!gfx_state_dirty(cmdbuf, OQ) ||
       cmdbuf->state.gfx.occlusion_query.mode == MALI_OCCLUSION_MODE_DISABLED ||
       cmdbuf->state.gfx.occlusion_query.syncobj ==
          cmdbuf->state.gfx.render.oq.last)
      return VK_SUCCESS;

   VkResult result = wrap_prev_oq(cmdbuf);
   if (result)
      return result;

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   cs_move64_to(b, cs_sr_reg64(b, IDVS, OQ),
                cmdbuf->state.gfx.occlusion_query.ptr);

   cmdbuf->state.gfx.render.oq.last =
      cmdbuf->state.gfx.occlusion_query.syncobj;
   return VK_SUCCESS;
}

struct panvk_dcd_flags {
   struct mali_dcd_flags_0_packed flags_0;
   struct mali_dcd_flags_1_packed flags_1;
   struct mali_dcd_flags_2_packed flags_2;
   struct pan_earlyzs_state earlyzs;
   uint8_t rt_written;
   uint8_t rt_read;
   bool fpk_kill;
#if PAN_ARCH == 15
   bool writes_zs;
   uint8_t zs_inputs;
#endif
};

static void
build_dcd_flags(struct panvk_cmd_buffer *cmdbuf,
                const struct panvk_shader_variant *fs,
                enum mali_occlusion_mode occlusion_mode,
                struct panvk_dcd_flags *out, bool no_discard)
{
   memset(out, 0, sizeof(*out));
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_rasterization_state *rs =
      &cmdbuf->vk.dynamic_graphics_state.rs;
   const struct vk_input_assembly_state *ia =
      &cmdbuf->vk.dynamic_graphics_state.ia;

   bool alpha_to_coverage = dyns->ms.alpha_to_coverage_enable;
   bool writes_z = writes_depth(cmdbuf);
   bool writes_s = writes_stencil(cmdbuf);
   const bool reads_z = fs && z_attachment_read(fs, &dyns->ial);
   const bool reads_s = fs && s_attachment_read(fs, &dyns->ial);
#if PAN_ARCH == 15
   out->writes_zs = writes_z || writes_s;
   out->zs_inputs = (reads_z ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                    (reads_s ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
#endif
   bool shader_modifies_coverage = false;
   uint8_t rt_mask = cmdbuf->state.gfx.render.bound_attachments &
                     MESA_VK_RP_ATTACHMENT_ANY_COLOR_BITS;

   if (fs) {
      out->rt_written = color_attachment_written_mask(fs, &dyns->cal);
      out->rt_read = color_attachment_read_mask(fs, &dyns->ial, rt_mask);
      shader_modifies_coverage = fs->info.fs.writes_coverage ||
                                 (fs->info.fs.can_discard && !no_discard) ||
                                 alpha_to_coverage;
   }

   bool msaa = dyns->ms.rasterization_samples > 1;
   enum mesa_prim prim = cmdbuf->state.gfx.poly.last ? cmdbuf->state.gfx.idvs.prim
                                                     : vk_topology_to_mesa(ia->primitive_topology);
   enum mesa_prim reduced_prim = u_reduced_prim(prim);
   if (reduced_prim == MESA_PRIM_LINES &&
       rs->line.mode == VK_LINE_RASTERIZATION_MODE_BRESENHAM) {
      /* we need to disable MSAA when rendering bresenham lines.
       *
       * From the Vulkan spec:
       *   "When Bresenham lines are being rasterized, sample locations may
       *    all be treated as being at the pixel center (this may affect
       *    attribute and depth interpolation).""
       */
      msaa = false;
   }

   pan_pack(&out->flags_0, DCD_FLAGS_0, cfg) {
      if (fs) {
         enum pan_earlyzs_zs_tilebuf_read zs_read =
            PAN_EARLYZS_ZS_TILEBUF_NOT_READ;

         if (reads_z || reads_s) {
            if (writes_z || writes_s || PAN_ARCH != 10)
               zs_read = PAN_EARLYZS_ZS_TILEBUF_READ_NO_OPT;
            else
               zs_read = PAN_EARLYZS_ZS_TILEBUF_READ_OPT;
         }

         bool roa_color =
            cmdbuf->vk.dynamic_graphics_state.rasterization_order_access &
            VK_IMAGE_ASPECT_COLOR_BIT;

         bool can_fpk = fs->info.fs.can_fpk;
#if PAN_ARCH == 15
         if (no_discard && (debug_get_option_g2_zs_guard_fpk() & 1)) {
            /* pan_compiler.c's can_fpk without the can_discard term. */
            can_fpk = !fs->info.fs.writes_depth && !fs->info.fs.writes_stencil &&
                      !fs->info.fs.writes_coverage && !fs->info.fs.outputs_read;
         }
#endif

         cfg.allow_forward_pixel_to_kill =
            can_fpk && !(rt_mask & ~out->rt_written) &&
            !(out->rt_read & out->rt_written) && !alpha_to_coverage &&
            !cmdbuf->state.gfx.cb.info.any_dest_read && !roa_color;
         out->fpk_kill = cfg.allow_forward_pixel_to_kill;

         cfg.allow_forward_pixel_to_be_killed = !fs->info.writes_global;

         bool writes_zs = writes_z || writes_s;
         bool zs_always_passes = ds_test_always_passes(cmdbuf);
         bool oq = occlusion_mode != MALI_OCCLUSION_MODE_DISABLED;

         bool roa_zs =
            cmdbuf->vk.dynamic_graphics_state.rasterization_order_access &
            (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);

         if (roa_zs)
            zs_read = PAN_EARLYZS_ZS_TILEBUF_READ_NO_OPT;

         out->earlyzs =
            pan_earlyzs_get(no_discard ? fs->fs.earlyzs_lut_nd : fs->fs.earlyzs_lut,
                            writes_zs || oq, alpha_to_coverage, zs_always_passes, zs_read);
         if (fs->info.fs.g2_no_atest && (out->earlyzs.update == MALI_PIXEL_KILL_FORCE_LATE ||
                                         out->earlyzs.kill == MALI_PIXEL_KILL_FORCE_LATE))
            panvk_g2_rec_stat(PANVK_G2_REC_NOATEST_LATE);

#if PAN_ARCH == 15
         bool g2_zs_early = false;
         if (out->earlyzs.kill == MALI_PIXEL_KILL_FORCE_LATE &&
             fs->info.fs.writes_depth && !fs->info.fs.writes_stencil &&
             !fs->info.writes_global &&
             zs_read == PAN_EARLYZS_ZS_TILEBUF_NOT_READ &&
             !fs->info.fs.early_fragment_tests) {
            const unsigned zs_exp =
               panvk_g2_live(PANVK_G2_LIVE_ZS_EXP, debug_get_option_g2_zs_exp());
            const struct vk_depth_stencil_state *ds = &dyns->ds;
            const VkCompareOp cmp = ds->depth.compare_op;
            bool exact = false;
            /* A fragment killed early must leave the stencil buffer alone, and samples other
             * than the pixel centre have a depth of their own. */
            const bool st_keep =
               !ds->stencil.test_enable || !has_stencil_att(cmdbuf) ||
               (ds->stencil.front.op.fail == VK_STENCIL_OP_KEEP &&
                ds->stencil.front.op.depth_fail == VK_STENCIL_OP_KEEP &&
                ds->stencil.back.op.fail == VK_STENCIL_OP_KEEP &&
                ds->stencil.back.op.depth_fail == VK_STENCIL_OP_KEEP);
            if (has_depth_att(cmdbuf) && ds->depth.test_enable && st_keep &&
                !ds->depth.bounds_test.enable && !rs->depth_bias.enable &&
                !rs->depth_clamp_enable && vk_rasterization_state_depth_clip_enable(rs) &&
                rs->conservative_mode == VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT &&
                occlusion_mode == MALI_OCCLUSION_MODE_DISABLED &&
                dyns->ms.rasterization_samples == VK_SAMPLE_COUNT_1_BIT) {
               switch (fs->info.fs.depth_layout) {
               case FRAG_DEPTH_LAYOUT_UNCHANGED:
                  exact = true;
                  break;
               case FRAG_DEPTH_LAYOUT_GREATER:
                  exact = cmp == VK_COMPARE_OP_LESS ||
                          cmp == VK_COMPARE_OP_LESS_OR_EQUAL;
                  break;
               case FRAG_DEPTH_LAYOUT_LESS:
                  exact = cmp == VK_COMPARE_OP_GREATER ||
                          cmp == VK_COMPARE_OP_GREATER_OR_EQUAL;
                  break;
               default:
                  break;
               }
            }
            g2_zs_early = (zs_exp & 2) || ((zs_exp & 1) && exact);
            if (g2_zs_early)
               out->earlyzs.kill = MALI_PIXEL_KILL_FORCE_EARLY;

            if (panvk_g2_diagnostics) {
               static uint32_t zsdl_hist[1024];
               static uint32_t zsdl_calls;
               uint32_t idx = (fs->info.fs.depth_layout & 7) | (cmp & 7) << 3 |
                              (uint32_t)ds->depth.test_enable << 6 |
                              (uint32_t)ds->stencil.test_enable << 7 |
                              (uint32_t)rs->depth_bias.enable << 8 |
                              (uint32_t)g2_zs_early << 9;
               p_atomic_inc(&zsdl_hist[idx]);
               if ((p_atomic_inc_return(&zsdl_calls) % 5000) == 0) {
                  for (uint32_t i = 0; i < 1024; i++) {
                     uint32_t n = p_atomic_read(&zsdl_hist[i]);
                     if (n)
                        panvk_g2_trace("zsdl layout=%u cmp=%u ztest=%u stest=%u bias=%u "
                                       "early=%u n=%u",
                                       i & 7, (i >> 3) & 7, (i >> 6) & 1, (i >> 7) & 1,
                                       (i >> 8) & 1, (i >> 9) & 1, n);
                  }
               }
            }
         }

         const uint32_t nd_hash = debug_get_option_g2_zs_nodiscard_hash();
         if (nd_hash && fs->bin_ptr && fs->bin_size) {
            struct panvk_shader_variant *w = (struct panvk_shader_variant *)fs;
            if (w->g2_nd_bin != fs->bin_ptr) {
               w->g2_nd = _mesa_hash_data(fs->bin_ptr, fs->bin_size) == nd_hash;
               w->g2_nd_bin = fs->bin_ptr;
               w->g2_nd_logged = 0;
            }
            if (w->g2_nd) {
               const struct pan_earlyzs_state o = out->earlyzs;
               const bool smc0 = shader_modifies_coverage;
               const bool ok = fs->info.fs.can_discard &&
                               !fs->info.fs.writes_depth &&
                               !fs->info.fs.writes_stencil &&
                               !fs->info.fs.writes_coverage &&
                               !fs->info.writes_global && !alpha_to_coverage &&
                               zs_read == PAN_EARLYZS_ZS_TILEBUF_NOT_READ &&
                               !roa_zs;
               if (ok) {
                  if (out->earlyzs.update == MALI_PIXEL_KILL_FORCE_LATE)
                     out->earlyzs.update = MALI_PIXEL_KILL_FORCE_EARLY;
                  if (out->earlyzs.kill == MALI_PIXEL_KILL_FORCE_LATE)
                     out->earlyzs.kill = MALI_PIXEL_KILL_FORCE_EARLY;
                  shader_modifies_coverage = false;
               }
               const uint32_t code =
                  1u | (o.kill & 3) << 1 | (o.update & 3) << 3 | smc0 << 5 |
                  (out->earlyzs.kill & 3) << 6 | (out->earlyzs.update & 3) << 8 |
                  shader_modifies_coverage << 10 | ok << 11 | writes_zs << 12 |
                  oq << 13 | alpha_to_coverage << 14;
               if (w->g2_nd_logged != code) {
                  w->g2_nd_logged = code;
                  mesa_logi("panvk-zsnd hash=%08x applied=%u kill=%u->%u upd=%u->%u "
                            "smc=%u->%u pipezs=%u oq=%u a2c=%u zsread=%u",
                            nd_hash, ok, o.kill, out->earlyzs.kill, o.update,
                            out->earlyzs.update, smc0, shader_modifies_coverage,
                            writes_zs, oq, alpha_to_coverage, zs_read);
               }
            }
         }
#endif

#if PAN_ARCH == 15
         {
            const unsigned pk = debug_get_option_g2_pk();
            if ((pk & 1) && out->earlyzs.update == MALI_PIXEL_KILL_FORCE_LATE &&
                out->earlyzs.kill == MALI_PIXEL_KILL_FORCE_EARLY &&
                !fs->info.fs.early_fragment_tests)
               out->earlyzs.kill = MALI_PIXEL_KILL_WEAK_EARLY;
            else if ((pk & 2) && out->earlyzs.kill == MALI_PIXEL_KILL_WEAK_EARLY)
               out->earlyzs.kill = MALI_PIXEL_KILL_FORCE_EARLY;
         }
#endif

         cfg.pixel_kill_operation = (enum mali_pixel_kill)out->earlyzs.kill;
         cfg.zs_update_operation = (enum mali_pixel_kill)out->earlyzs.update;

         if (PAN_ARCH == 15 && panvk_g2_diagnostics) {
            static uint32_t earlyzs_hist[8192];
            static uint32_t earlyzs_calls;
            uint32_t idx = (out->earlyzs.kill & 3) |
                           (out->earlyzs.update & 3) << 2 |
                           (uint32_t)fs->info.fs.can_discard << 4 |
                           (uint32_t)(fs->info.fs.writes_depth ||
                                      fs->info.fs.writes_stencil) << 5 |
                           (uint32_t)(writes_zs) << 6 |
                           (uint32_t)zs_always_passes << 7 |
                           (uint32_t)alpha_to_coverage << 8 |
                           (uint32_t)(zs_read != PAN_EARLYZS_ZS_TILEBUF_NOT_READ)
                              << 9 |
                           (uint32_t)fs->info.writes_global << 10 |
                           (uint32_t)cfg.allow_forward_pixel_to_kill << 11 |
                           (uint32_t)cfg.allow_forward_pixel_to_be_killed << 12;
            p_atomic_inc(&earlyzs_hist[idx]);
            if ((p_atomic_inc_return(&earlyzs_calls) % 20000) == 0) {
               for (uint32_t i = 0; i < 8192; i++) {
                  uint32_t n = p_atomic_read(&earlyzs_hist[i]);
                  if (n)
                     panvk_g2_trace("earlyzs kill=%u upd=%u discard=%u shzs=%u "
                                    "pipezs=%u zspass=%u a2c=%u zsread=%u "
                                    "wglobal=%u fpk=%u/%u n=%u",
                                    i & 3, (i >> 2) & 3, (i >> 4) & 1,
                                    (i >> 5) & 1, (i >> 6) & 1, (i >> 7) & 1,
                                    (i >> 8) & 1, (i >> 9) & 1, (i >> 10) & 1,
                                    (i >> 11) & 1, (i >> 12) & 1, n);
               }
            }
         }

         /* Use per-sample shading if required by API. Also use it when a
          * blend shader is used with multisampling, as this is handled by a
          * single ST_TILE in the blend shader with the current sample ID,
          * requiring per-sample shading.
          */
         cfg.evaluate_per_sample = (fs->info.fs.sample_shading ||
                                    cmdbuf->state.gfx.cb.info.needs_shader) &&
                                   (dyns->ms.rasterization_samples > 1);

         cfg.shader_modifies_coverage = shader_modifies_coverage;
      } else {
         cfg.allow_forward_pixel_to_kill = true;
         cfg.allow_forward_pixel_to_be_killed = true;
         cfg.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_EARLY;
         cfg.zs_update_operation = MALI_PIXEL_KILL_FORCE_EARLY;
         cfg.overdraw_alpha0 = true;
         cfg.overdraw_alpha1 = true;
      }

      if (rs->line.mode == VK_LINE_RASTERIZATION_MODE_BRESENHAM)
         cfg.aligned_line_ends = true;

      cfg.front_face_ccw = rs->front_face == VK_FRONT_FACE_COUNTER_CLOCKWISE;
      if (unlikely(cmdbuf->state.gfx.poly.last) && cmdbuf->state.gfx.poly.flip_front)
         cfg.front_face_ccw = !cfg.front_face_ccw;

      /*
       * Vulkan face culling is polygon-facing state.  Points and lines do
       * not have polygon winding, and FrontFacing is defined as true for
       * non-polygon primitives.
       *
       * Do not let the Mali DCD front/back face cull bits discard point/line
       * primitives before rasterization.
       */
      const bool non_polygon = reduced_prim != MESA_PRIM_TRIANGLES;

      cfg.cull_front_face =
         !non_polygon && (rs->cull_mode & VK_CULL_MODE_FRONT_BIT) != 0;
      cfg.cull_back_face =
         !non_polygon && (rs->cull_mode & VK_CULL_MODE_BACK_BIT) != 0;

      cfg.multisample_enable = msaa;
      cfg.occlusion_query = occlusion_mode;
      cfg.alpha_to_coverage = alpha_to_coverage;
      cfg.scissor_to_bounding_box = true;
#if PAN_ARCH >= 11
      cfg.conservative_rast_mode =
         rs->conservative_mode ==
               VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT
            ? MALI_CONSERVATIVE_RAST_MODE_OVER_ESTIMATE
            : MALI_CONSERVATIVE_RAST_MODE_DISABLED;
#if PAN_ARCH < 14
      cfg.cull_zero_area = true;
#elif PAN_ARCH == 15
      cfg.cull_zero_area = true;
      cfg.disable_vrs_clamp_2x2 = true;
#endif
#endif
   }

   pan_pack(&out->flags_1, DCD_FLAGS_1, cfg) {
      cfg.sample_mask = dyns->ms.sample_mask;
      cfg.render_target_mask = out->rt_written;
   }

   pan_pack(&out->flags_2, DCD_FLAGS_2, cfg) {
      cfg.read_mask = out->rt_read;
      cfg.write_mask = out->rt_written;
#if PAN_ARCH >= 11
      if (fs) {
         cfg.no_shader_depth_read = !reads_z;
         cfg.no_shader_stencil_read = !reads_s;
      }
#endif
#if PAN_ARCH >= 13
      if (fs) {
         /* HSR can cull */
         cfg.hsr_can_cull = !fs->info.fs.hsr.ld_tile && out->rt_written &&
                              !(out->rt_read & out->rt_written) &&
                              !cmdbuf->state.gfx.cb.info.any_dest_read;

         /* Whether depth is written or stencil is used; hsr_can_be_culled below reads it. */
         const struct vk_depth_stencil_state *ds =
            &cmdbuf->vk.dynamic_graphics_state.ds;
         cfg.z_write_or_stencil =
            writes_z || (has_stencil_att(cmdbuf) && ds->stencil.test_enable);

         /* HSR can_be_culled
            * - FUTURE: We could allow write-only side effects.
            * - FUTURE: we could allow any LD_TILE that's not used in CLPER or
            *   tex_lod operations. */
         bool late_zs = out->earlyzs.update == MALI_PIXEL_KILL_FORCE_LATE;
         cfg.hsr_can_be_culled =
            !((debug_get_option_g2_hsr_discard() & 1) ? fs->info.writes_global
                                                 : fs->info.fs.sidefx) &&
            !fs->info.fs.hsr.wait_or_tile_access_before_atest_zsemit &&
            !fs->info.fs.hsr.rasterizer_coverage_read &&
            !fs->info.fs.hsr.ld_tile &&
            !fs->info.fs.hsr.centroid_interpolation &&
            (!shader_modifies_coverage || !cfg.z_write_or_stencil ||
               late_zs);

         /* Late HSR update */
         cfg.hsr_update_operation = shader_modifies_coverage || late_zs
                                       ? MALI_HSR_UPDATE_LATE
                                       : MALI_HSR_UPDATE_EARLY;
         if ((debug_get_option_g2_hsr_discard() & 2) &&
             cfg.hsr_update_operation == MALI_HSR_UPDATE_LATE)
            cfg.hsr_can_cull = false;

         /* Since we do not allow side effects for HSR, we can always have
            * the HSR kill op follow HSR update. */
         cfg.hsr_prepass_kill_operation =
            MALI_HSR_PREPASS_KILL_FOLLOW_HSR_UPDATE;

         /* Whether prepass must run varyings. */
         cfg.enable_varying_shading_in_pre_pass =
            fs->info.fs.hsr.varying_before_atest_zsemit &&
            (cfg.hsr_update_operation == MALI_HSR_UPDATE_LATE ||
             cfg.hsr_prepass_kill_operation == MALI_HSR_PREPASS_KILL_LATE ||
             out->earlyzs.update == MALI_PIXEL_KILL_FORCE_LATE ||
             out->earlyzs.kill == MALI_PIXEL_KILL_FORCE_LATE);

      } else {
         cfg.hsr_can_cull = false;
         cfg.hsr_can_be_culled = false;
         cfg.z_write_or_stencil = false;
         cfg.enable_varying_shading_in_pre_pass = false;
         cfg.hsr_update_operation = MALI_HSR_UPDATE_EARLY;
         cfg.hsr_prepass_kill_operation =
            MALI_HSR_PREPASS_KILL_FOLLOW_HSR_UPDATE;
      }
#endif
   }
}

#if PAN_ARCH == 15
/* PANVK_G2_ZS_GUARD: pick the no-discard flags for this draw if the guard word is known to be
 * clear (*flags updated), or emit the command-stream choice (DCD0/DCD2 are then set). The
 * conservative flags stay when the word cannot be read. */
enum g2_zs_guard_kind {
   G2_ZS_GUARD_CONSERVATIVE,
   G2_ZS_GUARD_CPU,  /* decided when recorded */
   G2_ZS_GUARD_SAME, /* both variants give the same flags */
   G2_ZS_GUARD_CS,   /* command-stream test emitted */
   G2_ZS_GUARD_COV,  /* level 1: only coverage/HSR differ, conservative flags kept */
};

/* PANVK_G2_ZS_LOG: guarded draws counted per fragment binary hash and draw state (depth and
 * stencil writes, conservative and no-discard kill/update); every 20000 guarded draws the 10
 * keys with the most command-stream choices are logged ("panvk-zscs") and the table cleared. */
static void
g2_zs_cs_table(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader_variant *fs,
               const struct panvk_dcd_flags *cons, const struct panvk_dcd_flags *nd,
               enum g2_zs_guard_kind kind)
{
   static simple_mtx_t lock = SIMPLE_MTX_INITIALIZER;
   static struct {
      uint32_t hash, state, cs, other;
   } tab[256];
   static uint32_t calls, dropped;

   uint32_t h = 0;
   if (fs->bin_ptr && fs->bin_size) {
      struct panvk_shader_variant *w = (struct panvk_shader_variant *)fs;
      if (w->g2_log_bin != fs->bin_ptr) {
         w->g2_log_hash = _mesa_hash_data(fs->bin_ptr, fs->bin_size);
         w->g2_log_bin = fs->bin_ptr;
      }
      h = w->g2_log_hash;
   }
   const uint32_t state = 1u | writes_depth(cmdbuf) << 1 | writes_stencil(cmdbuf) << 2 |
                          (cons->earlyzs.kill & 3) << 3 | (cons->earlyzs.update & 3) << 5 |
                          (nd->earlyzs.kill & 3) << 7 | (nd->earlyzs.update & 3) << 9;

   simple_mtx_lock(&lock);
   uint32_t i = (h ^ state * 0x9e3779b9u) & 255, n = 0;
   while (tab[i].state && (tab[i].hash != h || tab[i].state != state) && n++ < 256)
      i = (i + 1) & 255;
   if (n > 256) {
      dropped++;
   } else {
      tab[i].hash = h;
      tab[i].state = state;
      if (kind == G2_ZS_GUARD_CS)
         tab[i].cs++;
      else
         tab[i].other++;
   }
   if (++calls % 20000 == 0) {
      uint64_t total_cs = 0;
      for (unsigned k = 0; k < 256; k++)
         total_cs += tab[k].cs;
      for (unsigned r = 0; r < 10; r++) {
         int best = -1;
         for (unsigned k = 0; k < 256; k++) {
            if (tab[k].cs && (best < 0 || tab[k].cs > tab[best].cs))
               best = k;
         }
         if (best < 0)
            break;
         const uint32_t s = tab[best].state;
         mesa_logi("panvk-zscs rank=%u fs=%08x cs=%u other=%u zwrite=%u swrite=%u kill=%u "
                   "upd=%u nd_kill=%u nd_upd=%u total_cs=%" PRIu64 " dropped=%u",
                   r, tab[best].hash, tab[best].cs, tab[best].other, (s >> 1) & 1,
                   (s >> 2) & 1, (s >> 3) & 3, (s >> 5) & 3, (s >> 7) & 3, (s >> 9) & 3,
                   total_cs, dropped);
         tab[best].cs = 0; /* taken; the table is cleared below */
      }
      memset(tab, 0, sizeof(tab));
   }
   simple_mtx_unlock(&lock);
}

static enum g2_zs_guard_kind
g2_zs_guard_emit(struct panvk_cmd_buffer *cmdbuf, struct cs_builder *b,
                 const struct panvk_shader_variant *fs,
                 enum mali_occlusion_mode occlusion_mode, struct panvk_dcd_flags *flags)
{
   static uint32_t hist[5], calls;
   const struct pan_g2_discard_guard *g = &fs->fau.zs_guard;
   struct panvk_dcd_flags nd;
   enum g2_zs_guard_kind kind = G2_ZS_GUARD_CONSERVATIVE;

   const uint64_t level = debug_get_option_g2_zs_guard();
   build_dcd_flags(cmdbuf, fs, occlusion_mode, &nd, true);
   if (level == 3) {
      /* Only the kill/update operations of the no-discard flags; the rest is conservative. */
      struct mali_dcd_flags_0_packed ops;
      pan_pack(&ops, DCD_FLAGS_0, cfg) {
         cfg.pixel_kill_operation = (enum mali_pixel_kill)3;
         cfg.zs_update_operation = (enum mali_pixel_kill)3;
      }
      nd.flags_0.opaque[0] = (flags->flags_0.opaque[0] & ~ops.opaque[0]) |
                             (nd.flags_0.opaque[0] & ops.opaque[0]);
      nd.flags_2 = flags->flags_2;
   }
   const bool same = nd.flags_0.opaque[0] == flags->flags_0.opaque[0] &&
                     nd.flags_2.opaque[0] == flags->flags_2.opaque[0];

   if (same) {
      kind = G2_ZS_GUARD_SAME;
   } else if ((level == 1 || level == 3 || level == 4) &&
              nd.earlyzs.kill == flags->earlyzs.kill &&
              nd.earlyzs.update == flags->earlyzs.update &&
              !((debug_get_option_g2_zs_guard_fpk() & 2) && level != 3 &&
                nd.fpk_kill != flags->fpk_kill)) {
      kind = G2_ZS_GUARD_COV;
   } else if (level == 4 && writes_depth(cmdbuf)) {
      kind = G2_ZS_GUARD_COV;
   } else if (nd.earlyzs.shader_readonly_zs != flags->earlyzs.shader_readonly_zs) {
      /* The ZS descriptor would differ too: keep the conservative state. */
   } else if (fs->fau.zs_guard_src == PANVK_G2_GUARD_CPU) {
      const uint32_t *fau = cmdbuf->state.gfx.fs.g2_fau_cpu;
      if (fau && !(fau[g->word] & g->mask)) {
         *flags = nd;
         kind = G2_ZS_GUARD_CPU;
      }
   } else {
      /* Promoted word: read it from the FAU buffer this draw uses, which is what the shader
       * reads. prepare_push_uniforms() re-prepares the FS FAU buffer for every draw of a
       * shader with promoted words (repeat count 1), g2_copy_promoted_consts() and
       * g2_emit_pilot() flush their stores before returning, and a null source pointer
       * leaves the word zero-filled on the CPU, so the load sees what the shader sees.
       * Scratch registers 0-3 are free here: the copy and the pilot are done with theirs
       * (their stores are flushed) and nothing else holds scratch state across the draw. */
      const uint64_t fau_gpu = cmdbuf->state.gfx.fs.push_uniforms;
      if (fau_gpu) {
         struct cs_index addr = cs_scratch_reg64(b, 0);
         struct cs_index val = cs_scratch_reg32(b, 2);
         struct cs_index mask = cs_scratch_reg32(b, 3);
         cs_move64_to(b, addr, fau_gpu);
         cs_load32_to(b, val, addr, g->word * 4);
         cs_move32_to(b, mask, g->mask);
         cs_flush_loads(b);
         cs_and32(b, val, val, mask);
         cs_update_vt_ctx(b) {
            cs_if(b, MALI_CS_CONDITION_NEQUAL, val) {
               cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD0), flags->flags_0.opaque[0]);
               if (level != 3)
                  cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD2), flags->flags_2.opaque[0]);
            }
            cs_else(b) {
               cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD0), nd.flags_0.opaque[0]);
               if (level != 3)
                  cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD2), nd.flags_2.opaque[0]);
            }
         }
         /* At level 3 DCD2 is the same in both branches and prepare_dcd() emits it. */
         kind = G2_ZS_GUARD_CS;
      }
   }

   if (debug_get_option_g2_zs_log())
      g2_zs_cs_table(cmdbuf, fs, flags, &nd, kind);

   if (panvk_g2_diagnostics || debug_get_option_g2_zs_log()) {
      p_atomic_inc(&hist[kind]);
      const uint32_t n = p_atomic_inc_return(&calls);
      if (n <= 16 || (n % 5000) == 0) {
         if (panvk_g2_diagnostics)
            panvk_g2_trace("zsguard conservative=%u cpu_nd=%u same=%u cs=%u cov=%u", hist[0],
                           hist[1], hist[2], hist[3], hist[4]);
         else
            mesa_logi("panvk-zsguard conservative=%u cpu_nd=%u same=%u cs=%u cov=%u", hist[0],
                      hist[1], hist[2], hist[3], hist[4]);
      }
   }
   return kind;
}
#endif

#if PAN_ARCH == 15
static void
g2_zs_log_draw(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader_variant *fs,
               const struct panvk_dcd_flags *f, int guard_kind)
{
   static uint64_t seq, last_hit;
   static uint32_t hits, logged;
   const uint32_t want = debug_get_option_g2_zs_log();
   uint32_t h = 0;
   seq++;
   if (fs && fs->bin_ptr && fs->bin_size) {
      struct panvk_shader_variant *w = (struct panvk_shader_variant *)fs;
      if (w->g2_log_bin != fs->bin_ptr) {
         w->g2_log_hash = _mesa_hash_data(fs->bin_ptr, fs->bin_size);
         w->g2_log_bin = fs->bin_ptr;
      }
      h = w->g2_log_hash;
   }
   if (h == want) {
      hits++;
      if (!logged && hits > 3000 && seq - last_hit > 100)
         logged = 1;
      last_hit = seq;
   }
   if (!logged || logged > 40)
      return;
   logged++;
   const struct vk_depth_stencil_state *ds = &cmdbuf->vk.dynamic_graphics_state.ds;
   pan_unpack(&f->flags_0, DCD_FLAGS_0, u0);
   struct panvk_dcd_flags nd = *f;
   if (fs && guard_kind == G2_ZS_GUARD_CS)
      build_dcd_flags(cmdbuf, fs, cmdbuf->state.gfx.occlusion_query.mode, &nd, true);
   mesa_logi("panvk-zslog n=%u fs=%08x guard=%d nd_kill=%u nd_upd=%u kill=%u upd=%u smc=%u discard=%u "
                  "ztest=%u zwrite=%u stest=%u cmp=%u pass=%u fail=%u zfail=%u wmask=%x "
                  "ref=%u rt=%x", logged - 1, h, guard_kind, nd.earlyzs.kill, nd.earlyzs.update,
                  u0.pixel_kill_operation,
                  u0.zs_update_operation, u0.shader_modifies_coverage,
                  fs ? fs->info.fs.can_discard : 0, ds->depth.test_enable,
                  ds->depth.write_enable, ds->stencil.test_enable, ds->stencil.front.op.compare,
                  ds->stencil.front.op.pass, ds->stencil.front.op.fail,
                  ds->stencil.front.op.depth_fail, ds->stencil.front.write_mask,
                  ds->stencil.front.reference, f->rt_written);
}
#endif

#if PAN_ARCH == 15
/* Beginning or splitting a pass dirties RENDER_STATE. Within it, shader,
 * attachment mapping and depth/stencil test changes all rebuild the DCD. */
static void
g2_note_dcd_attachments(struct panvk_cmd_buffer *cmdbuf,
                        const struct panvk_dcd_flags *flags)
{
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   const struct vk_depth_stencil_state *ds = &cmdbuf->vk.dynamic_graphics_state.ds;
   const bool z = has_depth_att(cmdbuf) && ds->depth.test_enable;
   const bool s = has_stencil_att(cmdbuf) && ds->stencil.test_enable;

   render->g2_rt_dirty |= flags->rt_written;
   render->g2_rt_read |= flags->rt_read;
   render->g2_zs_dirty |= flags->writes_zs;
   render->g2_zs_used |= flags->zs_inputs | (z ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                         (s ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
   render->g2_zs_read |=
      flags->zs_inputs ||
      (z && ds->depth.compare_op != VK_COMPARE_OP_ALWAYS &&
       ds->depth.compare_op != VK_COMPARE_OP_NEVER) ||
      (s && (ds->stencil.front.op.compare != VK_COMPARE_OP_ALWAYS ||
             ds->stencil.back.op.compare != VK_COMPARE_OP_ALWAYS));
}
#endif

static void
prepare_dcd(struct panvk_cmd_buffer *cmdbuf,
            const struct panvk_shader_variant *fs,
            enum mali_occlusion_mode occlusion_mode,
            struct pan_earlyzs_state *earlyzs)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);
   bool dcd2_dirty = fs_user_dirty(cmdbuf) ||
                     dyn_gfx_state_dirty(cmdbuf, INPUT_ATTACHMENT_MAP) ||
                     dyn_gfx_state_dirty(cmdbuf, COLOR_ATTACHMENT_MAP);
#if PAN_ARCH >= 13
   dcd2_dirty |= dyn_gfx_state_dirty(cmdbuf, MS_ALPHA_TO_COVERAGE_ENABLE) ||
                 dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_TEST_ENABLE) ||
                 dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_WRITE_ENABLE) ||
                 dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_COMPARE_OP) ||
                 dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_TEST_ENABLE) ||
                 dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_OP) ||
                 dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_WRITE_MASK) ||
                 dyn_gfx_state_dirty(cmdbuf, CB_BLEND_ENABLES) ||
                 dyn_gfx_state_dirty(cmdbuf, CB_BLEND_EQUATIONS) ||
                 dyn_gfx_state_dirty(cmdbuf, CB_WRITE_MASKS);
#endif
   bool dcd0_dirty =
      dyn_gfx_state_dirty(cmdbuf, RS_RASTERIZER_DISCARD_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, RS_CULL_MODE) ||
      dyn_gfx_state_dirty(cmdbuf, RS_LINE_MODE) ||
      dyn_gfx_state_dirty(cmdbuf, RS_FRONT_FACE) ||
      /* PANVK_G2_ZS_EXP looks at the depth bias */
      dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_BIAS_ENABLE) ||
#if PAN_ARCH >= 11
      dyn_gfx_state_dirty(cmdbuf, RS_CONSERVATIVE_MODE) ||
#endif
      dyn_gfx_state_dirty(cmdbuf, MS_RASTERIZATION_SAMPLES) ||
      dyn_gfx_state_dirty(cmdbuf, MS_SAMPLE_MASK) ||
      dyn_gfx_state_dirty(cmdbuf, MS_ALPHA_TO_COVERAGE_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, MS_ALPHA_TO_ONE_ENABLE) ||
      /* writes_depth() uses vk_depth_stencil_state */
      dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_TEST_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_WRITE_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_COMPARE_OP) ||
      /* writes_stencil() uses vk_depth_stencil_state */
      dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_TEST_ENABLE) ||
      dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_OP) ||
      dyn_gfx_state_dirty(cmdbuf, DS_STENCIL_WRITE_MASK) ||
      /* fpk enablement depends on vk_color_blend_attachment_state */
      dyn_gfx_state_dirty(cmdbuf, CB_BLEND_ENABLES) ||
      dyn_gfx_state_dirty(cmdbuf, CB_BLEND_EQUATIONS) ||
      dyn_gfx_state_dirty(cmdbuf, CB_WRITE_MASKS) ||
      /* line mode needs primitive topology */
      dyn_gfx_state_dirty(cmdbuf, IA_PRIMITIVE_TOPOLOGY) ||
      dyn_gfx_state_dirty(cmdbuf, INPUT_ATTACHMENT_MAP) ||
      fs_user_dirty(cmdbuf) || gfx_state_dirty(cmdbuf, RENDER_STATE) ||
      gfx_state_dirty(cmdbuf, IDVS) ||
      gfx_state_dirty(cmdbuf, OQ) || dcd2_dirty;
   bool dcd1_dirty = dyn_gfx_state_dirty(cmdbuf, MS_RASTERIZATION_SAMPLES) ||
                     dyn_gfx_state_dirty(cmdbuf, MS_SAMPLE_MASK) ||
                     /* line mode needs primitive topology */
                     dyn_gfx_state_dirty(cmdbuf, RS_LINE_MODE) ||
                     dyn_gfx_state_dirty(cmdbuf, IA_PRIMITIVE_TOPOLOGY) ||
                     dyn_gfx_state_dirty(cmdbuf, COLOR_ATTACHMENT_MAP) ||
                     fs_user_dirty(cmdbuf) ||
                     gfx_state_dirty(cmdbuf, IDVS) ||
                     gfx_state_dirty(cmdbuf, RENDER_STATE);

#if PAN_ARCH == 15
   /* Neither of these requires a new DCD for every shader. */
   const struct vk_dynamic_graphics_state *dyns = &cmdbuf->vk.dynamic_graphics_state;
   uint8_t extra = dyns->rasterization_order_access &
                   (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
   if (dyns->ds.depth.bounds_test.enable && has_depth_att(cmdbuf))
      extra |= VK_IMAGE_ASPECT_DEPTH_BIT;
   if (unlikely(extra)) {
      cmdbuf->state.gfx.render.g2_zs_used |= extra;
      cmdbuf->state.gfx.render.g2_zs_read = true;
   }

   if (fs && fs->info.fs.writes_depth &&
       (unlikely(panvk_g2_live_map != NULL) ||
        dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLAMP_ENABLE) ||
        dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLIP_ENABLE) ||
        dyn_gfx_state_dirty(cmdbuf, DS_DEPTH_BOUNDS_TEST_ENABLE)))
      dcd0_dirty = dcd2_dirty = true;

   /* PANVK_G2_ZS_GUARD: the word can change with every draw, so guarded draws decide every
    * time; after a command-stream choice the registers hold an unknown value. */
   const bool guard = fs && debug_get_option_g2_zs_guard() && fs->fau.zs_guard.valid &&
                      fs->fau.zs_guard_src != PANVK_G2_GUARD_NONE;
   const bool was_unknown = cmdbuf->state.gfx.fs.g2_dcd_unknown;
   const bool dcd0_was_dirty = dcd0_dirty, dcd2_was_dirty = dcd2_dirty;
   const uint32_t g2_zs_log_hash = debug_get_option_g2_zs_log();
   if (g2_zs_log_hash)
      dcd0_dirty = dcd2_dirty = true; /* every draw goes through the log below */
   if (guard || was_unknown) {
      dcd0_dirty = true;
      dcd2_dirty = true;
   }
#endif

   if (!dcd0_dirty && !dcd1_dirty && !dcd2_dirty)
      return;

   struct panvk_dcd_flags dcd_flags;
   build_dcd_flags(cmdbuf, fs, occlusion_mode, &dcd_flags, false);

#if PAN_ARCH == 15
   g2_note_dcd_attachments(cmdbuf, &dcd_flags);
   cmdbuf->state.gfx.fs.g2_dcd_unknown = false;
   enum g2_zs_guard_kind guard_kind = G2_ZS_GUARD_CONSERVATIVE;
   if (guard) {
      guard_kind = g2_zs_guard_emit(cmdbuf, b, fs, occlusion_mode, &dcd_flags);
      switch (guard_kind) {
      case G2_ZS_GUARD_CS:
         cmdbuf->state.gfx.fs.g2_dcd_unknown = true;
         dcd0_dirty = false;
         /* Level 3 chose DCD0 only; DCD2 is the conservative word, emitted below if needed. */
         dcd2_dirty = debug_get_option_g2_zs_guard() == 3 && (dcd2_was_dirty || was_unknown);
         break;
      case G2_ZS_GUARD_CPU:
         /* The registers now hold the no-discard flags, which the dirty tracking does not
          * know about: re-emit on the next draw. */
         cmdbuf->state.gfx.fs.g2_dcd_unknown = true;
         break;
      case G2_ZS_GUARD_SAME:
      case G2_ZS_GUARD_COV:
         /* The conservative flags, as the dirty tracking assumes: emit only if needed. */
         if (!was_unknown) {
            dcd0_dirty = dcd0_was_dirty;
            dcd2_dirty = dcd2_was_dirty;
         }
         break;
      default:
         break;
      }
   }
   if (g2_zs_log_hash)
      g2_zs_log_draw(cmdbuf, fs, &dcd_flags, guard ? (int)guard_kind : -1);
#endif
   *earlyzs = dcd_flags.earlyzs;

   if (dcd0_dirty) {
      cs_update_vt_ctx(b)
         cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD0),
                      dcd_flags.flags_0.opaque[0]);
   }
   if (dcd1_dirty) {
      cs_update_vt_ctx(b)
         cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD1),
                      dcd_flags.flags_1.opaque[0]);
   }
   if (dcd2_dirty) {
      cs_update_vt_ctx(b)
         cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD2),
                      dcd_flags.flags_2.opaque[0]);
   }
}

static void
prepare_index_and_varyings(struct cs_builder *b,
                           const struct panvk_draw_info *draw, uint32_t vary_size)
{
   if (draw->index.index_size) {
      cs_move64_to(b, cs_sr_reg64(b, IDVS, INDEX_BUFFER),
                   draw->index.buffer_dev_addr);
#if PAN_ARCH == 15
      STATIC_ASSERT(MALI_IDVS_SR_INDEX_BUFFER_SIZE + 1 == MALI_IDVS_SR_VARY_SIZE);
      cs_move64_to(b, cs_sr_reg64(b, IDVS, INDEX_BUFFER_SIZE),
                   ((uint64_t)vary_size << 32) | (uint32_t)draw->index.buffer_size);
      return;
#else
      cs_move32_to(b, cs_sr_reg32(b, IDVS, INDEX_BUFFER_SIZE),
                   draw->index.buffer_size);
#endif
   }

   cs_move32_to(b, cs_sr_reg32(b, IDVS, VARY_SIZE), vary_size);
}

static void
set_tiler_idvs_flags(struct cs_builder *b, struct panvk_cmd_buffer *cmdbuf,
                     const struct panvk_draw_info *draw)
{
   const struct panvk_shader_variant *vs = get_hw_vs(cmdbuf);
   const struct panvk_shader_variant *fs =
      panvk_shader_only_variant(get_fs(cmdbuf));
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_rasterization_state *rs = &dyns->rs;
   struct mali_primitive_flags_packed tiler_idvs_flags;

   /* When drawing non-point primitives, we use the no_psiz variant which has
    * point size writes patched out */
   bool writes_point_size =
      vs->info.vs.writes_point_size &&
      cmdbuf->state.gfx.idvs.prim == MESA_PRIM_POINTS;
   bool writes_layer = vs->info.outputs_written & VARYING_BIT_LAYER;
   bool extended_fifo = writes_point_size || vs->info.vs.needs_extended_fifo;
   bool writes_prim_id = vs->info.outputs_written & VARYING_BIT_PRIMITIVE_ID;
   bool fs_reads_prim_id = fs ? fs->info.fs.reads_primitive_id : false;

   bool dirty = gfx_state_dirty(cmdbuf, VS) || fs_user_dirty(cmdbuf) ||
                gfx_state_dirty(cmdbuf, IDVS) ||
                dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLAMP_ENABLE) ||
                dyn_gfx_state_dirty(cmdbuf, RS_DEPTH_CLIP_ENABLE);

   if (dirty) {
      pan_pack(&tiler_idvs_flags, PRIMITIVE_FLAGS, cfg) {
         cfg.draw_mode = translate_prim(cmdbuf->state.gfx.idvs.prim);
         cfg.primitive_index_enable = fs_reads_prim_id;
         cfg.primitive_index_override = writes_prim_id && fs_reads_prim_id;

#if PAN_ARCH < 13
         cfg.point_size_array_format = writes_point_size
            ? MALI_POINT_SIZE_ARRAY_FORMAT_FP16
            : MALI_POINT_SIZE_ARRAY_FORMAT_NONE;
#endif

         cfg.layer_index_enable = writes_layer;

         cfg.position_fifo_format = extended_fifo
            ? MALI_FIFO_FORMAT_EXTENDED
            : MALI_FIFO_FORMAT_BASIC;

         cfg.low_depth_cull = cfg.high_depth_cull =
            vk_rasterization_state_depth_clip_enable(rs);

         cfg.secondary_shader = vs->info.vs.secondary_enable && fs != NULL;
         cfg.primitive_restart = cmdbuf->state.gfx.idvs.restart;
#if PAN_ARCH < 14
         cfg.view_mask = cmdbuf->state.gfx.render.view_mask;
#endif
      }

      cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS), tiler_idvs_flags.opaque[0]);
#if PAN_ARCH >= 11
      struct mali_primitive_flags_2_packed tiler_flags_2;
      pan_pack(&tiler_flags_2, PRIMITIVE_FLAGS_2, cfg) {
#if PAN_ARCH >= 14
         cfg.view_mask = cmdbuf->state.gfx.render.view_mask;
#endif
      }
      cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS2),
                   tiler_flags_2.opaque[0]);
#endif
   }
}

static struct mali_primitive_flags_packed
get_tiler_flags_override(const struct panvk_draw_info *draw)
{
   struct mali_primitive_flags_packed flags_override;
   /* Pack with nodefaults so only explicitly set override fields affect the
    * previously set register values */
   pan_pack_nodefaults(&flags_override, PRIMITIVE_FLAGS, cfg) {
      cfg.index_type = index_size_to_index_type(draw->index.index_size);
   };

   return flags_override;
}

#if PAN_ARCH == 15
static bool
g2_same_subresource(const struct pan_image_view *l, const struct pan_image_view *s,
                    const struct pan_image *limg, const struct pan_image *simg)
{
   return limg && limg == simg && l->first_level == s->first_level &&
          l->first_layer_or_z_slice == s->first_layer_or_z_slice &&
          l->last_layer_or_z_slice == s->last_layer_or_z_slice &&
          l->nr_samples == s->nr_samples;
}

static bool
g2_load_is_image(const struct pan_fb_load_target *load)
{
   return load->in_bounds_load == PAN_FB_LOAD_IMAGE && load->border_load == PAN_FB_LOAD_IMAGE &&
          load->msaa == PAN_FB_MSAA_COPY_ALL && load->iview;
}

static bool
g2_zs_same_target(const struct pan_fb_load_target *load,
                  const struct pan_fb_store_target *store, bool stencil)
{
   if (!g2_load_is_image(load) || !store->iview)
      return false;

   const struct pan_image_view *l = load->iview, *s = store->iview;

   return g2_same_subresource(l, s,
                              stencil ? pan_image_view_get_s_plane(l).image
                                      : pan_image_view_get_zs_plane(l).image,
                              stencil ? pan_image_view_get_s_plane(s).image
                                      : pan_image_view_get_zs_plane(s).image);
}

struct g2_unused_att {
   uint8_t zs_nostore;
   uint8_t zs_nopreload;
   uint8_t rt_nostore;
   uint8_t rt_nopreload;
};

/* PANVK_G2_UNUSED_ATT: what the pass being ended can leave alone. Passes split over command
 * buffers or recorded partly in secondaries are not looked at. */
static struct g2_unused_att
g2_find_unused_attachments(struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   const struct pan_fb_load *load = &render->fb.load;
   const struct pan_fb_store *store = &render->fb.store;
   const unsigned opt = debug_get_option_g2_unused_att_opt();
   struct g2_unused_att u = {0};

   if (!opt || (render->flags & (VK_RENDERING_RESUMING_BIT | VK_RENDERING_SUSPENDING_BIT |
                                 VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT)))
      return u;

   const bool has_zs = render->fb.layout.z_format != PIPE_FORMAT_NONE ||
                       render->fb.layout.s_format != PIPE_FORMAT_NONE;
   const uint8_t both = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   const bool no_resolve =
      !render->fb.resolve.z.iview &&
      !render->fb.resolve.s.iview &&
      render->z_attachment.resolve.mode == VK_RESOLVE_MODE_NONE &&
      render->s_attachment.resolve.mode == VK_RESOLVE_MODE_NONE;
   const bool zs_plain = has_zs && !render->g2_zs_dirty && no_resolve;

   if ((opt & 1) && zs_plain && (store->zs.store || store->s.store) &&
       !render->z_attachment.preload_iview && !render->s_attachment.preload_iview) {
      bool ok = true;

      if (store->zs.store) {
         ok &= !store->zs.always && g2_zs_same_target(&load->z, &store->zs, false);

         /* A combined depth/stencil view writes both. */
         if (ok && render->fb.layout.s_format != PIPE_FORMAT_NONE && !store->s.store &&
             util_format_has_stencil(util_format_description(
                pan_image_view_get_zs_plane(store->zs.iview).image->props.format)))
            ok &= g2_load_is_image(&load->s);
      }
      if (store->s.store)
         ok &= !store->s.always && g2_zs_same_target(&load->s, &store->s, true);

      if (ok)
         u.zs_nostore = both;
   }

   if ((opt & 2) && zs_plain && !((opt & 16) ? render->g2_zs_read : render->g2_zs_used) &&
       (u.zs_nostore || (!store->zs.store && !store->s.store)) &&
       (load->z.in_bounds_load == PAN_FB_LOAD_IMAGE ||
        load->s.in_bounds_load == PAN_FB_LOAD_IMAGE))
      u.zs_nopreload = both;

   if ((opt & 32) && no_resolve && render->fb.layout.sample_count == 1 &&
       render->g2_zs_used && render->g2_zs_used != both &&
       !render->z_attachment.preload_iview && !render->s_attachment.preload_iview &&
       store->zs.store && store->s.store && !store->zs.always && !store->s.always &&
       g2_zs_same_target(&load->z, &store->zs, false) &&
       g2_zs_same_target(&load->s, &store->s, true) &&
       pan_image_view_get_zs_plane(store->zs.iview).image !=
          pan_image_view_get_s_plane(store->s.iview).image) {
      const uint8_t unused = both & ~render->g2_zs_used;
      u.zs_nostore |= unused;
      u.zs_nopreload |= unused;
   }

   if (opt & 12) {
      const uint8_t touched = render->g2_rt_dirty | render->g2_rt_read;

      for (unsigned rt = 0; rt < render->fb.layout.rt_count; rt++) {
         const struct pan_fb_load_target *l = &load->rts[rt];
         const struct pan_fb_store_target *s = &store->rts[rt];

         /* The border (outside the render area) is always loaded from the image; with no
          * write-back at all it keeps its contents anyway. */
         const bool load_none = l->in_bounds_load == PAN_FB_LOAD_NONE;

         if (render->fb.layout.rt_formats[rt] == PIPE_FORMAT_NONE ||
             (touched & BITFIELD_BIT(rt)) || render->fb.resolve.rts[rt].iview ||
             render->color_attachments.resolve[rt].mode != VK_RESOLVE_MODE_NONE)
            continue;

         if (load_none) {
            if ((opt & 8) && s->store && !s->always && !s->crc_header_addr)
               u.rt_nostore |= BITFIELD_BIT(rt);
            continue;
         }

         if (!g2_load_is_image(l))
            continue;

         if (s->store) {
            if (s->always || s->crc_header_addr || !s->iview ||
                render->color_attachments.preload_iviews[rt] ||
                !g2_same_subresource(l->iview, s->iview,
                                     pan_image_view_get_color_plane(l->iview).image,
                                     pan_image_view_get_color_plane(s->iview).image))
               continue;
            u.rt_nostore |= BITFIELD_BIT(rt);
         }
         u.rt_nopreload |= BITFIELD_BIT(rt);
      }
   }

   return u;
}

/* Rewrites the frame descriptors of the pass (emitted at its first draw) for what
 * g2_find_unused_attachments() found. The incremental-rendering descriptors keep loading and
 * storing everything. */
static void
g2_skip_unused_attachments(struct panvk_cmd_buffer *cmdbuf, struct g2_unused_att u)
{
   const struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   const uint32_t count = calc_enabled_layer_count(cmdbuf);
   const uint32_t stride = calc_fbd_size(cmdbuf);
   const bool new_preload = u.zs_nopreload || u.rt_nopreload;
   struct pan_fb_frame_shaders fs = {0};
   bool force_clean_tile = false;

   if (!render->fbds.cpu)
      return;

   if (new_preload) {
      struct pan_fb_load load = render->fb.load;

      if (u.zs_nopreload & VK_IMAGE_ASPECT_DEPTH_BIT)
         load.z = (struct pan_fb_load_target){0};
      if (u.zs_nopreload & VK_IMAGE_ASPECT_STENCIL_BIT)
         load.s = (struct pan_fb_load_target){0};
      u_foreach_bit(rt, u.rt_nopreload)
         load.rts[rt] = (struct pan_fb_load_target){0};

      if (panvk_per_arch(cmd_get_frame_shaders)(cmdbuf, &render->fb.layout, &load,
                                                &render->fb.resolve, &fs) != VK_SUCCESS)
         return;

      /* Same rule as init_layer_fragment_state(), for the attachments still stored. */
      const struct pan_fb_desc_info info = {
         .fb = &render->fb.layout,
         .load = &render->fb.load,
         .store = &render->fb.store,
      };
      const struct pan_fb_clean_tile ct = GENX(pan_fb_get_clean_tile)(&info);
      struct pan_fb_crc_rt_info crc_info;
      const bool has_crc = GENX(pan_fb_get_crc_rt_info)(&info, &crc_info);

      force_clean_tile = ct.rts || ct.zs || ct.s || (has_crc && !g2_crc_intersect());
   }

   const size_t rtd_offset = ALIGN_POT(sizeof(struct panvk_fb_layer_state), 64) +
                             (render_needs_zs_crc_ext(cmdbuf) ? pan_size(ZS_CRC_EXTENSION) : 0);

   for (uint32_t i = 0; i < count; i++) {
      struct panvk_fb_layer_state *st = render->fbds.cpu + (size_t)i * stride;

      if (u.zs_nostore) {
         pan_unpack(&st->flags2, FRAGMENT_FLAGS_2, cur);
         if (u.zs_nostore & VK_IMAGE_ASPECT_DEPTH_BIT)
            cur.z_write_enable = false;
         if (u.zs_nostore & VK_IMAGE_ASPECT_STENCIL_BIT)
            cur.s_write_enable = false;
         pan_pack(&st->flags2, FRAGMENT_FLAGS_2, cfg) {
            cfg = cur;
         }
      }

      if (new_preload || u.rt_nostore) {
         pan_unpack(&st->flags0, FRAGMENT_FLAGS_0, cur);
         if (new_preload) {
            cur.pre_frame_0 = pan_fix_frame_shader_mode(fs.modes[0], force_clean_tile);
            cur.pre_frame_1 = pan_fix_frame_shader_mode(fs.modes[1], force_clean_tile);
            st->dcd_pointer = fs.dcd_pointer;
         }
         /* PANVK_G2_FBD_WRITE keeps the write enables here. */
         cur.color_write_enable &= ~u.rt_nostore;
         pan_pack(&st->flags0, FRAGMENT_FLAGS_0, cfg) {
            cfg = cur;
         }
      }

      /* Write Enable is bit 0 of the second word in every render target layout. */
      u_foreach_bit(rt, u.rt_nostore) {
         uint32_t *rtd = (uint32_t *)((uint8_t *)st + rtd_offset + rt * pan_size(RENDER_TARGET));

         rtd[1] &= ~1u;
      }
   }

   if (panvk_g2_diagnostics)
      panvk_g2_trace("unused_applied layers=%u zsusemask=%u zsskipstore=%u zsskipload=%u "
                     "rtnostore=%#x rtnopre=%#x",
                     count, render->g2_zs_used, u.zs_nostore, u.zs_nopreload,
                     u.rt_nostore, u.rt_nopreload);
}
#endif

static VkResult
prepare_draw(struct panvk_cmd_buffer *cmdbuf,
             const struct panvk_draw_info *draw, uint64_t sample_addr)
{
   const struct panvk_shader_variant *vs = get_hw_vs(cmdbuf);
   const struct panvk_shader_variant *fs =
      panvk_shader_only_variant(get_fs(cmdbuf));
   ASSERTED bool idvs = vs->info.vs.idvs;
   VkResult result;

   assert(vs);

#if PAN_ARCH == 15
   g2_vsprof_draw(vs, draw);
#endif

   if (panvk_g2_diagnostics) {
      __typeof__(cmdbuf->state.g2_passlog) *pl = &cmdbuf->state.g2_passlog;
      pl->draws++;
      pl->verts += (uint64_t)draw->vertex.count * MAX2(draw->instance.count, 1);
      const uint32_t fsb = fs ? fs->bin_size : 0;
      const uint16_t fsr = fs ? fs->info.work_reg_count : 0;
      bool seen = false;
      for (unsigned i = 0; i < MIN2(pl->nfs, 4); i++)
         seen |= pl->fs_bytes[i] == fsb && pl->fs_regs[i] == fsr;
      if (!seen) {
         if (pl->nfs < 4) {
            pl->fs_bytes[pl->nfs] = fsb;
            pl->fs_regs[pl->nfs] = fsr;
         }
         pl->nfs++;
      }

      /* Draw state histogram (dvsstat), to find what keeps draws off deferred
       * vertex shading. */
      const struct vk_dynamic_graphics_state *dk = &cmdbuf->vk.dynamic_graphics_state;
      const struct pan_fb_layout *fbl = &cmdbuf->state.gfx.render.fb.layout;
      struct panvk_physical_device *pdev =
         to_panvk_physical_device(cmdbuf->vk.base.device->physical);
      const unsigned isz = draw->index.index_size;
      unsigned long long key =
         (unsigned long long)(draw->prim & 0xf) |
         (unsigned long long)(isz == 4 ? 3 : isz == 2 ? 2 : isz == 1 ? 1 : 0) << 4 |
         (unsigned long long)draw->index.restart_enable << 6 |
         (unsigned long long)(draw->instance.count > 1) << 7 |
         (unsigned long long)(draw->indirect.buffer_dev_addr != 0) << 8 |
         (unsigned long long)vs->info.vs.secondary_enable << 9 |
         (unsigned long long)vs->info.vs.needs_extended_fifo << 10 |
         (unsigned long long)(vs->info.tls_size != 0) << 11 |
         (unsigned long long)!!(vs->info.outputs_written & VARYING_BIT_LAYER) << 12 |
         (unsigned long long)(fs && fs->info.fs.reads_primitive_id) << 13 |
         (unsigned long long)(fs != NULL) << 14 |
         (unsigned long long)vk_rasterization_state_depth_clip_enable(&dk->rs) << 15 |
         (unsigned long long)dk->rs.rasterizer_discard_enable << 16 |
         (unsigned long long)get_first_provoking_vertex(cmdbuf) << 17 |
         (unsigned long long)(fs && fs->info.fs.hsr.varying_before_atest_zsemit) << 18 |
         (unsigned long long)(fs && fs->info.fs.sidefx) << 19 |
         (unsigned long long)MIN2(vs->info.varyings.formats.generic_size_B, 0xfff) << 20 |
         (unsigned long long)(vs->info.work_reg_count & 0xff) << 32 |
         (unsigned long long)(util_logbase2(MAX2(fbl->tile_size_px, 1)) & 0xf) << 40 |
         (unsigned long long)(util_logbase2(MAX2(fbl->sample_count, 1)) & 0x3) << 44 |
         (unsigned long long)(panvk_select_tiler_hierarchy_mask(
                                 pdev, &cmdbuf->state.gfx,
                                 pdev->csf.tiler.chunk_size - 64) & 0xff) << 48 |
         (unsigned long long)MIN2(util_logbase2(MAX2(draw->vertex.count, 1)), 15) << 56 |
         (unsigned long long)(vs->info.vs.idvs) << 60;
      panvk_g2_draw_key(key);
   }

   /* FIXME: support non-IDVS. */
   assert(idvs);

   if (cmdbuf->state.gfx.idvs.prim != draw->prim ||
       cmdbuf->state.gfx.idvs.restart != draw->index.restart_enable) {
      cmdbuf->state.gfx.idvs.prim = draw->prim;
      cmdbuf->state.gfx.idvs.restart = draw->index.restart_enable;
      gfx_state_set_dirty(cmdbuf, IDVS);
   }

   if (cmdbuf->state.gfx.vk_meta) {
      /* vk_meta doesn't care about the provoking vertex mode, we should use
       * the same mode that the application uses. */
      set_provoking_vertex_mode(cmdbuf, U_TRISTATE_UNSET);
   } else {
      enum u_tristate first_provoking_vertex = u_tristate_make(
         cmdbuf->vk.dynamic_graphics_state.rs.provoking_vertex ==
         VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT);
      set_provoking_vertex_mode(cmdbuf, first_provoking_vertex);
   }

   result = update_tls(cmdbuf);
   if (result != VK_SUCCESS)
      return result;

   if (!cmdbuf->vk.dynamic_graphics_state.rs.rasterizer_discard_enable) {
      ASSERTED const struct pan_fb_layout *fb =
         &cmdbuf->state.gfx.render.fb.layout;
      uint32_t *nr_samples = &cmdbuf->state.gfx.render.fb.nr_samples;
      uint32_t rasterization_samples =
         cmdbuf->vk.dynamic_graphics_state.ms.rasterization_samples;

      /* If there's no attachment, we patch nr_samples to match
       * rasterization_samples, otherwise, we make sure those two numbers match.
       */
      if (!cmdbuf->state.gfx.render.bound_attachments) {
         assert(rasterization_samples > 0);
         *nr_samples = rasterization_samples;
      } else {
         assert(rasterization_samples == *nr_samples);
      }

      /* In case we already emitted tiler/framebuffer descriptors, we ensure
       * that the sample count didn't change
       * XXX: This currently can happen in case we resume a render pass with no
       * attachements and without any draw as the FBD is emitted when suspending.
       */
      assert(fb->sample_count == 0 ||
             fb->sample_count == cmdbuf->state.gfx.render.fb.nr_samples);
   }

   if (!inherits_render_ctx(cmdbuf)) {
      result = get_render_ctx(cmdbuf);
      if (result != VK_SUCCESS)
         return result;
   }

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   result = prepare_blend(cmdbuf);
   if (result != VK_SUCCESS)
      return result;

   panvk_per_arch(cmd_prepare_draw_sysvals)(cmdbuf, draw, fs);

   result = prepare_push_uniforms(cmdbuf, draw, vs, fs);
   if (result != VK_SUCCESS)
      return result;

   prepare_vs(cmdbuf, vs);
   prepare_fs(cmdbuf, fs);

   cs_update_vt_ctx(b) {
      set_tiler_idvs_flags(b, cmdbuf, draw);

      /* PANVK_G2_VARY_NOFS=1: a draw without a fragment shader runs no
       * varying shader (secondary_shader is off), so report no varyings. */
      prepare_index_and_varyings(b, draw, g2_vary_size(vs, fs != NULL));

      struct pan_earlyzs_state earlyzs = {0};

      enum mali_occlusion_mode occlusion_mode = cmdbuf->state.gfx.occlusion_query.mode;
#if PAN_ARCH == 15
      struct g2_fsprof *prof =
         to_panvk_device(cmdbuf->vk.base.device)->g2_fsprof;
      const bool profile_draw = prof && occlusion_mode == MALI_OCCLUSION_MODE_DISABLED;
      if (profile_draw || sample_addr)
         occlusion_mode = MALI_OCCLUSION_MODE_COUNTER;
      if (sample_addr)
         cmdbuf->state.gfx.fs.g2_dcd_unknown = true;
#endif
      prepare_dcd(cmdbuf, fs, occlusion_mode, &earlyzs);

      result = prepare_ds(cmdbuf, earlyzs);
      if (result != VK_SUCCESS)
         return result;

      result = prepare_oq(cmdbuf);
      if (result != VK_SUCCESS)
         return result;

#if PAN_ARCH == 15
      if (sample_addr) {
         cs_move64_to(b, cs_sr_reg64(b, IDVS, OQ), sample_addr);
         cmdbuf->state.gfx.fs.g2_dcd_unknown = true;
      } else if (prof) {
         const uint64_t addr = profile_draw ? g2_fsprof_slot(prof, fs, draw)
                                           : cmdbuf->state.gfx.occlusion_query.ptr;
         cs_move64_to(b, cs_sr_reg64(b, IDVS, OQ), addr);
      }
#endif

      prepare_vp(cmdbuf);
      prepare_tiler_primitive_size(cmdbuf, draw);
   }

   clear_dirty_after_draw(cmdbuf);
   return VK_SUCCESS;
}

static void
update_prims_generated_query(struct panvk_cmd_buffer *cmdbuf,
                             const struct panvk_draw_info *draw)
{
   struct vk_input_assembly_state *ia = &cmdbuf->vk.dynamic_graphics_state.ia;
   struct panvk_prims_generated_query_state *state =
      &cmdbuf->state.gfx.prims_generated_query;

   if (!state->ptr)
      return;
   /* The primitives that come out of a geometry shader or the tessellator are not counted yet. */
   if (cmdbuf->state.gfx.poly.last)
      return;
#if PAN_ARCH == 15
   G2_CUNK_TAG(cmdbuf, 3);
#endif

   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

   assert(!draw->index.index_size || !ia->primitive_restart_enable);

   uint32_t view_count = cmdbuf->state.gfx.render.view_mask ?
      util_bitcount(cmdbuf->state.gfx.render.view_mask) : 1;

   if (draw->index.index_size && ia->primitive_restart_enable) {
      struct panvk_precomp_ctx precomp_ctx = panvk_per_arch(precomp_cs)(cmdbuf);

      struct panlib_update_prims_generated_query_restart_args args = {
         .prims_generated = state->ptr,
         .index_buffer = cmdbuf->state.gfx.ib.dev_addr,
         .index_buffer_size_el = cmdbuf->state.gfx.ib.size /
                                 draw->index.index_size,
         .cmd_stride = draw->indirect.stride,
         .cmd = draw->indirect.buffer_dev_addr,
         .view_count = view_count,
      };

      struct panlib_precomp_grid grid;
      if (draw->indirect.count_buffer_dev_addr) {
         struct cs_index addr = cs_scratch_reg64(b, 0);
         struct cs_index max_draw_count = cs_scratch_reg32(b, 2);

         cs_update_compute_ctx(b) {
            cs_move64_to(b, addr, draw->indirect.count_buffer_dev_addr);
            cs_load32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X), addr, 0);

            cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y), 1);
            cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z), 1);

            cs_move32_to(b, max_draw_count, draw->indirect.draw_count);
            cs_umin32(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X),
                      cs_sr_reg32(b, COMPUTE, JOB_SIZE_X), max_draw_count);
         }

         grid = panlib_dynamic_csf();
      } else {
         grid = panlib_1d(draw->indirect.draw_count);
      }

      /* We need to WAIT in order to avoid overlapping the (non-atomic) direct
       * draw counter updates with indirect draws. TODO: we could avoid that
       * by having separate direct/indirect counters and adding them on read */
      panlib_update_prims_generated_query_restart_struct(
         &precomp_ctx, grid, PANLIB_BARRIER_CSF_WAIT, args,
         poly_compact_prim(cmdbuf->state.gfx.idvs.prim),
         util_logbase2(draw->index.index_size));
   } else if (draw->indirect.buffer_dev_addr) {
      struct panvk_precomp_ctx precomp_ctx = panvk_per_arch(precomp_cs)(cmdbuf);

      struct panlib_update_prims_generated_query_indirect_args args = {
         .prims_generated = state->ptr,
         .draw_count_buffer = draw->indirect.count_buffer_dev_addr,
         .max_draw_count = draw->indirect.draw_count,
         .cmd_stride = draw->indirect.stride,
         .cmd = draw->indirect.buffer_dev_addr,
         .view_count = view_count,
      };

      /* We need to WAIT in order to avoid overlapping the (non-atomic) direct
       * draw counter updates with indirect draws. TODO: we could avoid that
       * by having separate direct/indirect counters and adding them on read */
      panlib_update_prims_generated_query_indirect_struct(
         &precomp_ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, args,
         poly_compact_prim(cmdbuf->state.gfx.idvs.prim));
   } else {
      uint32_t prims_per_instance = u_decomposed_prims_for_vertices(
         cmdbuf->state.gfx.idvs.prim, draw->vertex.count);
      uint32_t prims_generated =
         prims_per_instance * draw->instance.count * view_count;

      struct cs_index addr = cs_scratch_reg64(b, 0);
      struct cs_index value = cs_scratch_reg32(b, 2);

      cs_move64_to(b, addr, state->ptr);
      cs_load32_to(b, value, addr, 0);
      cs_add_imm32(b, value, value, prims_generated);
      cs_store32(b, value, addr, 0);
      cs_flush_stores(b);
   }
}

static void
launch_gfx_cs(struct panvk_cmd_buffer *cmdbuf,
              const struct panvk_shader_variant *cs,
              const struct panvk_shader_desc_state *cs_desc_state,
              uint64_t push_uniforms,
              const struct panvk_dispatch_info *info)
{
   /* For GFX compute shaders, we re-emit push_uniforms every time because it
    * massively simplifies the interface.  Also, they basically always contain
    * draw info which changes every draw anyway so dirty checks won't actually
    * save us anything.
    */
   if (!push_uniforms) {
      struct pan_ptr push_uniforms_ptr;
      VkResult result = panvk_per_arch(cmd_prepare_gfx_push_uniforms)(
         cmdbuf, cs, &push_uniforms_ptr, 1);
      if (result != VK_SUCCESS)
         return;
      push_uniforms = push_uniforms_ptr.gpu;
   }

   /* Dirty everything */
   compute_state_set_dirty(cmdbuf, CS);
   compute_state_set_dirty(cmdbuf, DESC_STATE);
   compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);

   panvk_per_arch(cmd_dispatch_shader)(cmdbuf, cs, cs_desc_state,
                                       push_uniforms, cmdbuf->state.gfx.tsd,
                                       info);

   /* Dirty everything */
   compute_state_set_dirty(cmdbuf, CS);
   compute_state_set_dirty(cmdbuf, DESC_STATE);
   compute_state_set_dirty(cmdbuf, PUSH_UNIFORMS);
}

static inline void
emit_direct_draw_params(struct cs_builder *b, const struct panvk_draw_info *draw)
{
#if PAN_ARCH == 15
   STATIC_ASSERT(MALI_IDVS_SR_GLOBAL_ATTRIBUTE_OFFSET + 1 == MALI_IDVS_SR_INDEX_COUNT);
   STATIC_ASSERT(MALI_IDVS_SR_INSTANCE_COUNT + 1 == MALI_IDVS_SR_INDEX_OFFSET);
   STATIC_ASSERT(MALI_IDVS_SR_VERTEX_OFFSET + 1 == MALI_IDVS_SR_INSTANCE_OFFSET);
   cs_move64_to(b, cs_sr_reg64(b, IDVS, GLOBAL_ATTRIBUTE_OFFSET),
                (uint64_t)draw->vertex.count << 32);
   cs_move64_to(b, cs_sr_reg64(b, IDVS, INSTANCE_COUNT),
                ((uint64_t)draw->index.offset << 32) | draw->instance.count);
   cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_OFFSET),
                (uint32_t)draw->vertex.base);
#else
   cs_move32_to(b, cs_sr_reg32(b, IDVS, GLOBAL_ATTRIBUTE_OFFSET), 0);
   cs_move32_to(b, cs_sr_reg32(b, IDVS, INDEX_COUNT), draw->vertex.count);
   cs_move32_to(b, cs_sr_reg32(b, IDVS, INSTANCE_COUNT), draw->instance.count);
   cs_move32_to(b, cs_sr_reg32(b, IDVS, INDEX_OFFSET), draw->index.offset);
   cs_move32_to(b, cs_sr_reg32(b, IDVS, VERTEX_OFFSET), draw->vertex.base);
   cs_move32_to(b, cs_sr_reg32(b, IDVS, INSTANCE_OFFSET), 0);
#endif
}

static void
launch_draw(struct panvk_cmd_buffer *cmdbuf,
            const struct panvk_draw_info *draw)
{
   const struct cs_tracing_ctx *tracing_ctx =
      &cmdbuf->state.cs[PANVK_SUBQUEUE_VERTEX_TILER].tracing;
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   struct cs_index tracing_scratch_regs = cs_scratch_reg_tuple(b, 0, 4);

   cs_update_vt_ctx(b) {
      /* NIR expects zero-based instance ID, but even if it did have an
       * intrinsic to load the absolute instance ID, we'd want to keep it
       * zero-based to work around Mali's limitation on non-zero firstInstance
       * when a instance divisor is used.
       */
      emit_direct_draw_params(b, draw);
   }

   struct mali_primitive_flags_packed flags_override =
      get_tiler_flags_override(draw);

   uint32_t idvs_count = DIV_ROUND_UP(cmdbuf->state.gfx.render.layer_count,
                                      MAX_LAYERS_PER_TILER_DESC);
   bool dynamic_idvs_count = false;

   if (idvs_count == 0 && inherits_render_ctx(cmdbuf)) {
      /* The layer count is not part of inherited render state */
#if PAN_ARCH >= 14
      /* All layers always fit in one TD on v14+ */
      idvs_count = 1;
#else
      dynamic_idvs_count = true;
#endif
   }

   panvk_cond_render(cmdbuf, b)
   {
      if (idvs_count > 1 || dynamic_idvs_count) {
         struct cs_index counter_reg = cs_scratch_reg32(b, 4);
         struct cs_index tiler_ctx_addr = cs_sr_reg64(b, IDVS, TILER_CTX);
         struct cs_index tiler_ctx_addr_tmp = cs_scratch_reg64(b, 6);

         if (dynamic_idvs_count) {
#if PAN_ARCH < 14
            cs_load32_to(b, counter_reg, cs_subqueue_ctx_reg(b),
                        offsetof(struct panvk_cs_subqueue_context,
                                 render.td_count));
            cs_add_imm64(b, tiler_ctx_addr_tmp, tiler_ctx_addr, 0);
#else
            UNREACHABLE("IDVS count is always static on v14+");
#endif
         } else {
            cs_move32_to(b, counter_reg, idvs_count);
         }

         cs_while(b, MALI_CS_CONDITION_GREATER, counter_reg) {
#if PAN_ARCH >= 12
            cs_trace_run_idvs2(b, tracing_ctx, tracing_scratch_regs,
                               flags_override.opaque[0], true, cs_undef(),
                               PANVK_IDVS_SHADING_MODE);
#else
            cs_trace_run_idvs(b, tracing_ctx, tracing_scratch_regs,
                              flags_override.opaque[0], true,
                              cs_shader_res_sel(0, 0, 1, 0),
                              cs_shader_res_sel(2, 2, 2, 0), cs_undef());
#endif

            cs_add_imm32(b, counter_reg, counter_reg, -1);
            cs_update_vt_ctx(b) {
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                            pan_size(TILER_CONTEXT));
            }
         }

         cs_update_vt_ctx(b) {
            if (dynamic_idvs_count)
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr_tmp, 0);
            else
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                            -(idvs_count * pan_size(TILER_CONTEXT)));
         }
      } else {
#if PAN_ARCH >= 12
         cs_trace_run_idvs2(b, tracing_ctx, tracing_scratch_regs,
                            flags_override.opaque[0], true, cs_undef(),
                            PANVK_IDVS_SHADING_MODE);
#else
         cs_trace_run_idvs(b, tracing_ctx, tracing_scratch_regs,
                           flags_override.opaque[0], true,
                           cs_shader_res_sel(0, 0, 1, 0),
                           cs_shader_res_sel(2, 2, 2, 0), cs_undef());
#endif
      }
   }
}

/* subqueue: the one that runs the vertex shader. */
static void
patch_vs_attribs(struct panvk_cmd_buffer *cmdbuf,
                 const struct panvk_draw_info *draw, uint32_t subqueue)
{
   uint32_t patch_attribs =
      cmdbuf->state.gfx.vi.attribs_changing_on_base_instance;

   if (!patch_attribs)
      return;

   /* We had better not have thought our descriptors were re-usable */
   assert(cmdbuf->state.gfx.vs.desc_repeat_count);

   struct panvk_shader_desc_state *vs_desc_state =
      &cmdbuf->state.gfx.vs.desc;
   const struct vk_dynamic_graphics_state *dyns =
      &cmdbuf->vk.dynamic_graphics_state;
   const struct vk_vertex_input_state *vi = dyns->vi;
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, subqueue);

   struct cs_index draw_params = cs_scratch_reg64(b, 0);
   struct cs_index vs_drv_set = cs_scratch_reg64(b, 2);
   struct cs_index first_instance = cs_scratch_reg32(b, 4);
   struct cs_index attrib_offset = cs_scratch_reg32(b, 5);
   struct cs_index multiplicand = cs_scratch_reg32(b, 6);
   struct cs_index draw_count = cs_scratch_reg32(b, 7);
   struct cs_index max_draw_count = cs_scratch_reg32(b, 8);

   if (draw->indirect.count_buffer_dev_addr) {
      cs_move32_to(b, max_draw_count, draw->indirect.draw_count);
      cs_move64_to(b, draw_params, draw->indirect.count_buffer_dev_addr);
      cs_load32_to(b, draw_count, draw_params, 0);
      cs_umin32(b, draw_count, draw_count, max_draw_count);
   } else {
      cs_move32_to(b, draw_count, draw->indirect.draw_count);
   }

   cs_move64_to(b, vs_drv_set, vs_desc_state->driver_set.dev_addr);
   cs_move64_to(b, draw_params, draw->indirect.buffer_dev_addr);

   cs_while(b, MALI_CS_CONDITION_GREATER, draw_count) {
      cs_load32_to(b, first_instance, draw_params,
                   draw->index.index_size ? 16 : 12);

#if PAN_ARCH == 15
      cs_flush_loads(b);
      uint32_t previous_stride = 0;
      u_foreach_bit(i, patch_attribs) {
         const struct vk_vertex_attribute_state *attrib = &vi->attributes[i];
         const uint32_t stride = dyns->vi_binding_strides[attrib->binding];
         assert(stride);

         if (stride != previous_stride) {
            uint32_t remaining = stride;
            cs_lshift_imm32(b, multiplicand, first_instance, u_bit_scan(&remaining));
            u_foreach_bit(bit, remaining) {
               cs_lshift_imm32(b, attrib_offset, first_instance, bit);
               cs_add32(b, multiplicand, multiplicand, attrib_offset);
            }
            previous_stride = stride;
         }

         const uint32_t offset =
            attrib->offset + cmdbuf->state.gfx.vi.base_instance * stride;
         if (offset)
            cs_add_imm32(b, attrib_offset, multiplicand, offset);
         cs_store32(b, offset ? attrib_offset : multiplicand, vs_drv_set,
                    pan_size(ATTRIBUTE) * i + (2 * sizeof(uint32_t)));
      }
      cs_flush_stores(b);
#else
      /* If firstInstance=0, skip the offset adjustment. */
      cs_if(b, MALI_CS_CONDITION_NEQUAL, first_instance) {
         u_foreach_bit(i, patch_attribs) {
            const struct vk_vertex_attribute_state *attrib_info =
               &vi->attributes[i];
            const uint32_t stride =
               dyns->vi_binding_strides[attrib_info->binding];

            cs_load32_to(b, attrib_offset, vs_drv_set,
                         pan_size(ATTRIBUTE) * i + (2 * sizeof(uint32_t)));

            /* Emulated immediate multiply: we walk the bits in
             * base_instance, and accumulate (stride << bit_pos) if the bit
             * is present. This is sub-optimal, but it's simple :-). */
            cs_move_reg32(b, multiplicand, first_instance);

            /* Flush the loads here so that we don't get automatic flushes
             * over and over again due to the divergent nature of the if/else
             * in the loop below. */
            cs_flush_loads(b);
            for (uint32_t i = 31; i > 0; i--) {
               uint32_t add = stride << i;

               /* bit31 is the sign bit, so we don't need to subtract to
                * check the presence of the bit. */
               if (i < 31)
                  cs_add_imm32(b, multiplicand, multiplicand, -(1 << i));

               if (add) {
                  cs_if(b, MALI_CS_CONDITION_LESS, multiplicand)
                     cs_add_imm32(b, multiplicand, multiplicand, 1 << i);
                  cs_else(b)
                     cs_add_imm32(b, attrib_offset, attrib_offset, add);
               } else {
                  cs_if(b, MALI_CS_CONDITION_LESS, multiplicand)
                     cs_add_imm32(b, multiplicand, multiplicand, 1 << i);
               }
            }

            cs_if(b, MALI_CS_CONDITION_NEQUAL, multiplicand)
               cs_add_imm32(b, attrib_offset, attrib_offset, stride);

            cs_store32(b, attrib_offset, vs_drv_set,
                       pan_size(ATTRIBUTE) * i + (2 * sizeof(uint32_t)));
            cs_flush_stores(b);
         }
      }
#endif
      cs_add_imm32(b, draw_count, draw_count, -1);
      cs_add_imm64(b, draw_params, draw_params, draw->indirect.stride);
      cs_add_imm64(b, vs_drv_set, vs_drv_set, vs_desc_state->driver_set.size);
   }
}

#if PAN_ARCH == 15
/* The scratch registers launch_indirect_draw() leaves free. */
#define G2_IND_FAU_REG   18
#define G2_IND_FAU_WORDS 32

/* Words [first, first + count) of the FAU at addr. */
static void
g2_indirect_fau_ls(struct cs_builder *b, struct cs_index addr, unsigned first, unsigned count,
                   bool load)
{
   for (unsigned i = 0; i < count; i += CS_MAX_REG_TUPLE_SIZE) {
      const unsigned n = MIN2(count - i, CS_MAX_REG_TUPLE_SIZE);
      struct cs_index regs = cs_scratch_reg_tuple(b, G2_IND_FAU_REG + i, n);

      if (load)
         cs_load_to(b, regs, addr, BITFIELD_MASK(n), (first + i) * 4);
      else
         cs_store(b, regs, addr, BITFIELD_MASK(n), (first + i) * 4);
   }
}

/* The FAU of the next draw: the one the CPU wrote, with the first vertex and the base instance
 * that were just loaded. One that fits stays in the registers from the first draw on. */
static void
g2_indirect_fau_copy(struct cs_builder *b, const struct panvk_shader_variant *vs,
                     struct cs_index src, struct cs_index dst)
{
   const unsigned words = vs->fau.total_count * 2;
   const struct {
      bool used;
      unsigned word;
      struct cs_index value;
   } sysvals[] = {
      {shader_uses_sysval(vs, graphics, vs.first_vertex),
       shader_remapped_sysval_offset(vs, sysval_offset(graphics, vs.first_vertex)) / 4,
       cs_sr_reg32(b, IDVS, VERTEX_OFFSET)},
      {shader_uses_sysval(vs, graphics, vs.base_instance),
       shader_remapped_sysval_offset(vs, sysval_offset(graphics, vs.base_instance)) / 4,
       cs_sr_reg32(b, IDVS, INSTANCE_OFFSET)},
   };

   for (unsigned first = 0; first < words; first += G2_IND_FAU_WORDS) {
      const unsigned count = MIN2(words - first, G2_IND_FAU_WORDS);

      if (words > G2_IND_FAU_WORDS)
         g2_indirect_fau_ls(b, src, first, count, true);
      for (unsigned i = 0; i < ARRAY_SIZE(sysvals); i++) {
         if (sysvals[i].used && sysvals[i].word >= first && sysvals[i].word < first + count)
            cs_move_reg32(b, cs_scratch_reg32(b, G2_IND_FAU_REG + sysvals[i].word - first),
                          sysvals[i].value);
      }
      g2_indirect_fau_ls(b, dst, first, count, false);
      /* The next loads and the next draw write these registers. */
      cs_flush_stores(b);
   }
}
#endif

static void
launch_indirect_draw(struct panvk_cmd_buffer *cmdbuf,
                     const struct panvk_draw_info *draw)
{
   const struct cs_tracing_ctx *tracing_ctx =
      &cmdbuf->state.cs[PANVK_SUBQUEUE_VERTEX_TILER].tracing;
   const struct panvk_shader_variant *vs = get_hw_vs(cmdbuf);
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   struct mali_primitive_flags_packed flags_override =
      get_tiler_flags_override(draw);

   uint32_t vs_res_table_size =
      panvk_shader_res_table_count(&cmdbuf->state.gfx.vs.desc) *
      pan_size(RESOURCE);
   bool patch_faus = shader_uses_sysval(vs, graphics, vs.first_vertex) ||
                     shader_uses_sysval(vs, graphics, vs.base_instance);
   struct cs_index draw_params_addr = cs_scratch_reg64(b, 0);
   struct cs_index draw_count = cs_scratch_reg32(b, 6);
   struct cs_index max_draw_count = cs_scratch_reg32(b, 7);
   struct cs_index draw_id = cs_scratch_reg32(b, 7);
   struct cs_index idvs_count_reg = cs_scratch_reg32(b, 8);
   struct cs_index idvs_count_reg_tmp = cs_scratch_reg32(b, 9);
   struct cs_index vs_fau_addr = cs_scratch_reg64(b, 10);
   struct cs_index tiler_ctx_addr_tmp = cs_scratch_reg64(b, 12);
   struct cs_index tracing_scratch_regs = cs_scratch_reg_tuple(b, 14, 4);
   struct cs_index tiler_ctx_addr = cs_sr_reg64(b, IDVS, TILER_CTX);
   uint32_t vs_fau_count = vs->fau.total_count;

   uint32_t idvs_count = DIV_ROUND_UP(cmdbuf->state.gfx.render.layer_count,
                                      MAX_LAYERS_PER_TILER_DESC);
   bool dynamic_idvs_count = false;

   if (idvs_count == 0 && inherits_render_ctx(cmdbuf)) {
      /* The layer count is not part of inherited render state */
#if PAN_ARCH >= 14
      /* All layers always fit in one TD on v14+ */
      idvs_count = 1;
#else
      dynamic_idvs_count = true;
      cs_add_imm64(b, tiler_ctx_addr_tmp, tiler_ctx_addr, 0);
      cs_load32_to(b, idvs_count_reg_tmp, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context,
                            render.td_count));
#endif
   }

   if (draw->indirect.count_buffer_dev_addr) {
      cs_move32_to(b, max_draw_count, draw->indirect.draw_count);
      cs_move64_to(b, draw_params_addr, draw->indirect.count_buffer_dev_addr);
      cs_load32_to(b, draw_count, draw_params_addr, 0);
      cs_umin32(b, draw_count, draw_count, max_draw_count);
   } else {
      cs_move32_to(b, draw_count, draw->indirect.draw_count);
   }

   if (patch_faus)
      cs_move64_to(b, vs_fau_addr, cmdbuf->state.gfx.vs.push_uniforms);

#if PAN_ARCH == 15
   /* Not needed after the loads of the draw count. */
   struct cs_index fau_src = cs_scratch_reg64(b, 12);
   const bool copy_faus = patch_faus && g2_indirect_fau(draw);
   const bool skip_empty =
      draw->indirect.draw_count > 1 && !cmdbuf->state.gfx.poly.last &&
      !cmdbuf->state.gfx.xfb.active && !cmdbuf->state.gfx.occlusion_query.syncobj &&
      panvk_g2_live(PANVK_G2_LIVE_INDIRECT_SKIP_EMPTY,
                    debug_get_option_g2_indirect_skip_empty()) == 1;
   if (copy_faus) {
      /* Only the GPU writes them. This pool keeps its big buffers for the next recording. */
      const uint64_t faus =
         panvk_cmd_alloc_dev_mem(cmdbuf, tls,
                                 (uint64_t)vs_fau_count * sizeof(uint64_t) *
                                    draw->indirect.draw_count,
                                 sizeof(uint64_t)).gpu;
      if (!faus)
         return;

      cs_move64_to(b, fau_src, cmdbuf->state.gfx.vs.push_uniforms);
      cs_move64_to(b, vs_fau_addr, faus);
      cs_update_vt_ctx(b)
         cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_FAU), faus | ((uint64_t)vs_fau_count << 56));
      if (vs_fau_count * 2 <= G2_IND_FAU_WORDS) {
         g2_indirect_fau_ls(b, fau_src, 0, vs_fau_count * 2, true);
         cs_flush_loads(b);
      }
   }
#endif

   cs_move64_to(b, draw_params_addr, draw->indirect.buffer_dev_addr);
   cs_move32_to(b, draw_id, 0);

   panvk_cond_render(cmdbuf, b)
      cs_while(b, MALI_CS_CONDITION_GREATER, draw_count)
   {
      cs_update_vt_ctx(b) {
         cs_move32_to(b, cs_sr_reg32(b, IDVS, GLOBAL_ATTRIBUTE_OFFSET), 0);
         /* Load SR33-37 from indirect buffer. */
         unsigned reg_mask = draw->index.index_size ? 0b11111 : 0b11011;
         cs_load_to(b, cs_sr_reg_tuple(b, IDVS, INDEX_COUNT, 5),
                    draw_params_addr, reg_mask, 0);
      }

#if PAN_ARCH == 15
      /* GPU culling can leave zero instances anywhere in a multi-draw.
       * Test the freshly loaded SR, keeping DrawID and all per-draw
       * addresses in step even for skipped records.
       */
      struct cs_if_else nonempty;
      if (skip_empty)
         cs_if_start(b, &nonempty, MALI_CS_CONDITION_NEQUAL,
                     cs_sr_reg32(b, IDVS, INSTANCE_COUNT));

      if (copy_faus) {
         g2_indirect_fau_copy(b, vs, fau_src, vs_fau_addr);
      } else
#endif
      if (patch_faus) {
         if (shader_uses_sysval(vs, graphics, vs.first_vertex)) {
            cs_store32(b, cs_sr_reg32(b, IDVS, VERTEX_OFFSET), vs_fau_addr,
                       shader_remapped_sysval_offset(
                          vs, sysval_offset(graphics, vs.first_vertex)));
         }

         if (shader_uses_sysval(vs, graphics, vs.base_instance)) {
            cs_store32(b, cs_sr_reg32(b, IDVS, INSTANCE_OFFSET), vs_fau_addr,
                       shader_remapped_sysval_offset(
                          vs, sysval_offset(graphics, vs.base_instance)));
         }

         cs_flush_stores(b);
      }

      /* NIR expects zero-based instance ID, but even if it did have an
       * intrinsic to load the absolute instance ID, we'd want to keep it
       * zero-based to work around Mali's limitation on non-zero firstInstance
       * when a instance divisor is used.
       */
      cs_update_vt_ctx(b)
         cs_move32_to(b, cs_sr_reg32(b, IDVS, INSTANCE_OFFSET), 0);

      if (idvs_count > 1 || dynamic_idvs_count) {
         if (dynamic_idvs_count) {
            cs_add_imm32(b, idvs_count_reg, idvs_count_reg_tmp, 0);
         } else {
            cs_move32_to(b, idvs_count_reg, idvs_count);
         }

         cs_while(b, MALI_CS_CONDITION_GREATER, idvs_count_reg) {
#if PAN_ARCH >= 12
            cs_trace_run_idvs2(b, tracing_ctx, tracing_scratch_regs,
                               flags_override.opaque[0], true, draw_id,
                               PANVK_IDVS_SHADING_MODE);
#else
            cs_trace_run_idvs(
               b, tracing_ctx, tracing_scratch_regs, flags_override.opaque[0],
               true, cs_shader_res_sel(0, 0, 1, 0),
               cs_shader_res_sel(2, 2, 2, 0), draw_id);
#endif

            cs_add_imm32(b, idvs_count_reg, idvs_count_reg, -1);
            cs_update_vt_ctx(b) {
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                            pan_size(TILER_CONTEXT));
            }
         }

         cs_update_vt_ctx(b) {
            if (dynamic_idvs_count)
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr_tmp, 0);
            else
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                            -(idvs_count * pan_size(TILER_CONTEXT)));
         }
      } else {
#if PAN_ARCH >= 12
         cs_trace_run_idvs2(b, tracing_ctx, tracing_scratch_regs,
                            flags_override.opaque[0], true, draw_id,
                            PANVK_IDVS_SHADING_MODE);
#else
         cs_trace_run_idvs(
            b, tracing_ctx, tracing_scratch_regs, flags_override.opaque[0],
            true, cs_shader_res_sel(0, 0, 1, 0),
            cs_shader_res_sel(2, 2, 2, 0), draw_id);
#endif
      }

#if PAN_ARCH == 15
      if (skip_empty)
         cs_if_end(b, &nonempty);
#endif
      cs_add_imm32(b, draw_count, draw_count, -1);
      cs_add_imm32(b, draw_id, draw_id, 1);
      cs_add_imm64(b, draw_params_addr, draw_params_addr,
                   draw->indirect.stride);

      if (patch_faus) {
         cs_add_imm64(b, vs_fau_addr, vs_fau_addr,
                      vs_fau_count * sizeof(uint64_t));
         cs_update_vt_ctx(b) {
            cs_add_imm64(b, cs_sr_reg64(b, IDVS, VERTEX_FAU),
                         cs_sr_reg64(b, IDVS, VERTEX_FAU),
                         vs_fau_count * sizeof(uint64_t));
         }

      }

      /* If we patched the VS attributes, we need to re-emit them per-draw */
      if (cmdbuf->state.gfx.vs.desc_repeat_count) {
         cs_update_vt_ctx(b) {
            cs_add_imm64(b, cs_sr_reg64(b, IDVS, VERTEX_SRT),
                         cs_sr_reg64(b, IDVS, VERTEX_SRT), vs_res_table_size);
         }
      }
   }
}

#if PAN_ARCH == 15
/* Diagnostics: a draw waits for subqueue x because [lo, hi), which it reads, lies in w. Every
 * 256th such wait is logged with the entry of w it hit (trackhit lines). No cap: set
 * PANVK_G2_TRACE_AFTER_S so loading does not fill the log. */
static void
g2_track_diag_hit(const struct g2_ranges *w, unsigned x, unsigned why, uint64_t lo, uint64_t hi,
                  int set, int index)
{
   static unsigned n;
   const unsigned k = __atomic_fetch_add(&n, 1, __ATOMIC_RELAXED);

   if (k % 256)
      return;
   for (uint32_t e = 0; e < w->count; e++) {
      if (lo < w->r[e].hi && hi > w->r[e].lo) {
         panvk_g2_trace("trackhit x=%u why=%u n=%u use=%d/%d lo=%" PRIx64 " size=%" PRIu64
                        " hit=%" PRIx64 " hitsize=%" PRIu64,
                        x, why, w->count, set, index, lo, hi - lo, w->r[e].lo,
                        w->r[e].hi - w->r[e].lo);
         return;
      }
   }
}

static void
g2_track_diag_vs(const struct g2_ranges *w, unsigned x, const struct panvk_descriptor_state *ds,
                 const struct panvk_g2_mem_info *m)
{
   for (uint32_t k = 0; k < m->count; k++) {
      const struct panvk_g2_mem_use *u = &m->use[k];

      for (uint32_t e = 0; e < u->count; e++) {
         uint64_t lo, hi;

         if (g2_track_use_range(ds, u, e, &lo, &hi) && g2_ranges_hit(w, lo, hi)) {
            g2_track_diag_hit(w, x, PANVK_G2_TRACK_VS_READ, lo, hi, u->set | (u->dyn << 7),
                              u->index + e);
            return;
         }
      }
   }
}

/* The buffers a draw touches, looked up in its descriptors once: the checks and lists of
 * g2_track_draw() all go through this. In order: [0, vs) the vertex shader, [vs, promo) what the
 * command stream copies for the fragment shader when it reaches the draw, [promo, vb) vertex
 * buffers, [vb, ib) the index buffer, [ib, ind) the arguments of an indirect draw, [ind, count)
 * the fragment shader. */
#define G2_DRAW_MEMS 192
struct g2_draw_mem {
   uint32_t vs, promo, vb, ib, ind, count;
   /* Something the vertex/tiler half reads is not listed, something the fragment shader touches,
    * and whether it is written. */
   bool vs_unknown, vs_unknown_w, fs_unknown, fs_unknown_w;
   struct {
      uint64_t lo, hi;
      /* For vertex buffers: the binding. */
      uint32_t binding;
      bool write;
   } r[G2_DRAW_MEMS];
};

static inline bool
g2_draw_mem_add(struct g2_draw_mem *d, uint64_t lo, uint64_t hi, bool write)
{
   if (hi <= lo)
      return true;
   if (d->count == G2_DRAW_MEMS)
      return false;
   d->r[d->count].lo = lo;
   d->r[d->count].hi = hi;
   d->r[d->count].binding = 0;
   d->r[d->count++].write = write;
   return true;
}

static inline void
g2_draw_mem_shader(struct g2_draw_mem *d, const struct panvk_descriptor_state *ds,
                   const struct panvk_g2_mem_info *m, bool *unknown, bool *unknown_w)
{
   for (uint32_t k = 0; k < m->count; k++) {
      const struct panvk_g2_mem_use *u = &m->use[k];

      for (uint32_t e = 0; e < u->count; e++) {
         uint64_t lo, hi;

         if (!g2_track_use_range(ds, u, e, &lo, &hi) || !g2_draw_mem_add(d, lo, hi, u->write)) {
            *unknown = true;
            *unknown_w |= u->write;
         }
      }
   }
}

static void
g2_draw_mem_fill(struct g2_draw_mem *d, struct panvk_cmd_buffer *cmdbuf,
                 const struct panvk_draw_info *draw, const struct panvk_shader *fs)
{
   const struct panvk_descriptor_state *ds = &cmdbuf->state.gfx.desc_state;
   bool ok = true;

   d->count = 0;
   d->vs_unknown = d->vs_unknown_w = d->fs_unknown = d->fs_unknown_w = false;
   g2_draw_mem_shader(d, ds, &cmdbuf->state.gfx.vs.shader->desc_info.g2_mem, &d->vs_unknown,
                      &d->vs_unknown_w);
   d->vs = d->count;

   const struct panvk_shader_variant *fs_var = panvk_shader_only_variant(fs);
   for (uint32_t k = 0; fs_var && k < fs_var->fau.promo_count; k++) {
      const struct panvk_g2_promo_run *run = &fs_var->fau.promo[k];
      unsigned words;
      const uint64_t addr = g2_promo_run_src_ds(cmdbuf, ds, run, &words);

      if (words)
         ok &= g2_draw_mem_add(d, addr + run->src_off, addr + run->src_off + words * 4, false);
   }
   /* The VT subqueue fetches these fragment uniforms before shading. The
    * GPU selects the column range, so track the entire bound buffer here.
    */
   if (fs_var && fs_var->fau.indexed.stride) {
      uint64_t size;
      const uint64_t addr = g2_ubo_source(ds, &fs_var->fau.indexed.buffer, &size);
      ok &= addr && size <= UINT64_MAX - addr && g2_draw_mem_add(d, addr, addr + size, false);
   }
   d->promo = d->count;

   const struct vk_vertex_input_state *vi = cmdbuf->vk.dynamic_graphics_state.vi;
   uint32_t bindings = vi->bindings_valid;
   if (bindings & (bindings - 1)) {
      const uint32_t read = cmdbuf->state.gfx.vi.attribs_read;
      if (vi->attributes_valid & ~read)
         bindings &= g2_used_vbs(cmdbuf);
   }
   u_foreach_bit(i, bindings) {
      if (i >= cmdbuf->state.gfx.vb.count)
         continue;
      const struct panvk_attrib_buf *vb = &cmdbuf->state.gfx.vb.bufs[i];
      const uint32_t n = d->count;

      ok &= g2_draw_mem_add(d, vb->address, vb->address + vb->size, false);
      if (d->count > n)
         d->r[n].binding = i;
   }
   d->vb = d->count;
   if (draw->index.index_size)
      ok &= g2_draw_mem_add(d, draw->index.buffer_dev_addr,
                            draw->index.buffer_dev_addr + draw->index.buffer_size, false);
   d->ib = d->count;
   if (draw->indirect.buffer_dev_addr) {
      ok &= g2_draw_mem_add(d, draw->indirect.buffer_dev_addr,
                            draw->indirect.buffer_dev_addr +
                               (uint64_t)draw->indirect.draw_count * draw->indirect.stride + 20,
                            false);
      if (draw->indirect.count_buffer_dev_addr)
         ok &= g2_draw_mem_add(d, draw->indirect.count_buffer_dev_addr,
                               draw->indirect.count_buffer_dev_addr + 4, false);
   }
   d->ind = d->count;
   /* Too many to list: as good as a vertex shader that may read anything. */
   d->vs_unknown |= !ok;

   if (fs)
      g2_draw_mem_shader(d, ds, &fs->desc_info.g2_mem, &d->fs_unknown, &d->fs_unknown_w);
}

/* What a shader of the draw writes goes to w, all it touches to a: g2_track_add_shader(). */
static void
g2_draw_mem_track(struct g2_ranges *w, struct g2_ranges *a, const struct g2_draw_mem *d, bool fs,
                  const struct panvk_g2_mem_info *m)
{
   const uint32_t end = fs ? d->count : d->vs;

   if (!m->valid || m->unknown_w || (fs ? d->fs_unknown_w : d->vs_unknown_w))
      w->all = true;
   if (!m->valid || m->unknown_w || m->unknown_r || m->global_r ||
       (fs ? d->fs_unknown : d->vs_unknown))
      a->all = true;
   for (uint32_t k = fs ? d->ind : 0; k < end; k++) {
      g2_ranges_add(a, d->r[k].lo, d->r[k].hi);
      if (d->r[k].write)
         g2_ranges_add(w, d->r[k].lo, d->r[k].hi);
   }
}

/* Adds the buffers the vertex/tiler half of a draw reads to r: the same list g2_track_draw_needs()
 * goes through, but for what a vertex shader reads through device addresses. False: something is
 * not known. */
static bool
g2_track_vt_reads(struct panvk_cmd_buffer *cmdbuf, const struct g2_draw_mem *d,
                  struct g2_ranges *r, uint32_t first)
{
   if (cmdbuf->state.cond_render.enabled || d->vs_unknown)
      return false;
   for (uint32_t k = first; k < d->ind; k++)
      g2_ranges_add(r, d->r[k].lo, d->r[k].hi);
   return true;
}

/* PANVK_G2_VT_TRACK bit 10: the buffers the vertex/tiler half of a draw reads, recorded while it
 * has not waited for all earlier work yet (g2_track_early()): the same list g2_track_draw_needs()
 * goes through. Past G2_EARLY_R_DRAWS draws a command buffer counts as reading all buffers. */
#define G2_EARLY_R_DRAWS 1024
static void
g2_track_early_reads(struct panvk_cmd_buffer *cmdbuf, const struct g2_draw_mem *d)
{
   struct g2_track *t = &cmdbuf->state.g2_track;

   if (t->early_r_all)
      return;
   if (++t->early_r_draws > G2_EARLY_R_DRAWS || !g2_track_vt_reads(cmdbuf, d, &t->early_r, 0))
      t->early_r_all = true;
   else
      t->early_global |= cmdbuf->state.gfx.vs.shader->desc_info.g2_mem.global_r;
}

/* PANVK_G2_VT_TRACK bit 11: v15 shades varyings late (PANVK_IDVS_SHADING_MODE deferred), when
 * the fragment subqueue gets to the draw, and that fetches the vertex attributes again. What the
 * vertex shader and its vertex and index buffers touch counts with the fragment work, so a copy
 * does not go ahead of it into memory a draw still reads. */
static void
g2_track_frag_vertex(struct panvk_cmd_buffer *cmdbuf, const struct g2_draw_mem *d, bool ahead)
{
   struct g2_track *t = &cmdbuf->state.g2_track;
   const struct panvk_g2_mem_info *m = &cmdbuf->state.gfx.vs.shader->desc_info.g2_mem;

   /* Bit 12: a dispatch may go ahead of the vertex/tiler work, too, when the wait on the fragment
    * subqueue is the only one for it (cf_for_vt), so all that reads is listed. */
   if (ahead) {
      g2_draw_mem_track(&t->cw[1], &t->cp[1], d, false, m);
      if (!g2_track_vt_reads(cmdbuf, d, &t->cp[1], d->vs) || cmdbuf->state.gfx.poly.last)
         t->cp[1].all = true;
      t->ci_unknown[1] |= !g2_track_image_reads(to_panvk_device(cmdbuf->vk.base.device),
                                                &cmdbuf->g2_view_cache, &t->cp[1],
                                                &cmdbuf->state.gfx.desc_state, m);
   }
   if (cmdbuf->state.g2_idvs_early) {
      panvk_g2_rec_stat(PANVK_G2_REC_IDVS_EARLY);
      return;
   }
   g2_draw_mem_track(&t->cw[1], &t->cv[1], d, false, m);
   for (uint32_t k = d->promo; k < d->ib; k++)
      g2_ranges_add(&t->cv[1], d->r[k].lo, d->r[k].hi);
}

/* Bit 12: the images the fragment shader of a draw samples. */
static void
g2_track_frag_images(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader *fs)
{
   struct g2_track *t = &cmdbuf->state.g2_track;

   t->ci_unknown[1] |= !g2_track_image_reads(to_panvk_device(cmdbuf->vk.base.device),
                                             &cmdbuf->g2_view_cache, &t->ca[1],
                                             &cmdbuf->state.gfx.desc_state,
                                             &fs->desc_info.g2_mem);
}

/* PANVK_G2_VT_ASYNC: the vertex shader of a draw may write memory. What earlier draws did with it
 * comes first, and barriers no longer let the vertex/tiler subqueue go on until it has waited for
 * this. */
static void
g2_vt_async_draw(struct panvk_cmd_buffer *cmdbuf, unsigned async_flags)
{
   struct g2_track *t = &cmdbuf->state.g2_track;

   if (t->vt_open && !(async_flags & 2))
      cs_wait_slots(&cmdbuf->state.cs[PANVK_SUBQUEUE_VERTEX_TILER].builder,
                    to_panvk_device(cmdbuf->vk.base.device)->csf.sb.all_iters_mask);
   t->vt_open = false;
   t->vt_wrote = true;
}

/* PANVK_G2_VT_ASYNC bit 2: what the vertex/tiler half of a draw reads, for the copies behind it.
 * After a vertex shader that writes memory they all wait: a copy may also read what it wrote. */
static void
g2_track_vertex(struct panvk_cmd_buffer *cmdbuf, const struct g2_draw_mem *d, bool ahead)
{
   struct g2_ranges *r = &cmdbuf->state.g2_track.vr[1];
   const struct panvk_g2_mem_info *m = &cmdbuf->state.gfx.vs.shader->desc_info.g2_mem;
   const struct panvk_shader_variant *vs = panvk_shader_hw_variant(cmdbuf->state.gfx.vs.shader);

   if (r->all)
      return;
   if (vs->info.writes_global || !cmdbuf->state.gfx.vs.shader->desc_info.g2_no_buffer_writes ||
       m->unknown_r || m->global_r || m->img_unknown ||
       (!ahead && (m->img_count || vs->info.reads_images)) || cmdbuf->state.uses_poly_heap ||
       !g2_track_vt_reads(cmdbuf, d, r, 0) ||
       (ahead && !g2_track_image_reads(to_panvk_device(cmdbuf->vk.base.device),
                                       &cmdbuf->g2_view_cache, r, &cmdbuf->state.gfx.desc_state, m)))
      r->all = true;
}

/* PANVK_G2_VT_TRACK: whether the vertex/tiler half of this draw has to wait for what subqueue x
 * did before the last barrier. */
static enum panvk_g2_track_why
g2_track_draw_needs(struct panvk_cmd_buffer *cmdbuf, const struct g2_draw_mem *d,
                    const struct panvk_shader_variant *vs, unsigned x, unsigned opts)
{
   struct g2_track *t = &cmdbuf->state.g2_track;
   struct g2_ranges *w = &t->w[x][0];
   /* What render passes write has no list of its own for reads. */
   const struct g2_ranges *a = x ? &t->a[x][0] : w;
   const struct panvk_descriptor_state *ds = &cmdbuf->state.gfx.desc_state;

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   if ((vs->info.reads_images && !(opts & (16 | 32))) || cmdbuf->state.cond_render.enabled)
      return PANVK_G2_TRACK_TEX;
   /* What a geometry or tessellation shader touches is not looked at. */
   if (cmdbuf->state.gfx.poly.last)
      return PANVK_G2_TRACK_UNKNOWN;
   if (w->all || g2_track_aliased(dev))
      return PANVK_G2_TRACK_UNKNOWN;
   /* What earlier vertex shaders read is not listed, and the fragment subqueue may still shade
    * varyings with it (g2_track_frag_vertex()). Any wait left may stand for that: a vertex shader
    * that writes memory takes them all. */
   if (x == PANVK_SUBQUEUE_FRAGMENT && !cmdbuf->state.gfx.vs.shader->desc_info.g2_no_buffer_writes)
      return PANVK_G2_TRACK_VS_WRITE;
   if (vs->info.reads_images && !(opts & 16) &&
       g2_track_image_hits(dev, &cmdbuf->g2_view_cache, w, ds,
                           &cmdbuf->state.gfx.vs.shader->desc_info.g2_mem))
      return PANVK_G2_TRACK_TEX;

   /* What the vertex shader reads against w, what it writes against a as well. */
   const struct panvk_g2_mem_info *m = &cmdbuf->state.gfx.vs.shader->desc_info.g2_mem;
   const bool any_w = !g2_ranges_empty(w), any_a = !g2_ranges_empty(a);
   if (!any_w && !any_a)
      return PANVK_G2_TRACK_NONE;
   if (!m->valid || d->vs_unknown || (m->unknown_r && any_w) || (m->unknown_w && any_a))
      return PANVK_G2_TRACK_SHADER;
   if (m->global_r && any_w && (!(opts & 128) || g2_ranges_hit_bufs(dev, w, 1)))
      return PANVK_G2_TRACK_SHADER;
   for (uint32_t k = 0; k < d->vs; k++) {
      if (g2_ranges_hit(w, d->r[k].lo, d->r[k].hi)) {
         if (d->r[k].write)
            return PANVK_G2_TRACK_VS_WRITE;
         if (panvk_g2_diagnostics)
            g2_track_diag_vs(w, x, ds, m);
         return PANVK_G2_TRACK_VS_READ;
      }
      if (d->r[k].write && g2_ranges_hit(a, d->r[k].lo, d->r[k].hi))
         return PANVK_G2_TRACK_VS_WRITE;
   }
   if (!any_w)
      return PANVK_G2_TRACK_NONE;

   for (uint32_t k = d->vs; k < d->ind; k++) {
      if (!g2_ranges_hit(w, d->r[k].lo, d->r[k].hi))
         continue;
      if (k < d->promo)
         return PANVK_G2_TRACK_FS_READ;
      if (k < d->vb) {
         if (panvk_g2_diagnostics)
            g2_track_diag_hit(w, x, PANVK_G2_TRACK_VB, d->r[k].lo, d->r[k].hi, -1,
                              d->r[k].binding);
         return PANVK_G2_TRACK_VB;
      }
      return k < d->ib ? PANVK_G2_TRACK_IB : PANVK_G2_TRACK_INDIRECT;
   }
   return PANVK_G2_TRACK_NONE;
}

static inline bool
g2_no_buffer_access(const struct panvk_g2_mem_info *m)
{
   return m->valid && !m->count && !m->unknown_r && !m->unknown_w && !m->global_r;
}

static void
g2_track_draw_accesses(struct panvk_cmd_buffer *cmdbuf, const struct g2_draw_mem *d,
                       const struct panvk_shader *fs, unsigned opts, unsigned async_flags)
{
   struct g2_track *t = &cmdbuf->state.g2_track;
   const bool ahead = opts & 4096;

   if (fs) {
      const struct panvk_g2_mem_info *m = &fs->desc_info.g2_mem;
      if (!g2_no_buffer_access(m)) {
         g2_draw_mem_track(&t->w[PANVK_SUBQUEUE_FRAGMENT][1], &t->a[PANVK_SUBQUEUE_FRAGMENT][1],
                           d, true, m);
         if (opts & 2048)
            g2_draw_mem_track(&t->cw[1], &t->ca[1], d, true, m);
      }
      if (ahead && (!m->valid || m->img_unknown || m->img_count))
         g2_track_frag_images(cmdbuf, fs);
   }
   t->vt_new = true;
   const struct panvk_g2_mem_info *m = &cmdbuf->state.gfx.vs.shader->desc_info.g2_mem;
   const struct panvk_shader_variant *vs = panvk_shader_hw_variant(cmdbuf->state.gfx.vs.shader);
   if (d->ind == d->promo && !d->vs_unknown && g2_no_buffer_access(m) &&
       !m->img_unknown && !m->img_count &&
       !vs->info.writes_global && !vs->info.reads_images && !cmdbuf->state.cond_render.enabled &&
       !cmdbuf->state.gfx.poly.last && !cmdbuf->state.uses_poly_heap && !panvk_g2_diagnostics) {
      for (uint32_t k = 0; k < d->promo; k++) {
         if (ahead && (opts & 2048))
            g2_ranges_add(&t->cp[1], d->r[k].lo, d->r[k].hi);
         if (async_flags & 4)
            g2_ranges_add(&t->vr[1], d->r[k].lo, d->r[k].hi);
      }
      return;
   }

   if (opts & 2048)
      g2_track_frag_vertex(cmdbuf, d, ahead);
   if (async_flags & 4)
      g2_track_vertex(cmdbuf, d, ahead);
}

/* Returns the subqueues the vertex/tiler subqueue has to wait for before the draw: 0, all of them
 * (~0), or with bit 11 the compute subqueue alone when only what it wrote is in the way. */
static uint32_t
g2_track_draw(struct panvk_cmd_buffer *cmdbuf, const struct panvk_draw_info *draw,
              const struct panvk_shader_variant *vs, const struct panvk_shader *fs,
              unsigned opts, unsigned async_flags)
{
   struct g2_track *t = &cmdbuf->state.g2_track;
   /* A barrier can also leave a wait on a subqueue it does not name: what a source it does name had
    * itself waited for (g2_quiet_prepare()). */
   const uint32_t pend = t->pend | cmdbuf->state.g2_lazy.mask[PANVK_SUBQUEUE_VERTEX_TILER];
   uint32_t need = 0;
   struct g2_draw_mem d;

   g2_draw_mem_fill(&d, cmdbuf, draw, fs);
   for (uint32_t x = 0; pend && x < PANVK_SUBQUEUE_COUNT; x++) {
      const enum panvk_g2_track_why why = g2_track_draw_needs(cmdbuf, &d, vs, x, opts);

      if (why == PANVK_G2_TRACK_NONE) {
         panvk_g2_rec_stat(PANVK_G2_REC_TRACK_PASS);
         continue;
      }
      /* Images written by render passes count with the fragment subqueue. */
      panvk_g2_rec_stat((x == PANVK_SUBQUEUE_COMPUTE ? PANVK_G2_REC_TRACK_C
                                                     : PANVK_G2_REC_TRACK_F) + why);
      need |= x == PANVK_SUBQUEUE_COMPUTE ? BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE) : ~0u;
      if (need == ~0u && !panvk_g2_diagnostics)
         break;
   }
   /* Bit 11: a wait on the compute subqueue alone leaves a deferred one on the fragment subqueue
    * for a later draw. The fragment work stays listed; what the compute work waited for in
    * between only makes those lists larger than needed. */
   if (need == BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE) && (opts & 2048) && !t->c_through) {
      g2_track_settle_some(t, need);
      panvk_g2_rec_stat(PANVK_G2_REC_CF_VT_COMPUTE);
   } else if (need) {
      need = ~0u;
      g2_track_settle(t);
   }
   /* The wait, if any, comes before the draw and is for everything still pending in need. */
   if (t->open & ~(cmdbuf->state.g2_lazy.mask[PANVK_SUBQUEUE_VERTEX_TILER] & need)) {
      g2_track_early(to_panvk_device(cmdbuf->vk.base.device), &cmdbuf->g2_view_cache, t,
                     &cmdbuf->state.gfx.desc_state, &cmdbuf->state.gfx.vs.shader->desc_info,
                     vs->info.reads_images);
      if (opts & 1024)
         g2_track_early_reads(cmdbuf, &d);
   }

   g2_track_draw_accesses(cmdbuf, &d, fs, opts, async_flags);
   if (unlikely(cmdbuf->state.gfx.poly.last)) {
      t->cv[1].all = t->vr[1].all = true;
      if (t->open)
         t->early_all |= G2_EARLY_SHADER;
   }
   if (fs && cmdbuf->state.g2_merge.cand &&
       g2_track_image_hits(to_panvk_device(cmdbuf->vk.base.device), &cmdbuf->g2_view_cache,
                           &cmdbuf->state.g2_merge.att,
                           &cmdbuf->state.gfx.desc_state, &fs->desc_info.g2_mem))
      cmdbuf->state.g2_merge.in_why |= BITFIELD_BIT(PANVK_G2_MERGE_IN_TEX);
   if (fs && panvk_g2_diagnostics) {
      /* Every 256th buffer a fragment shader writes (trackfsw lines), with the shader and how
       * many fragment-shaded draws came before it. */
      static unsigned n, draws;
      const struct panvk_g2_mem_info *m = &fs->desc_info.g2_mem;
      const unsigned d = __atomic_fetch_add(&draws, 1, __ATOMIC_RELAXED);

      for (uint32_t k = 0; k < m->count; k++) {
         const struct panvk_g2_mem_use *u = &m->use[k];
         uint64_t lo, hi;

         if (!u->write || !g2_track_use_range(&cmdbuf->state.gfx.desc_state, u, 0, &lo, &hi))
            continue;
         const unsigned c = __atomic_fetch_add(&n, 1, __ATOMIC_RELAXED);
         if (c % 256 == 0)
            panvk_g2_trace("trackfsw use=%d/%d count=%u lo=%" PRIx64 " size=%" PRIu64
                           " n=%u fs=%" PRIxPTR " draws=%u", u->set | (u->dyn << 7), u->index,
                           u->count, lo, hi - lo, t->w[PANVK_SUBQUEUE_FRAGMENT][1].count,
                           (uintptr_t)fs, d);
      }
   }
   return need;
}

/* Diagnostics: pass merging, count only (2.70 §49). What a render pass has to share with the one
 * ended before it to go on with it: attachments, area, layers, views, what is stored and
 * resolved. clears: it clears an attachment, which going on would not do. */
static uint64_t
g2_merge_key(const VkRenderingInfo *info, bool *clears)
{
   uint64_t h = 0xcbf29ce484222325ull;
#define G2_MIX(v) (h = (h ^ (uint64_t)(v)) * 0x100000001b3ull)

   G2_MIX(info->renderArea.offset.x);
   G2_MIX(info->renderArea.offset.y);
   G2_MIX(info->renderArea.extent.width);
   G2_MIX(info->renderArea.extent.height);
   G2_MIX(info->layerCount);
   G2_MIX(info->viewMask);
   G2_MIX(info->colorAttachmentCount);
   *clears = false;
   for (uint32_t i = 0; i < info->colorAttachmentCount + 2; i++) {
      const VkRenderingAttachmentInfo *att =
         i < info->colorAttachmentCount ? &info->pColorAttachments[i]
         : i == info->colorAttachmentCount ? info->pDepthAttachment
                                           : info->pStencilAttachment;

      if (!att || att->imageView == VK_NULL_HANDLE) {
         G2_MIX(0);
         continue;
      }
      G2_MIX((uintptr_t)att->imageView);
      G2_MIX(att->storeOp);
      G2_MIX(att->resolveMode);
      G2_MIX((uintptr_t)att->resolveImageView);
      *clears |= att->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
   }
#undef G2_MIX
   return h | 1;
}

static void
g2_merge_begin(struct panvk_cmd_buffer *cmdbuf, const VkRenderingInfo *info)
{
   __typeof__(cmdbuf->state.g2_merge) *m = &cmdbuf->state.g2_merge;
   const bool held = m->held;
   bool clears;

   m->held = m->cand = false;
   m->in_why = 0;
   if (cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
       (info->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT))) {
      m->key = 0;
      return;
   }

   const uint64_t key = g2_merge_key(info, &clears);
   if (!held) {
      panvk_g2_rec_stat(PANVK_G2_REC_MERGE_WHY + PANVK_G2_MERGE_FIRST);
   } else if (key != m->key || clears) {
      panvk_g2_rec_stat(PANVK_G2_REC_MERGE_WHY + PANVK_G2_MERGE_KEY);
   } else {
      const unsigned bin =
         (m->why & BITFIELD_BIT(PANVK_G2_MERGE_WAIT_VT) ? 1 : 0) |
         (m->why & BITFIELD_BIT(PANVK_G2_MERGE_WAIT_CS) ? 2 : 0) |
         (m->why & (BITFIELD_BIT(PANVK_G2_MERGE_EVSET) | BITFIELD_BIT(PANVK_G2_MERGE_EVWAIT) |
                    BITFIELD_BIT(PANVK_G2_MERGE_QUERY) | BITFIELD_BIT(PANVK_G2_MERGE_OTHER))
             ? 4 : 0);

      panvk_g2_rec_stat(PANVK_G2_REC_MERGE_HIST + bin);
      if (m->why) {
         u_foreach_bit(b, m->why)
            panvk_g2_rec_stat(PANVK_G2_REC_MERGE_WHY + b);
      } else {
         panvk_g2_rec_stat(PANVK_G2_REC_MERGE_OK);
      }
      m->cand = bin == 0;
   }
   m->why = 0;
   m->key = key;

   g2_ranges_clear(&m->att);
   for (uint32_t i = 0; m->cand && i < info->colorAttachmentCount + 2; i++) {
      const VkRenderingAttachmentInfo *att =
         i < info->colorAttachmentCount ? &info->pColorAttachments[i]
         : i == info->colorAttachmentCount ? info->pDepthAttachment
                                           : info->pStencilAttachment;
      VK_FROM_HANDLE(vk_image_view, view, att ? att->imageView : VK_NULL_HANDLE);

      if (!view)
         continue;
      const struct panvk_image *img = container_of(view->image, struct panvk_image, vk);
      for (uint32_t p = 0; p < img->plane_count; p++) {
         const struct pan_image_layout *layout = &img->planes[p].plane.layout;
         const uint64_t base = img->planes[p].plane.base;

         if (!base || img->sparse.device_address)
            m->att.all = true;
         else
            g2_ranges_add(&m->att, base, base + layout->slices[0].offset_B + layout->data_size_B);
      }
   }
}

/* held: the pass really ended here, so the next one could have gone on with it. */
static void
g2_merge_end(struct panvk_cmd_buffer *cmdbuf, bool held)
{
   __typeof__(cmdbuf->state.g2_merge) *m = &cmdbuf->state.g2_merge;

   u_foreach_bit(b, m->in_why)
      panvk_g2_rec_stat(PANVK_G2_REC_MERGE_WHY + b);
   if (m->cand && !m->in_why)
      panvk_g2_rec_stat(PANVK_G2_REC_MERGE_REAL);
   m->in_why = 0;
   m->cand = false;
   m->why = 0;
   m->held = held && m->key && cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY;
}

static void
g2_track_begin_rendering(struct panvk_cmd_buffer *cmdbuf, const VkRenderingInfo *info)
{
   for (uint32_t i = 0; i < info->colorAttachmentCount + 2; i++) {
      const VkRenderingAttachmentInfo *att =
         i < info->colorAttachmentCount ? &info->pColorAttachments[i]
         : i == info->colorAttachmentCount ? info->pDepthAttachment
                                           : info->pStencilAttachment;
      if (!att)
         continue;
      VK_FROM_HANDLE(vk_image_view, view, att->imageView);
      VK_FROM_HANDLE(vk_image_view, resolve, att->resolveImageView);
      if (view)
         g2_track_attachment(&cmdbuf->state.g2_track, view->image);
      if (resolve && att->resolveMode != VK_RESOLVE_MODE_NONE)
         g2_track_attachment(&cmdbuf->state.g2_track, resolve->image);
   }
}
#endif

#if PAN_ARCH == 15
/* g2_self: the attachments of a pass that begins, those it may sample. */
static void
g2_self_begin(struct panvk_cmd_buffer *cmdbuf, const VkRenderingInfo *info)
{
   __typeof__(cmdbuf->state.g2_self) *self = &cmdbuf->state.g2_self;
   const uint32_t n = info->colorAttachmentCount;

   if (!(info->flags & VK_RENDERING_RESUMING_BIT))
      self->read = 0;
   g2_ranges_clear(&self->att[0]);
   g2_ranges_clear(&self->att[1]);
   for (uint32_t i = 0; i < n + 2; i++) {
      const VkRenderingAttachmentInfo *att = i < n ? &info->pColorAttachments[i]
                                             : i == n ? info->pDepthAttachment
                                                      : info->pStencilAttachment;
      VK_FROM_HANDLE(vk_image_view, view, att ? att->imageView : VK_NULL_HANDLE);

      if (!view)
         continue;
      switch (att->imageLayout) {
      case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
      case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
      case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
      case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL:
      case VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL:
         continue;
      default:
         break;
      }

      const struct panvk_image *img = container_of(view->image, struct panvk_image, vk);
      struct g2_ranges *r = &self->att[i < n ? 0 : 1];
      for (uint32_t p = 0; p < img->plane_count; p++) {
         const struct pan_image_layout *layout = &img->planes[p].plane.layout;
         const uint64_t base = img->planes[p].plane.base;

         if (!base || img->sparse.device_address)
            r->all = true;
         else
            g2_ranges_add(r, base, base + layout->slices[0].offset_B + layout->data_size_B);
      }
   }
   self->want = (g2_ranges_empty(&self->att[0]) ? 0 : 1) |
                (g2_ranges_empty(&self->att[1]) ? 0 : 2);
}

/* PANVK_G2_PASS_MERGE, before anything of a draw is recorded in a pass that goes on with the ones
 * before: does it need their fragment job done? */
static void
g2_pm_draw(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader *fs, uint64_t bytes)
{
   __typeof__(cmdbuf->state.g2_pm) *pm = &cmdbuf->state.g2_pm;
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_descriptor_state *ds = &cmdbuf->state.gfx.desc_state;
   const struct vk_dynamic_graphics_state *dyns = &cmdbuf->vk.dynamic_graphics_state;
   const struct panvk_shader *vs = cmdbuf->state.gfx.vs.shader;
   const struct panvk_shader_variant *fs_var = panvk_shader_only_variant(fs);
   const enum u_tristate pv = cmdbuf->state.gfx.render.first_provoking_vertex;
   int why = -1;

   if (cmdbuf->state.gfx.prims_generated_query.ptr)
      why = PANVK_G2_PM_QUERY;
   /* The compute half of the draw comes behind everything recorded so far. */
   else if (cmdbuf->state.gfx.poly.last)
      why = PANVK_G2_PM_STORE;
   else if (!cmdbuf->state.gfx.vk_meta && pv != U_TRISTATE_UNSET &&
            pv != u_tristate_make(dyns->rs.provoking_vertex ==
                                  VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT))
      why = PANVK_G2_PM_PV;
   else if (panvk_shader_hw_variant(vs)->info.writes_global ||
            !vs->desc_info.g2_no_buffer_writes ||
            (fs_var && (fs_var->info.writes_global || !fs->desc_info.g2_no_buffer_writes)))
      why = PANVK_G2_PM_STORE;
   else if (fs_var && (color_attachment_read_mask(fs_var, &dyns->ial, 0xff) ||
                       z_attachment_read(fs_var, &dyns->ial) ||
                       s_attachment_read(fs_var, &dyns->ial)))
      why = PANVK_G2_PM_TILE;
   else if (fs_var && g2_track_image_hits(dev, &cmdbuf->g2_view_cache, &pm->mem, ds,
                                          &fs->desc_info.g2_mem))
      why = PANVK_G2_PM_TEX;
   else if (fs_var && g2_track_shader_hits(dev, &pm->mem, &pm->mem, ds, &fs->desc_info.g2_mem,
                                           true, true))
      why = PANVK_G2_PM_BUF;

   if (why >= 0)
      panvk_per_arch(g2_pm_split)(cmdbuf, why, why != PANVK_G2_PM_QUERY && why != PANVK_G2_PM_PV);
   pm->bytes += bytes;
}

/* PANVK_G2_MERGE_MB: how much of the tiler heap passes that share a fragment job may fill, see
 * g2_pm_try_hold(). 0: 256 Ki vertices or indices and 64 passes, whatever they write, the rule
 * before exp408. */
DEBUG_GET_ONCE_NUM_OPTION(g2_merge_mb, "PANVK_G2_MERGE_MB", 64)
/* PANVK_G2_MERGE_PASSES: how many passes may share a fragment job. */
DEBUG_GET_ONCE_NUM_OPTION(g2_merge_passes, "PANVK_G2_MERGE_PASSES", 256)

/* What a draw can put into the tiler heap at most: a packet of its own for every vertex or index
 * (16 bytes of position, and the varyings), and 16 bytes more for its share of the primitive
 * lists. */
static uint64_t
g2_pm_heap_bytes(const struct panvk_shader_variant *vs, bool has_fs,
                 const struct panvk_draw_info *draw)
{
   const uint64_t verts = draw->indirect.buffer_dev_addr || vs->gs.poly
                             ? UINT32_MAX
                             : (uint64_t)draw->vertex.count * draw->instance.count;

   if (!debug_get_option_g2_merge_mb())
      return verts;
   return verts * (32 + g2_vary_size(vs, has_fs));
}
#endif

#include "panvk_poly_draw.h"

#if PAN_ARCH == 15
static bool
g2_draw_probes_enabled(void)
{
   static int enabled = -1;
   int v = p_atomic_read_relaxed(&enabled);

   if (unlikely(v < 0)) {
      v = debug_get_option_g2_spin_draw_ns() > 0 ||
          debug_get_option_g2_skip_vs_hash() || debug_get_option_g2_skip_vs_hash2() ||
          debug_get_option_g2_skip_class() || debug_get_option_g2_skip_vary() ||
          debug_get_option_g2_skip_fs() || debug_get_option_g2_skip_fs2() ||
          debug_get_option_g2_skip_fs_hash() || debug_get_option_g2_skip_fs_hash2();
      p_atomic_set(&enabled, v);
   }
   return v;
}
#endif

static void
panvk_cmd_draw_one(struct panvk_cmd_buffer *cmdbuf, struct panvk_draw_info draw)
{
   uint64_t sample_addr = 0;
   const struct panvk_shader_variant *vs = get_hw_vs(cmdbuf);
   const bool gs = cmdbuf->state.gfx.poly.last != NULL;
   VkResult result;

   /* If there's no vertex shader, we can skip the draw. */
   if (!panvk_priv_mem_check_alloc(vs->spd))
      return;


#if PAN_ARCH == 15
   const bool probes = g2_draw_probes_enabled();
   if (unlikely(probes)) {
      if (debug_get_option_g2_spin_draw_ns() > 0) {
         const int64_t end = os_time_get_nano() + debug_get_option_g2_spin_draw_ns();

         while (os_time_get_nano() < end)
            ;
      }

      const uint32_t ha = debug_get_option_g2_skip_vs_hash();
      const uint32_t hb = debug_get_option_g2_skip_vs_hash2();

      if ((ha || hb) && vs->bin_ptr && vs->bin_size) {
         struct panvk_shader_variant *w = (struct panvk_shader_variant *)vs;
         if (w->g2_skip_bin != vs->bin_ptr) {
            const uint32_t h = _mesa_hash_data(vs->bin_ptr, vs->bin_size);
            w->g2_skip = (ha && h == ha) || (hb && h == hb);
            w->g2_skip_bin = vs->bin_ptr;
         }
         if (w->g2_skip)
            return;
      }
   }
#endif

   /* Needs to be done before get_fs() is called because it depends on
    * fs.required being initialized. */
   cmdbuf->state.gfx.fs.required =
      fs_required(&cmdbuf->state.gfx, &cmdbuf->vk.dynamic_graphics_state);
   if (panvk_g2_diagnostics && !cmdbuf->state.gfx.fs.required) {
      panvk_g2_rec_stat(PANVK_G2_REC_NOFS);
      if (fs_required_ex(&cmdbuf->state.gfx, &cmdbuf->vk.dynamic_graphics_state, false))
         panvk_g2_rec_stat(PANVK_G2_REC_NOFS_NEW);
   }

#if PAN_ARCH == 15
   if (unlikely(probes)) {
      const uint32_t mask = debug_get_option_g2_skip_class();

      if (mask) {
         const bool has_fs = panvk_shader_only_variant(get_fs(cmdbuf)) != NULL;
         const uint32_t cls = (has_fs ? 0 : 1) | (vs->info.writes_global ? 2 : 0) |
                              (has_fs && !vs->info.writes_global ? 4 : 0) |
                              (draw.instance.count > 1 ? 8 : 0) |
                              (draw.indirect.buffer_dev_addr ? 16 : 0) |
                              (vs->info.tls_size ? 32 : 0) |
                              (vs->info.vs.needs_extended_fifo ? 64 : 0);
         if (mask & cls)
            return;
      }

      const uint32_t vary = debug_get_option_g2_skip_vary();
      if (vary && vs->info.varyings.formats.generic_size_B >= vary &&
          panvk_shader_only_variant(get_fs(cmdbuf)))
         return;

      const uint32_t skip_a = debug_get_option_g2_skip_fs();
      const uint32_t skip_b = debug_get_option_g2_skip_fs2();
      const uint32_t skip_ha = debug_get_option_g2_skip_fs_hash();
      const uint32_t skip_hb = debug_get_option_g2_skip_fs_hash2();

      if (skip_a || skip_b || skip_ha || skip_hb) {
         const struct panvk_shader_variant *skip_fs =
            panvk_shader_only_variant(get_fs(cmdbuf));

         if (skip_fs && (skip_fs->bin_size == skip_a || skip_fs->bin_size == skip_b))
            return;

         if (skip_fs && (skip_ha || skip_hb) && skip_fs->bin_ptr && skip_fs->bin_size) {
            /* Hash once per binary, cached in the variant. */
            struct panvk_shader_variant *w = (struct panvk_shader_variant *)skip_fs;
            if (w->g2_skip_bin != skip_fs->bin_ptr) {
               const uint32_t h = _mesa_hash_data(skip_fs->bin_ptr, skip_fs->bin_size);
               w->g2_skip = (skip_ha && h == skip_ha) || (skip_hb && h == skip_hb);
               w->g2_skip_bin = skip_fs->bin_ptr;
            }
            if (w->g2_skip)
               return;
         }
      }
   }

   {
      const struct panvk_shader *fs = get_fs(cmdbuf);
      const uint64_t bytes = g2_pm_heap_bytes(vs, fs != NULL, &draw);

      if (unlikely(cmdbuf->state.g2_pm.cont))
         g2_pm_draw(cmdbuf, fs, bytes);
      else
         cmdbuf->state.g2_pm.bytes += bytes;
   }
   {
      /* A wait on the fragment subqueue a barrier deferred has to be emitted
       * before vertex work that could see fragment output: textures or
       * images read by the vertex shader (they may be attachments), memory
       * fragment shaders stored to before that barrier (vertex and index
       * buffers, indirect arguments, anything the vertex shader loads), or
       * vertex shader stores (WAR against fragment reads). Predicates for
       * conditional rendering are read by the command stream. */
      __typeof__(cmdbuf->state.g2_lazy) *lazy = &cmdbuf->state.g2_lazy;
      const struct panvk_shader_variant *fs_var =
         panvk_shader_only_variant(get_fs(cmdbuf));

      const unsigned follow = panvk_per_arch(g2_vt_follow_buffers)();
      const bool vt_buffers =
         gs ? true
         : (follow & 1)
            ? !(follow & 4) && lazy->fs_storage_before && (vs->info.uses_global || vs->info.writes_global)
            : vs->info.writes_global || lazy->fs_storage_before;

      const bool vt_images = vs->info.reads_images && !(follow & 16);

      const unsigned track = panvk_per_arch(g2_vt_track)();
      const unsigned async_flags = panvk_per_arch(g2_vt_async)();
      prepare_vi(cmdbuf);
      const uint32_t track_need =
         track ? g2_track_draw(cmdbuf, &draw, vs, get_fs(cmdbuf), track, async_flags) : 0;
      const bool track_wait = track_need != 0;

      if ((async_flags & 1) &&
          (vs->info.writes_global ||
           !cmdbuf->state.gfx.vs.shader->desc_info.g2_no_buffer_writes))
         g2_vt_async_draw(cmdbuf, async_flags);

      if (lazy->mask[PANVK_SUBQUEUE_VERTEX_TILER] &&
          ((track & 2) ? track_wait
                       : vt_images || vt_buffers || cmdbuf->state.cond_render.enabled)) {
         if (panvk_g2_diagnostics) {
            panvk_g2_rec_stat(vs->info.reads_images ? PANVK_G2_REC_LAZY_VT_TEX
                              : vs->info.writes_global ? PANVK_G2_REC_LAZY_VT_VSSTORE
                              : lazy->fs_storage_before ? PANVK_G2_REC_LAZY_VT_FSSTORE
                                                        : PANVK_G2_REC_LAZY_VT_COND);
         }
         if (panvk_g2_diagnostics && vs->info.writes_global &&
             (lazy->mask[PANVK_SUBQUEUE_VERTEX_TILER] & BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT))) {
            panvk_g2_rec_stat(PANVK_G2_REC_VSW +
                              (vs->info.reads_images ? 0
                               : lazy->fs_storage_before ? 1
                               : lazy->fs_global_before ? 2 : 3));
         }
         lazy->keep_clean = vt_images || cmdbuf->state.cond_render.enabled;
         panvk_per_arch(g2_flush_lazy_waits_ex)(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER,
                                                (track & 2) ? ~track_need : 0,
                                                PANVK_G2_LAZY_SITE_DRAW);
         lazy->keep_clean = false;
      }
      if (vs->info.reads_images)
         panvk_per_arch(g2_inv_now)(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

      if (unlikely(panvk_g2_diagnostics)) {
         panvk_g2_rec_stat(PANVK_G2_REC_DRAW);
         cmdbuf->state.g2_pprof.draws++;
         sample_addr = g2_pprof_draw(cmdbuf, vs, fs_var, &draw);
         if (fs_var && fs_var->info.fs.g2_no_atest) {
            panvk_g2_rec_stat(PANVK_G2_REC_NOATEST);
            if (cmdbuf->vk.dynamic_graphics_state.ms.alpha_to_coverage_enable)
               panvk_g2_rec_stat(PANVK_G2_REC_NOATEST_A2C);
         }
         if (vs->info.writes_global || (fs_var && fs_var->info.writes_global))
            panvk_g2_rec_stat(PANVK_G2_REC_DRAW_WRITES);
      }
      if (fs_var && fs_var->info.writes_global) {
         const struct panvk_device *g2_dev = to_panvk_device(cmdbuf->vk.base.device);

         if (PAN_ARCH != 15 || p_atomic_read(&g2_dev->g2_bda_buffer_seen) ||
             p_atomic_read(&g2_dev->g2_ubo_storage_seen))
            cmdbuf->state.g2_vt_synced &= ~BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT);
      }

      if (fs_var && fs_var->info.writes_global) {
         lazy->fs_storage_after = true;
         lazy->cfs_w_after = true;
         cmdbuf->state.g2_ird.need_drain = true;
         /* Earlier passes may still read what this one writes, in any tile: IRD only orders the
          * attachments, so a barrier in between needs the wait after all. */
         if (cmdbuf->state.g2_ird.owed)
            cmdbuf->state.g2_ird.force_drain = true;
      }
      /* While the pass goes on with the ones before, g2_pm_draw() has looked at it. */
      __typeof__(cmdbuf->state.g2_self) *self = &cmdbuf->state.g2_self;
      if (fs_var && (self->want & ~self->read) && !cmdbuf->state.g2_pm.cont) {
         const uint8_t hits =
            g2_track_image_hits2(to_panvk_device(cmdbuf->vk.base.device), &cmdbuf->g2_view_cache,
                                 self->att, self->want,
                                 &cmdbuf->state.gfx.desc_state, &get_fs(cmdbuf)->desc_info.g2_mem);

         if (panvk_g2_diagnostics && (hits & ~self->read)) {
            const struct panvk_g2_mem_info *m = &get_fs(cmdbuf)->desc_info.g2_mem;

            panvk_g2_trace("selfread hits=%u draws=%u zwrite=%d zsdirty=%d rtdirty=%#x valid=%u "
                           "img=%u/%u fs=%u", hits, cmdbuf->state.g2_passlog.draws,
                           cmdbuf->vk.dynamic_graphics_state.ds.depth.write_enable,
                           cmdbuf->state.gfx.render.g2_zs_dirty,
                           cmdbuf->state.gfx.render.g2_rt_dirty, m->valid, m->img_count,
                           m->img_unknown, fs_var->bin_size);
         }
         self->read |= hits;
      }
      if (fs_var && (fs_var->info.uses_global || fs_var->info.writes_global)) {
         lazy->fs_global_after = true;
         lazy->cfs_g_after = true;
         panvk_g2_rec_stat(PANVK_G2_REC_DRAW_FSGLOBAL);
      }
   }
#endif

   if (cmdbuf->state.gfx.vi.base_instance != draw.instance.base) {
      cmdbuf->state.gfx.vi.base_instance = draw.instance.base;
      gfx_state_set_dirty(cmdbuf, BASE_INSTANCE);
   }

   /* Force new descriptors and push uniform blocks to be allocated because
    * we're going to patch the descriptors and copy from the indirect buffer
    * into the uniform block.
    */
   if (draw.indirect.buffer_dev_addr) {
      gfx_state_set_dirty(cmdbuf, BASE_INSTANCE);
      gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
   }

   result = prepare_descs(cmdbuf, &draw);
   if (result != VK_SUCCESS)
      return;

   /* For indirect draws, we need to patch the descriptors we just emitted */
   if (unlikely(gs)) {
      if (!panvk_poly_run(cmdbuf, &draw, panvk_shader_only_variant(get_fs(cmdbuf)))) {
         panvk_poly_done(cmdbuf);
         return;
      }
   } else if (draw.indirect.buffer_dev_addr) {
      patch_vs_attribs(cmdbuf, &draw, PANVK_SUBQUEUE_VERTEX_TILER);
   }

   result = prepare_draw(cmdbuf, &draw, sample_addr);
   if (result != VK_SUCCESS)
      return;

   update_prims_generated_query(cmdbuf, &draw);

   if (draw.indirect.buffer_dev_addr) {
      launch_indirect_draw(cmdbuf, &draw);

      /* The per-draw loop leaves VERTEX_FAU and VERTEX_SRT past the last per-draw copy, and
       * those copies hold the indirect draws' parameters, not the zero bases recorded for
       * this draw. Without this a direct draw with the same state and zero bases would run
       * with whatever follows the copies. */
      if (shader_uses_sysval(vs, graphics, vs.first_vertex) ||
          shader_uses_sysval(vs, graphics, vs.base_instance))
         gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
      if (cmdbuf->state.gfx.vs.desc_repeat_count)
         gfx_state_set_dirty(cmdbuf, VB);
   } else {
      launch_draw(cmdbuf, &draw);
   }

   if (unlikely(gs))
      panvk_poly_done(cmdbuf);
}

static void
panvk_cmd_draw(struct panvk_cmd_buffer *cmdbuf, struct panvk_draw_info draw)
{
   if (unlikely(cmdbuf->state.gfx.poly.last)) {
      panvk_poly_cmd_draw(cmdbuf, draw);
      return;
   }

   if (unlikely(cmdbuf->state.gfx.xfb.active))
      panvk_poly_capture_draw(cmdbuf, draw);
   panvk_cmd_draw_one(cmdbuf, draw);
}

VkResult
panvk_per_arch(cmd_prepare_exec_cmd_for_draws)(
   struct panvk_cmd_buffer *primary,
   struct panvk_cmd_buffer *secondary)
{
   if (!(secondary->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT))
      return VK_SUCCESS;

   if (!inherits_render_ctx(primary)) {
      enum u_tristate first_provoking_vertex =
         secondary->state.gfx.render.first_provoking_vertex;
      set_provoking_vertex_mode(primary, first_provoking_vertex);
      VkResult result  = get_render_ctx(primary);
      if (result != VK_SUCCESS)
         return result;
   }

   return prepare_oq(primary);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDraw)(VkCommandBuffer commandBuffer, uint32_t vertexCount,
                        uint32_t instanceCount, uint32_t firstVertex,
                        uint32_t firstInstance)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   if (instanceCount == 0 || vertexCount == 0)
      return;

   /* gl_BaseVertexARB is a signed integer, and it should expose the value of
    * firstVertex in a non-indexed draw. */
   assert(firstVertex < INT32_MAX);

   /* gl_BaseInstance is a signed integer, and it should expose the value of
    * firstInstnace. */
   assert(firstInstance < INT32_MAX);

   struct panvk_draw_info draw = {
      .vertex.base = firstVertex,
      .vertex.count = vertexCount,
      .instance.base = firstInstance,
      .instance.count = instanceCount,
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, draw);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawIndexed)(VkCommandBuffer commandBuffer,
                               uint32_t indexCount, uint32_t instanceCount,
                               uint32_t firstIndex, int32_t vertexOffset,
                               uint32_t firstInstance)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   if (instanceCount == 0 || indexCount == 0)
      return;

   /* gl_BaseInstance is a signed integer, and it should expose the value of
    * firstInstnace. */
   assert(firstInstance < INT32_MAX);

   struct panvk_draw_info draw = {
      .index = panvk_draw_info_index(cmdbuf, firstIndex),
      .vertex.base = vertexOffset,
      .vertex.count = indexCount,
      .instance.count = instanceCount,
      .instance.base = firstInstance,
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, draw);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawIndirect)(VkCommandBuffer commandBuffer, VkBuffer _buffer,
                                VkDeviceSize offset, uint32_t drawCount,
                                uint32_t stride)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_buffer, buffer, _buffer);

   if (drawCount == 0)
      return;

   struct panvk_draw_info draw = {
      .indirect.buffer_dev_addr = panvk_buffer_gpu_ptr(buffer, offset),
      .indirect.draw_count = drawCount,
      .indirect.stride = stride,
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, draw);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawIndexedIndirect)(VkCommandBuffer commandBuffer,
                                       VkBuffer _buffer, VkDeviceSize offset,
                                       uint32_t drawCount, uint32_t stride)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_buffer, buffer, _buffer);

   if (drawCount == 0)
      return;

   struct panvk_draw_info draw = {
      .index = panvk_draw_info_index(cmdbuf, 0),
      .indirect.buffer_dev_addr = panvk_buffer_gpu_ptr(buffer, offset),
      .indirect.draw_count = drawCount,
      .indirect.stride = stride,
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, draw);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawIndirectCount)(VkCommandBuffer commandBuffer,
                                     VkBuffer _buffer,
                                     VkDeviceSize offset,
                                     VkBuffer countBuffer,
                                     VkDeviceSize countBufferOffset,
                                     uint32_t maxDrawCount,
                                     uint32_t stride)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_buffer, buffer, _buffer);
   VK_FROM_HANDLE(panvk_buffer, count_buffer, countBuffer);

   if (maxDrawCount == 0)
      return;

   struct panvk_draw_info draw = {
      .indirect.buffer_dev_addr = panvk_buffer_gpu_ptr(buffer, offset),
      .indirect.count_buffer_dev_addr =
         panvk_buffer_gpu_ptr(count_buffer, countBufferOffset),
      .indirect.draw_count = maxDrawCount,
      .indirect.stride = stride,
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, draw);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawIndexedIndirectCount)(VkCommandBuffer commandBuffer,
                                            VkBuffer _buffer,
                                            VkDeviceSize offset,
                                            VkBuffer countBuffer,
                                            VkDeviceSize countBufferOffset,
                                            uint32_t maxDrawCount,
                                            uint32_t stride)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   VK_FROM_HANDLE(panvk_buffer, buffer, _buffer);
   VK_FROM_HANDLE(panvk_buffer, count_buffer, countBuffer);

   if (maxDrawCount == 0)
      return;

   struct panvk_draw_info draw = {
      .index = panvk_draw_info_index(cmdbuf, 0),
      .indirect.buffer_dev_addr = panvk_buffer_gpu_ptr(buffer, offset),
      .indirect.count_buffer_dev_addr =
         panvk_buffer_gpu_ptr(count_buffer, countBufferOffset),
      .indirect.draw_count = maxDrawCount,
      .indirect.stride = stride,
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, draw);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdBindTransformFeedbackBuffers2EXT)(
   VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount,
   const VkBindTransformFeedbackBuffer2InfoEXT *pBindingInfos)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   for (uint32_t i = 0; i < bindingCount && firstBinding + i < 4; i++) {
      cmdbuf->state.gfx.xfb.addr[firstBinding + i] = pBindingInfos[i].addressRange.address;
      cmdbuf->state.gfx.xfb.size[firstBinding + i] =
         MIN2(pBindingInfos[i].addressRange.size, UINT32_MAX);
   }
}

/* The compute subqueue is where transform feedback happens. Before something else of it there: */
static void
xfb_before_compute(struct panvk_cmd_buffer *cmdbuf)
{
#if PAN_ARCH == 15
   g2_merge_note(cmdbuf, PANVK_G2_MERGE_QUERY);
   g2_pm_break(cmdbuf, PANVK_G2_PM_CMD);
   panvk_per_arch(g2_flush_lazy_waits)(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
#endif
}

/* Take the offsets from the counter buffers, 0 where there is none, or store them there. */
static void
xfb_counters(struct panvk_cmd_buffer *cmdbuf, uint32_t first, uint32_t count,
             const VkBindTransformFeedbackBuffer2InfoEXT *infos, bool load)
{
   uint64_t c[4] = {0};

   for (uint32_t i = 0; infos && i < count && first + i < 4; i++)
      c[first + i] = infos[i].addressRange.address;
   if (!load && !(c[0] || c[1] || c[2] || c[3]))
      return;

   xfb_before_compute(cmdbuf);

   struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);
   const struct panlib_xfb_counters_args args = {
      .offsets = cmdbuf->state.gfx.xfb.offsets,
      .c0 = c[0],
      .c1 = c[1],
      .c2 = c[2],
      .c3 = c[3],
      .load = load,
   };
   panlib_xfb_counters_struct(&ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, args);
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdBeginTransformFeedback2EXT)(
   VkCommandBuffer commandBuffer, uint32_t firstCounterRange, uint32_t counterRangeCount,
   const VkBindTransformFeedbackBuffer2InfoEXT *pCounterInfos)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   /* Not cleared here: the command buffer may be submitted more than once. */
   cmdbuf->state.gfx.xfb.offsets = panvk_cmd_alloc_dev_mem(cmdbuf, desc, 16, 16).gpu;
   if (!cmdbuf->state.gfx.xfb.offsets)
      return;

   xfb_counters(cmdbuf, firstCounterRange, counterRangeCount, pCounterInfos, true);
   cmdbuf->state.gfx.xfb.active = true;
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdEndTransformFeedback2EXT)(
   VkCommandBuffer commandBuffer, uint32_t firstCounterRange, uint32_t counterRangeCount,
   const VkBindTransformFeedbackBuffer2InfoEXT *pCounterInfos)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   if (!cmdbuf->state.gfx.xfb.active)
      return;
   xfb_counters(cmdbuf, firstCounterRange, counterRangeCount, pCounterInfos, false);
   cmdbuf->state.gfx.xfb.active = false;
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdDrawIndirectByteCount2EXT)(
   VkCommandBuffer commandBuffer, uint32_t instanceCount, uint32_t firstInstance,
   const VkBindTransformFeedbackBuffer2InfoEXT *pCounterInfo, uint32_t counterOffset,
   uint32_t vertexStride)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);

   if (!instanceCount || !vertexStride)
      return;

   const uint64_t cmd =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, sizeof(VkDrawIndirectCommand), 8).gpu;
   if (!cmd)
      return;

   xfb_before_compute(cmdbuf);

   struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);
   const struct panlib_xfb_draw_byte_count_args args = {
      .out_draw = cmd,
      .counter = pCounterInfo->addressRange.address,
      .counter_offset = counterOffset,
      .stride = vertexStride,
      .instance_count = instanceCount,
      .first_instance = firstInstance,
   };
   panlib_xfb_draw_byte_count_struct(&ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, args);
   poly_compute_to_tiler(cmdbuf);

   struct panvk_draw_info draw = {
      .indirect.buffer_dev_addr = cmd,
      .indirect.draw_count = 1,
      .indirect.stride = sizeof(VkDrawIndirectCommand),
      .prim = panvk_get_client_prim(cmdbuf),
   };

   panvk_cmd_draw(cmdbuf, draw);
}

void
panvk_per_arch(cmd_inherit_render_state)(
   struct panvk_cmd_buffer *cmdbuf,
   const VkCommandBufferBeginInfo *pBeginInfo)
{
   if (cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_SECONDARY ||
       !(pBeginInfo->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT))
      return;

   assert(pBeginInfo->pInheritanceInfo);
   char gcbiar_data[VK_GCBIARR_DATA_SIZE(MAX_RTS)];
   const VkRenderingInfo *resume_info =
      vk_get_command_buffer_inheritance_as_rendering_resume(cmdbuf->vk.level,
                                                            pBeginInfo,
                                                            gcbiar_data);
   if (resume_info) {
      panvk_per_arch(cmd_init_render_state)(cmdbuf, resume_info);
      return;
   }

   const VkCommandBufferInheritanceRenderingInfo *inheritance_info =
      vk_get_command_buffer_inheritance_rendering_info(cmdbuf->vk.level,
                                                       pBeginInfo);
   assert(inheritance_info);

   /* patch inheritance rendering info in-place for Android efr support */
   VkCommandBufferInheritanceRenderingInfo local_inheritance_info;
   VkFormat local_color_format;
   if (vk_android_is_efr_inheritance_rendering_info(
          pBeginInfo->pInheritanceInfo, inheritance_info)) {
      inheritance_info = vk_android_get_efr_inheritance_rendering_info(
         pBeginInfo->pInheritanceInfo, inheritance_info,
         &local_inheritance_info, &local_color_format);
   }

   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;

   render->first_provoking_vertex = U_TRISTATE_UNSET;
   render->maybe_set_tds_provoking_vertex = NULL;
   render->maybe_set_fbds_provoking_vertex = NULL;
   render->suspended = false;
   render->flags = inheritance_info->flags;

   gfx_state_set_dirty(cmdbuf, RENDER_STATE);
   memset(&render->color_attachments, 0, sizeof(render->color_attachments));
   memset(&render->z_attachment, 0, sizeof(render->z_attachment));
   memset(&render->s_attachment, 0, sizeof(render->s_attachment));
   cmdbuf->state.gfx.render.bound_attachments = 0;

   render->view_mask = inheritance_info->viewMask;
   render->layer_count = inheritance_info->viewMask ?
      util_last_bit(inheritance_info->viewMask) : 0;

   /* If a draw was performed, the inherited sample count should match our current sample count */
   const uint32_t sample_count = inheritance_info->rasterizationSamples;
   assert(render->fb.layout.sample_count == 0 ||
          render->fb.layout.sample_count == sample_count);
   render->fb.layout = (struct pan_fb_layout) {
      .sample_count = sample_count,
      .rt_count = MAX2(inheritance_info->colorAttachmentCount, 1),

      .tile_size_px = render->fb.layout.tile_size_px,
      .tile_rt_alloc_B = render->fb.layout.tile_rt_alloc_B,
      .tile_rt_budget_B =
         pan_query_optimal_tib_size(PAN_ARCH, phys_dev->model),
      .tile_z_budget_B =
         pan_query_optimal_z_tib_size(PAN_ARCH, phys_dev->model),
   };
   render->fb.nr_samples = sample_count;

   assert(inheritance_info->colorAttachmentCount <= PAN_MAX_RTS);

   for (uint32_t i = 0; i < inheritance_info->colorAttachmentCount; i++) {
      render->bound_attachments |= MESA_VK_RP_ATTACHMENT_COLOR_BIT(i);
      render->color_attachments.fmts[i] =
         inheritance_info->pColorAttachmentFormats[i];
      render->color_attachments.samples[i] =
         inheritance_info->rasterizationSamples;
      render->fb.layout.rt_formats[i] =
         vk_format_to_pipe_format(inheritance_info->pColorAttachmentFormats[i]);
   }

   if (inheritance_info->depthAttachmentFormat) {
      render->bound_attachments |= MESA_VK_RP_ATTACHMENT_DEPTH_BIT;
      render->z_attachment.fmt = inheritance_info->depthAttachmentFormat;
      render->fb.layout.z_format =
         vk_format_to_pipe_format(inheritance_info->depthAttachmentFormat);
   }

   if (inheritance_info->stencilAttachmentFormat) {
      render->bound_attachments |= MESA_VK_RP_ATTACHMENT_STENCIL_BIT;
      render->s_attachment.fmt = inheritance_info->stencilAttachmentFormat;
      render->fb.layout.s_format =
         vk_format_to_pipe_format(inheritance_info->stencilAttachmentFormat);
   }

   const VkRenderingAttachmentLocationInfoKHR att_loc_info_default = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR,
      .colorAttachmentCount = inheritance_info->colorAttachmentCount,
   };
   const VkRenderingAttachmentLocationInfoKHR *att_loc_info =
      vk_get_command_buffer_rendering_attachment_location_info(
         cmdbuf->vk.level, pBeginInfo);
   if (att_loc_info == NULL)
      att_loc_info = &att_loc_info_default;

   vk_cmd_set_rendering_attachment_locations(&cmdbuf->vk, att_loc_info);
}

static void
invalidate_initial_attachment_crcs(struct panvk_cmd_buffer *cmdbuf,
                                   const VkRenderingInfo *rendering)
{
   if (rendering->flags & VK_RENDERING_RESUMING_BIT)
      return;

   uint64_t addrs[PAN_MAX_RTS];
   uint32_t addr_count = 0;

   for (uint32_t i = 0; i < rendering->colorAttachmentCount; i++) {
      const VkRenderingAttachmentInfo *att = &rendering->pColorAttachments[i];

      const VkRenderingAttachmentInitialLayoutInfoMESA *initial =
         vk_find_struct_const(att->pNext,
                              RENDERING_ATTACHMENT_INITIAL_LAYOUT_INFO_MESA);

      if (!initial || initial->initialLayout != VK_IMAGE_LAYOUT_PREINITIALIZED)
         continue;

      VK_FROM_HANDLE(panvk_image_view, iview, att->imageView);
      if (!iview || iview->pview.first_level != 0)
         continue;

      struct panvk_image *image =
         container_of(iview->vk.image, struct panvk_image, vk);
      uint64_t header_addr = panvk_image_plane_crc_header_addr(image);

      if (!header_addr)
         continue;

      bool duplicate = false;
      for (uint32_t j = 0; j < addr_count; j++) {
         duplicate |= addrs[j] == header_addr;
      }

      if (!duplicate) {
         addrs[addr_count++] = header_addr;
      }
   }

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);

   for (uint32_t i = 0; i < addr_count; i++) {
      panvk_per_arch(cmd_invalidate_crc)(b, addrs[i]);
   }
}

#if PAN_ARCH == 15
/* PANVK_G2_PASS_MERGE: whether nothing about the pass keeps it from sharing its fragment job with
 * the pass before or after it. */
static enum panvk_g2_pm_no
g2_pm_plain(const struct panvk_cmd_buffer *cmdbuf, const VkRenderingInfo *info)
{
   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   uint32_t views = 0;

   if (cmdbuf->vk.level != VK_COMMAND_BUFFER_LEVEL_PRIMARY ||
       (cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) ||
       u_trace_enabled((struct u_trace_context *)&dev->utrace.utctx) ||
       !debug_get_option_g2_shared_sb() || !(debug_get_option_g2_pass_nosig() & 1) ||
       !panvk_per_arch(g2_pm_sync_ok)())
      return PANVK_G2_PM_NO_CMDBUF;
   if ((info->flags & ~VK_RENDERING_LOCAL_READ_CONCURRENT_ACCESS_CONTROL_BIT_KHR) || info->pNext ||
       info->viewMask || info->layerCount != 1 || info->colorAttachmentCount > MAX_RTS)
      return PANVK_G2_PM_NO_INFO;

   for (uint32_t i = 0; i < info->colorAttachmentCount + 2; i++) {
      const VkRenderingAttachmentInfo *att =
         i < info->colorAttachmentCount ? &info->pColorAttachments[i]
         : i == info->colorAttachmentCount ? info->pDepthAttachment
                                           : info->pStencilAttachment;
      VK_FROM_HANDLE(vk_image_view, view, att ? att->imageView : VK_NULL_HANDLE);

      if (!view)
         continue;
      views++;
      if (att->resolveMode != VK_RESOLVE_MODE_NONE || vk_format_get_plane_count(view->format) > 1)
         return PANVK_G2_PM_NO_ATT;
      vk_foreach_struct_const(sType, ext, att->pNext) {
         if (sType == VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_FLAGS_INFO_KHR) {
            if (((const VkRenderingAttachmentFlagsInfoKHR *)ext)->flags)
               return PANVK_G2_PM_NO_ATT;
         } else if (sType !=
                    VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INITIAL_LAYOUT_INFO_MESA) {
            return PANVK_G2_PM_NO_ATT;
         }
      }
   }
   return views ? PANVK_G2_PM_OK : PANVK_G2_PM_NO_ATT;
}

static void
g2_pm_remember(struct panvk_cmd_buffer *cmdbuf, const VkRenderingInfo *info)
{
   __typeof__(cmdbuf->state.g2_pm) *pm = &cmdbuf->state.g2_pm;
   const uint32_t n = info->colorAttachmentCount;

   pm->info = *info;
   for (uint32_t i = 0; i < n + 2; i++) {
      const VkRenderingAttachmentInfo *att = i < n ? &info->pColorAttachments[i]
                                             : i == n ? info->pDepthAttachment
                                                      : info->pStencilAttachment;

      if (att)
         pm->att[i] = *att;
      else
         pm->att[i] = (VkRenderingAttachmentInfo){
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         };
      /* g2_pm_plain() has looked at it. */
      pm->att[i].pNext = NULL;
   }
   pm->info.pColorAttachments = pm->att;
   pm->info.pDepthAttachment = &pm->att[n];
   pm->info.pStencilAttachment = &pm->att[n + 1];
}

/* PANVK_G2_AFBC_STORAGE: how to begin the rest of the pass. */
static void
g2_plain_remember(struct panvk_cmd_buffer *cmdbuf, const VkRenderingInfo *info)
{
   __typeof__(cmdbuf->state.g2_plain_pass) *p = &cmdbuf->state.g2_plain_pass;
   const uint32_t n = info->colorAttachmentCount;

   p->ok = cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY && !info->pNext && n <= MAX_RTS &&
           !(info->flags & ~VK_RENDERING_LOCAL_READ_CONCURRENT_ACCESS_CONTROL_BIT_KHR);
   if (!p->ok)
      return;
   p->info = *info;
   for (uint32_t i = 0; i < n + 2; i++) {
      const VkRenderingAttachmentInfo *att = i < n ? &info->pColorAttachments[i]
                                             : i == n ? info->pDepthAttachment
                                                      : info->pStencilAttachment;

      p->att[i] = (VkRenderingAttachmentInfo){
         .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      };
      if (!att || att->imageView == VK_NULL_HANDLE)
         continue;
      p->att[i] = *att;
      p->att[i].pNext = NULL;
      p->att[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      p->ok &= att->storeOp == VK_ATTACHMENT_STORE_OP_STORE &&
               att->resolveMode == VK_RESOLVE_MODE_NONE;
      vk_foreach_struct_const(sType, ext, att->pNext) {
         if (sType == VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_FLAGS_INFO_KHR)
            p->ok &= !((const VkRenderingAttachmentFlagsInfoKHR *)ext)->flags;
         else if (sType != VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INITIAL_LAYOUT_INFO_MESA)
            p->ok = false;
      }
   }
   p->info.pColorAttachments = p->att;
   p->info.pDepthAttachment = &p->att[n];
   p->info.pStencilAttachment = &p->att[n + 1];
}

/* Whether the pass renders to what the held one does, the same way, and clears nothing. */
static bool
g2_pm_same(const struct panvk_cmd_buffer *cmdbuf, const VkRenderingInfo *info)
{
   const __typeof__(cmdbuf->state.g2_pm) *pm = &cmdbuf->state.g2_pm;
   const uint32_t n = info->colorAttachmentCount;

   if (n != pm->info.colorAttachmentCount || info->flags != pm->info.flags ||
       memcmp(&info->renderArea, &pm->info.renderArea, sizeof(info->renderArea)))
      return false;
   for (uint32_t i = 0; i < n + 2; i++) {
      const VkRenderingAttachmentInfo *a = &pm->att[i],
                                      *b = i < n ? &info->pColorAttachments[i]
                                           : i == n ? info->pDepthAttachment
                                                    : info->pStencilAttachment;
      const VkImageView view = b ? b->imageView : VK_NULL_HANDLE;

      if (view != a->imageView)
         return false;
      if (view != VK_NULL_HANDLE &&
          (a->imageLayout != b->imageLayout || a->storeOp != b->storeOp ||
           b->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR))
         return false;
   }
   return true;
}

/* The pass goes on with the held one: everything vkCmdBeginRendering would set up is there. */
static void
g2_pm_continue(struct panvk_cmd_buffer *cmdbuf, const VkRenderingInfo *info)
{
   __typeof__(cmdbuf->state.g2_pm) *pm = &cmdbuf->state.g2_pm;
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;

   /* Before any of this pass is tiled: a wait on the vertex/tiler subqueue that only gets its
    * token when it is emitted would stand for that as well, and comes before the handler that
    * frees tiler memory (issue_fragment_jobs()). */
   if (cmdbuf->state.g2_lazy.mask[PANVK_SUBQUEUE_FRAGMENT])
      panvk_per_arch(g2_flush_lazy_waits)(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);

   pm->hold = false;
   pm->cont = true;
   render->tiler = pm->tiler;
   render->fbds = pm->fbds;
   render->flags = info->flags;
   /* What the barriers since left to the next fragment job goes for the one they share, too, and
    * for the jobs after it: they may write what the passes before the barrier read. */
   pm->owed |= cmdbuf->state.g2_ird.owed;
   pm->next_owed |= cmdbuf->state.g2_ird.owed;
   cmdbuf->state.g2_ird.owed = false;
   /* For the load operations, should the rest of the pass need a job of its own. */
   g2_pm_remember(cmdbuf, info);

   cmdbuf->state.g2_lazy.in_render = true;
   g2_track_begin_rendering(cmdbuf, info);
   g2_self_begin(cmdbuf, info);
   BITSET_SET(cmdbuf->state.gfx.dirty, PANVK_CMD_GRAPHICS_DIRTY_RENDER_STATE);

   if (pm->passes == 1) {
      g2_ranges_clear(&pm->mem);
      for (uint32_t i = 0; i < info->colorAttachmentCount + 2; i++) {
         VK_FROM_HANDLE(vk_image_view, view, pm->att[i].imageView);

         if (!view)
            continue;
         const struct panvk_image *img = container_of(view->image, struct panvk_image, vk);
         for (uint32_t k = 0; k < img->plane_count; k++) {
            const struct pan_image_layout *layout = &img->planes[k].plane.layout;
            const uint64_t start = img->planes[k].plane.base;

            if (!start || img->sparse.device_address)
               pm->mem.all = true;
            else
               g2_ranges_add(&pm->mem, start,
                             start + layout->slices[0].offset_B + layout->data_size_B);
         }
      }
   }
   panvk_g2_rec_stat(PANVK_G2_REC_PM_CONT);
   if (panvk_g2_diagnostics) {
      memset(&cmdbuf->state.g2_passlog, 0, sizeof(cmdbuf->state.g2_passlog));
      panvk_g2_trace("pass goes on, n=%u bytes=%llu", pm->passes, (unsigned long long)pm->bytes);
      g2_merge_begin(cmdbuf, info);
   }
}
#endif

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdBeginRendering)(VkCommandBuffer commandBuffer,
                                  const VkRenderingInfo *pRenderingInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
#if PAN_ARCH == 15
   if (unlikely(p_atomic_read(&to_panvk_device(cmdbuf->vk.base.device)->g2_plain.on)))
      g2_plain_remember(cmdbuf, pRenderingInfo);
   if (unlikely(panvk_per_arch(g2_pass_merge)() & 1)) {
      __typeof__(cmdbuf->state.g2_pm) *pm = &cmdbuf->state.g2_pm;
      const enum panvk_g2_pm_no no = g2_pm_plain(cmdbuf, pRenderingInfo);
      const bool plain = no == PANVK_G2_PM_OK;

      if (pm->hold && plain && g2_pm_same(cmdbuf, pRenderingInfo)) {
         g2_pm_continue(cmdbuf, pRenderingInfo);
         return;
      }
      g2_pm_break(cmdbuf, PANVK_G2_PM_KEY);
      if (!plain)
         panvk_g2_rec_stat(PANVK_G2_REC_PM_NO + no);
      pm->cont = false;
      pm->known = plain;
      pm->bytes = 0;
      if (plain)
         g2_pm_remember(cmdbuf, pRenderingInfo);
   }

   /* First, as issuing a deferred clear records a whole pass of its own. */
   const int g2_clear_rt = g2_pending_clear_begin(cmdbuf, pRenderingInfo);

   /* Until the pass ends, the draw path decides when the vertex/tiler
    * subqueue emits barrier waits it deferred. */
   if (cmdbuf->state.g2_lazy.vt_any && !(panvk_per_arch(g2_vt_track)() & 2)) {
      const uint32_t keep = (panvk_per_arch(g2_vt_split)() & 1)
                               ? BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT) : 0;

      panvk_per_arch(g2_flush_lazy_waits_ex)(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER, keep,
                                             PANVK_G2_LAZY_SITE_BEGIN);
   }
   cmdbuf->state.g2_lazy.in_render = true;
   if (panvk_per_arch(g2_vt_track)())
      g2_track_begin_rendering(cmdbuf, pRenderingInfo);
   g2_self_begin(cmdbuf, pRenderingInfo);
   /* The pass goes on with vertex/tiler work of an earlier command buffer. */
   if (cmdbuf->state.g2_track.open && (pRenderingInfo->flags & VK_RENDERING_RESUMING_BIT))
      cmdbuf->state.g2_track.early_all |= G2_EARLY_RESUME;
#endif
   if (panvk_g2_diagnostics) {
      const VkRenderingAttachmentInfo *c0 =
         pRenderingInfo->colorAttachmentCount ? &pRenderingInfo->pColorAttachments[0] : NULL;
      const VkRenderingAttachmentInfo *z = pRenderingInfo->pDepthAttachment;
      memset(&cmdbuf->state.g2_passlog, 0, sizeof(cmdbuf->state.g2_passlog));
      VK_FROM_HANDLE(vk_image_view, c0v, c0 ? c0->imageView : VK_NULL_HANDLE);
      VK_FROM_HANDLE(vk_image_view, zv, z ? z->imageView : VK_NULL_HANDLE);
      panvk_g2_trace("pass %ux%u+%d+%d layers=%u colors=%u c0load=%d c0store=%d c0res=%d "
                     "z=%u zload=%d zstore=%d flags=%#x c0fmt=%d c0s=%u zfmt=%d c0afbc=%d c0usage=%#x "
                     "c0img=%05x zimg=%05x",
                     pRenderingInfo->renderArea.extent.width,
                     pRenderingInfo->renderArea.extent.height,
                     pRenderingInfo->renderArea.offset.x, pRenderingInfo->renderArea.offset.y,
                     pRenderingInfo->layerCount, pRenderingInfo->colorAttachmentCount,
                     c0 ? (int)c0->loadOp : -1, c0 ? (int)c0->storeOp : -1,
                     c0 ? (int)c0->resolveMode : -1, z && z->imageView != VK_NULL_HANDLE,
                     z ? (int)z->loadOp : -1, z ? (int)z->storeOp : -1,
                     pRenderingInfo->flags, c0v ? (int)c0v->format : -1,
                     c0v ? (unsigned)c0v->image->samples : 0, zv ? (int)zv->format : -1,
                     c0v ? (int)drm_is_afbc(c0v->image->drm_format_mod) : -1,
                     c0v ? (unsigned)c0v->image->usage : 0,
                     c0v ? (unsigned)(((uintptr_t)c0v->image >> 4) & 0xfffff) : 0,
                     zv ? (unsigned)(((uintptr_t)zv->image >> 4) & 0xfffff) : 0);
   }
   ASSERTED struct panvk_cmd_graphics_state *state = &cmdbuf->state.gfx;

   /* patch rendering info in-place for Android efr support */
   VkRenderingInfo local_rendering_info;
   VkRenderingAttachmentInfo local_color_att;
   if (vk_android_is_efr_rendering_info(pRenderingInfo)) {
      pRenderingInfo = vk_android_get_efr_rendering_info(
         pRenderingInfo, &local_rendering_info, &local_color_att);
   }

   bool resuming = pRenderingInfo->flags & VK_RENDERING_RESUMING_BIT;

#if PAN_ARCH == 15
   if (panvk_g2_diagnostics)
      g2_merge_begin(cmdbuf, pRenderingInfo);
   VkClearColorValue g2_clear_color;
   if (g2_clear_rt >= 0) {
      for (unsigned c = 0; c < 4; c++)
         g2_clear_color.uint32[c] = cmdbuf->state.g2_pending_clear.color[c];
   }
   for (uint32_t i = 0; i < MAX_RTS; i++)
      cmdbuf->state.g2_rt_layout[i] = i < pRenderingInfo->colorAttachmentCount
                                         ? pRenderingInfo->pColorAttachments[i].imageLayout
                                         : VK_IMAGE_LAYOUT_UNDEFINED;
#endif

   panvk_per_arch(cmd_init_render_state)(cmdbuf, pRenderingInfo);

#if PAN_ARCH == 15
   if (g2_clear_rt >= 0) {
      struct pan_fb_load_target *l = &cmdbuf->state.gfx.render.fb.load.rts[g2_clear_rt];
      l->in_bounds_load = PAN_FB_LOAD_CLEAR;
      l->always = true;
      for (unsigned c = 0; c < 4; c++)
         l->clear.color.ui[c] = g2_clear_color.uint32[c];
   }
#endif

   /* Renderpass lowering can fold an initial layout transition into
    * CmdBeginRendering() and report the old layout through
    * VkRenderingAttachmentInitialLayoutInfoMESA instead of an image barrier.
    *
    * If the previous image content could have been modified by the host
    * (PREINITIALIZED), we need to invalidate CRC.
    */
   invalidate_initial_attachment_crcs(cmdbuf, pRenderingInfo);

   /* If we're not resuming, the FBD should be NULL. */
   assert(!state->render.fbds.gpu || resuming);

   /* A resumed pass keeps what the suspended part recorded. */
   if (!resuming) {
      state->render.g2_zs_dirty = state->render.g2_zs_used = state->render.g2_zs_read = false;
      state->render.g2_rt_dirty = state->render.g2_rt_read = 0;
   }

   if (unlikely(u_trace_enabled(cmdbuf->utrace.uts[PANVK_SUBQUEUE_VERTEX_TILER].utctx)))
      panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_VERTEX_TILER, cmdbuf,
                                             PANVK_INSTR_WORK_TYPE_RENDER);
   if (unlikely(u_trace_enabled(cmdbuf->utrace.uts[PANVK_SUBQUEUE_FRAGMENT].utctx)))
      panvk_per_arch(panvk_instr_begin_work)(PANVK_SUBQUEUE_FRAGMENT, cmdbuf,
                                             PANVK_INSTR_WORK_TYPE_RENDER);
}

static void
set_run_fullscreen_tiler_flags(struct cs_builder *b, uint32_t layer_index,
                               uint32_t view_mask)
{
   /* For RUN_FULLSCREEN, HW expects 0 for all flags. Only scissor_array_enable
    * and the layer selection fields can be set to other values. */
   struct mali_primitive_flags_packed tiler_flags = {0};
   pan_pack(&tiler_flags, PRIMITIVE_FLAGS, cfg) {
      /* These default to non-zero */
      cfg.low_depth_cull = false;
      cfg.high_depth_cull = false;
#if PAN_ARCH < 14
      cfg.view_mask = view_mask;
#else
      cfg.layer_index = layer_index;
#endif
   }

   cs_update_vt_ctx(b)
      cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS), tiler_flags.opaque[0]);

#if PAN_ARCH >= 14
   struct mali_primitive_flags_2_packed tiler_flags_2;
   pan_pack(&tiler_flags_2, PRIMITIVE_FLAGS_2, cfg) {
      cfg.view_mask = view_mask;
   }

   cs_update_vt_ctx(b)
      cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS2),
                   tiler_flags_2.opaque[0]);
#endif
}

/* If layer_count is 0, then reads the layer count dynamically from the
 * subqueue context and clears all layers. */
static void
cmd_run_fullscreen(struct panvk_cmd_buffer *cmdbuf, uint64_t dcd,
                   bool ignore_scissor, uint32_t base_layer,
                   uint32_t layer_count)
{
   const struct cs_tracing_ctx *tracing_ctx =
      &cmdbuf->state.cs[PANVK_SUBQUEUE_VERTEX_TILER].tracing;
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   if (!inherits_render_ctx(cmdbuf)) {
      VkResult result = get_render_ctx(cmdbuf);
      if (result != VK_SUCCESS)
         return;
   }

   struct cs_index draw_ptr = cs_scratch_reg64(b, 0);
   struct cs_index tf_tmp = cs_scratch_reg32(b, 2);
#if PAN_ARCH >= 11
   struct cs_index tf2_tmp = cs_scratch_reg32(b, 3);
#endif
#if PAN_ARCH >= 13
   struct cs_index dcd0_tmp = cs_scratch_reg32(b, 4);
   struct cs_index dcd1_tmp = cs_scratch_reg32(b, 5);
   struct cs_index dcd2_tmp = cs_scratch_reg32(b, 6);
#endif
   struct cs_index scissor_tmp = cs_scratch_reg64(b, 8);
#if PAN_ARCH >= 14
   struct cs_index layer = cs_scratch_reg32(b, 10);
#else
   struct cs_index render_ctx_values = cs_scratch_reg64(b, 10);
   struct cs_index tiler_ctx_tmp = cs_scratch_reg64(b, 12);
#endif
   struct cs_index trace_regs = cs_scratch_reg_tuple(b, 14, 4);

   cs_move64_to(b, draw_ptr, dcd);

   /* We need to set our own tiler flags so save them off */
   cs_move_reg32(b, tf_tmp, cs_sr_reg32(b, IDVS, TILER_FLAGS));

#if PAN_ARCH >= 11
   cs_move_reg32(b, tf2_tmp, cs_sr_reg32(b, IDVS, TILER_FLAGS2));
   cs_update_vt_ctx(b) {
      struct mali_primitive_flags_2_packed tiler_flags_2;
      pan_pack(&tiler_flags_2, PRIMITIVE_FLAGS_2, cfg) {
      }
      cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS2),
                   tiler_flags_2.opaque[0]);
   }
#endif

   /* Starting with v13, the DCD flag registers have to match the flag fields
    * in the DrawCallDescriptor we provide in memory so we have to save them
    * off.
    */
#if PAN_ARCH >= 13
   cs_move_reg32(b, dcd0_tmp, cs_sr_reg32(b, IDVS, DCD0));
   cs_move_reg32(b, dcd1_tmp, cs_sr_reg32(b, IDVS, DCD1));
   cs_move_reg32(b, dcd2_tmp, cs_sr_reg32(b, IDVS, DCD2));

   cs_update_vt_ctx(b) {
      cs_load32_to(b, cs_sr_reg32(b, IDVS, DCD0), draw_ptr, 0);
      cs_load32_to(b, cs_sr_reg32(b, IDVS, DCD1), draw_ptr, 1 * 4);
      cs_load32_to(b, cs_sr_reg32(b, IDVS, DCD2), draw_ptr, 5 * 4);
   }
#endif

   /* RUN_FULLSCREEN respects scissors but for some things like barrier draws,
    * we want to ignore the scissor so we have to save off the old one and use
    * a default.
    */
   if (ignore_scissor) {
      struct mali_scissor_packed scissor;
      pan_pack(&scissor, SCISSOR, cfg) {
         cfg.scissor_minimum_x = 0;
         cfg.scissor_minimum_y = 0;
         cfg.scissor_maximum_x = UINT16_MAX;
         cfg.scissor_maximum_y = UINT16_MAX;
      }

      cs_move_reg64(b, scissor_tmp, cs_sr_reg64(b, IDVS, SCISSOR_BOX));

      cs_update_vt_ctx(b) {
         cs_move64_to(b, cs_sr_reg64(b, IDVS, SCISSOR_BOX),
                      scissor.opaque[0] | (uint64_t)scissor.opaque[1] << 32);
      }
   }

   uint32_t render_view_mask = cmdbuf->state.gfx.render.view_mask;
   uint32_t render_layer_count = cmdbuf->state.gfx.render.layer_count;

   /* If render_layer_count is known (non-zero), assert that base_layer and
    * layer_count stay in bounds so we don't select an invalid tiler descriptor
    * or view mask.
    */
   assert(base_layer <= render_layer_count || render_layer_count == 0);
   assert(layer_count <= render_layer_count - base_layer ||
          render_layer_count == 0);

   if (layer_count == 0) {
      assert(base_layer == 0);

#if PAN_ARCH >= 14
      cs_load32_to(b, layer, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context,
                            render.layer_count));

      /* view_mask is always 0, so we can set TILER_FLAGS2 outside of the
       * loop */
      struct mali_primitive_flags_2_packed tiler_flags_2;
      pan_pack(&tiler_flags_2, PRIMITIVE_FLAGS_2, cfg) {
         cfg.view_mask = 0;
      }
      cs_update_vt_ctx(b) {
         cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS2),
                      tiler_flags_2.opaque[0]);
      }

      cs_while(b, MALI_CS_CONDITION_GREATER, layer) {
         cs_add_imm32(b, layer, layer, -1);

         /* Dynamic set_run_fullscreen_tiler_flags(b, layer, 0)
          *
          * The only field that needs to be set in TILER_FLAGS is layer_index,
          * bits 24 to 32 */
         cs_update_vt_ctx(b) {
            cs_lshift_imm32(b, cs_sr_reg32(b, IDVS, TILER_FLAGS), layer, 24);
         }

         cs_trace_run_fullscreen(b, tracing_ctx, trace_regs, 0, draw_ptr);
      }
#else
      struct cs_index tiler_ctx_addr = cs_sr_reg64(b, IDVS, TILER_CTX);

      /* The two fields we want to read are adjacent, so we can issue a single
       * read */
      STATIC_ASSERT(
         offsetof(struct panvk_cs_subqueue_context, render.last_td_fullscreen_tiler_flags) ==
         offsetof(struct panvk_cs_subqueue_context, render.td_count) + 4);
      struct cs_index td_count = cs_extract32(b, render_ctx_values, 0);
      struct cs_index last_td_tiler_flags =
         cs_extract32(b, render_ctx_values, 1);

      cs_load64_to(b, render_ctx_values, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, render.td_count));

      cs_add_imm64(b, tiler_ctx_tmp, tiler_ctx_addr, 0);

      set_run_fullscreen_tiler_flags(b, MAX_LAYERS_PER_TILER_DESC, 0);

      cs_while(b, MALI_CS_CONDITION_GREATER, td_count) {
         cs_add_imm32(b, td_count, td_count, -1);

         cs_if(b, MALI_CS_CONDITION_EQUAL, td_count) {
            /* Last TD gets alternate tiler flags which may have a partial
             * view mask */
            cs_update_vt_ctx(b) {
                cs_add_imm32(b, cs_sr_reg32(b, IDVS, TILER_FLAGS),
                            last_td_tiler_flags, 0);
            }
         }

         cs_trace_run_fullscreen(b, tracing_ctx, trace_regs, 0, draw_ptr);

         cs_update_vt_ctx(b) {
            cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                         pan_size(TILER_CONTEXT));
         }
      }

      cs_update_vt_ctx(b) {
        cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_tmp, 0);
      }
#endif
   } else if (render_view_mask) {
      /* Multiview always fits inside a single tiler context */
      uint32_t view_mask =
         BITFIELD_RANGE(base_layer, layer_count) & render_view_mask;

      if (view_mask != 0) {
         set_run_fullscreen_tiler_flags(b, 0, view_mask);
         cs_trace_run_fullscreen(b, tracing_ctx, trace_regs, 0, draw_ptr);
      }
   } else {
#if PAN_ARCH >= 14
      for (uint32_t l = base_layer; l < base_layer + layer_count; l++) {
         set_run_fullscreen_tiler_flags(b, l, 0);
         cs_trace_run_fullscreen(b, tracing_ctx, trace_regs, 0, draw_ptr);
      }
#else
      /* RUN_FULLSCREEN uses IDVS.TILER_CTX and a view mask that is relative to
       * the tiler descriptor. */
      uint32_t first_td = base_layer / MAX_LAYERS_PER_TILER_DESC;
      uint32_t last_td =
         (base_layer + layer_count - 1) / MAX_LAYERS_PER_TILER_DESC;
      struct cs_index tiler_ctx_addr = cs_sr_reg64(b, IDVS, TILER_CTX);

      if (first_td) {
         cs_update_vt_ctx(b) {
            cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                     first_td * pan_size(TILER_CONTEXT));
         }
      }

      for (uint32_t td = first_td; td <= last_td; td++) {
         uint32_t td_base = td * MAX_LAYERS_PER_TILER_DESC;
         uint32_t first = MAX2(base_layer, td_base);
         uint32_t last =
            MIN2(base_layer + layer_count, td_base + MAX_LAYERS_PER_TILER_DESC);
         uint32_t view_mask = BITFIELD_RANGE(first - td_base, last - first);

         set_run_fullscreen_tiler_flags(b, 0, view_mask);
         cs_trace_run_fullscreen(b, tracing_ctx, trace_regs, 0, draw_ptr);

         if (td != last_td) {
            cs_update_vt_ctx(b) {
               cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                        pan_size(TILER_CONTEXT));
            }
         }
      }

      if (last_td) {
         cs_update_vt_ctx(b) {
            cs_add_imm64(b, tiler_ctx_addr, tiler_ctx_addr,
                     -(last_td * pan_size(TILER_CONTEXT)));
         }
      }
#endif
   }

   cs_update_vt_ctx(b) {
      cs_move_reg32(b, cs_sr_reg32(b, IDVS, TILER_FLAGS), tf_tmp);
#if PAN_ARCH >= 11
      cs_move_reg32(b, cs_sr_reg32(b, IDVS, TILER_FLAGS2), tf2_tmp);
#endif
#if PAN_ARCH >= 13
      cs_move_reg32(b, cs_sr_reg32(b, IDVS, DCD0), dcd0_tmp);
      cs_move_reg32(b, cs_sr_reg32(b, IDVS, DCD1), dcd1_tmp);
      cs_move_reg32(b, cs_sr_reg32(b, IDVS, DCD2), dcd2_tmp);
#endif
      if (ignore_scissor)
         cs_move_reg64(b, cs_sr_reg64(b, IDVS, SCISSOR_BOX), scissor_tmp);
   }
}

void
panvk_per_arch(cmd_fb_barrier)(struct panvk_cmd_buffer *cmdbuf)
{
   /* For inherited secondary cmdbufs, we fetch the layer count dynamically */
   if (cmdbuf->state.gfx.render.layer_count == 0 &&
       !inherits_render_ctx(cmdbuf))
      return;

   struct pan_ptr zsd = panvk_cmd_alloc_desc(cmdbuf, DEPTH_STENCIL);
   if (!zsd.gpu)
      return;

   pan_cast_and_pack(zsd.cpu, DEPTH_STENCIL, cfg) {
      cfg.stencil_test_enable = false;
      cfg.depth_write_enable = false;
      cfg.depth_function = MALI_FUNC_ALWAYS;
   };

   struct pan_ptr dcd = panvk_cmd_alloc_desc(cmdbuf, DRAW);
   if (!dcd.gpu)
      return;

   pan_cast_and_pack(dcd.cpu, DRAW, cfg) {
      cfg.flags_0.allow_forward_pixel_to_kill = false;
      cfg.flags_0.allow_forward_pixel_to_be_killed = false;
      cfg.flags_0.primitive_barrier = true;
      cfg.flags_0.occlusion_query = MALI_OCCLUSION_MODE_DISABLED;

      cfg.flags_2.read_mask = 0;
      cfg.flags_2.write_mask = 0;
#if PAN_ARCH >= 11
      cfg.flags_2.no_shader_depth_read = true;
      cfg.flags_2.no_shader_stencil_read = true;
#endif

      cfg.depth_stencil = zsd.gpu;
   };

   cmd_run_fullscreen(cmdbuf, dcd.gpu, true, 0,
                      cmdbuf->state.gfx.render.layer_count);
}

static void
flush_tiling(struct panvk_cmd_buffer *cmdbuf)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   if (!cmdbuf->state.gfx.render.tiler && !inherits_render_ctx(cmdbuf))
      return;

   /* Flush the tiling operations and signal the internal sync object. */
   cs_finish_tiling(b);

   /* We're relying on PANVK_SUBQUEUE_VERTEX_TILER being the first queue to
    * skip an ADD operation on the syncobjs pointer. */
   STATIC_ASSERT(PANVK_SUBQUEUE_VERTEX_TILER == 0);

#if PAN_ARCH >= 11
   struct cs_index sync_addr = cs_scratch_reg64(b, 0);
   struct cs_index add_val = cs_scratch_reg64(b, 2);
   bool vt_signals = true;

#if PAN_ARCH == 15
   vt_signals = !debug_get_option_g2_shared_sb() ||
                (debug_get_option_g2_pass_nosig() & 6) != 6;
#endif
   if (vt_signals) {
      cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, syncobjs));

      cs_move64_to(b, add_val, 1);
   }
   cs_vt_end(b, cs_defer_indirect());
#if PAN_ARCH == 15
   g2_pprof_stamp(cmdbuf, b, PPROF_VT_END, cs_defer_indirect());
   if (debug_get_option_g2_shared_sb()) {
      cs_emit(b, SHARED_SB_INC, I) {
         I.shared_entry = G2_TILING_SHARED_SB;
         I.defer_mode = MALI_CS_SHARED_SB_INCREMENT_DEFER_MODE_DEFER_INDIRECT;
      }
      if (debug_get_option_g2_pass_nosig() & 2)
         return;
   }
#endif
   panvk_instr_sync64_add(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER, true,
                          MALI_CS_SYNC_SCOPE_CSG, add_val, sync_addr,
                          cs_defer_indirect());
#else
   struct cs_index sync_addr = cs_scratch_reg64(b, 0);
   struct cs_index iter_sb = cs_scratch_reg32(b, 2);
   struct cs_index cmp_scratch = cs_scratch_reg32(b, 3);
   struct cs_index add_val = cs_scratch_reg64(b, 4);

   cs_load_to(b, cs_scratch_reg_tuple(b, 0, 3), cs_subqueue_ctx_reg(b),
              BITFIELD_MASK(3),
              offsetof(struct panvk_cs_subqueue_context, syncobjs));

   cs_move64_to(b, add_val, 1);

   cs_match_iter_sb(b, x, iter_sb, cmp_scratch) {
      cs_vt_end(b, cs_defer(SB_WAIT_ITER(x), SB_ID(DEFERRED_SYNC)));
      panvk_instr_sync64_add(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER, true,
                             MALI_CS_SYNC_SCOPE_CSG, add_val, sync_addr,
                             cs_defer(SB_WAIT_ITER(x), SB_ID(DEFERRED_SYNC)));
   }
#endif

   /* Update the vertex seqno. */
   ++cmdbuf->state.cs[PANVK_SUBQUEUE_VERTEX_TILER].relative_sync_point;
}

static void
wait_finish_tiling(struct panvk_cmd_buffer *cmdbuf)
{
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);
   struct cs_index vt_sync_addr = cs_scratch_reg64(b, 0);
   struct cs_index vt_sync_point = cs_scratch_reg64(b, 2);
   uint64_t rel_vt_sync_point =
      cmdbuf->state.cs[PANVK_SUBQUEUE_VERTEX_TILER].relative_sync_point;

#if PAN_ARCH == 15
   /* Pairs with the SHARED_SB_INC in flush_tiling, which only tiling render passes emit. */
   if (debug_get_option_g2_shared_sb() &&
       (cmdbuf->state.gfx.render.tiler || inherits_render_ctx(cmdbuf))) {
      cs_emit(b, SHARED_SB_DEC, I)
         I.shared_entry = G2_TILING_SHARED_SB;
      return;
   }
   if (panvk_per_arch(g2_sbw_wait)(cmdbuf, PANVK_SUBQUEUE_FRAGMENT,
                                   PANVK_SUBQUEUE_VERTEX_TILER, rel_vt_sync_point))
      return;
#endif

   cs_load64_to(b, vt_sync_addr, cs_subqueue_ctx_reg(b),
                offsetof(struct panvk_cs_subqueue_context, syncobjs));

   cs_add_imm64(b, vt_sync_point,
                cs_progress_seqno_reg(b, PANVK_SUBQUEUE_VERTEX_TILER),
                rel_vt_sync_point);

   panvk_instr_sync64_wait(cmdbuf, PANVK_SUBQUEUE_FRAGMENT, false,
                           MALI_CS_CONDITION_GREATER, vt_sync_point,
                           vt_sync_addr);
}

static uint32_t
calc_tiler_oom_handler_idx(struct panvk_cmd_buffer *cmdbuf)
{
   const struct pan_fb_layout *fb = &cmdbuf->state.gfx.render.fb.layout;
   const bool has_zs_crc_ext = render_needs_zs_crc_ext(cmdbuf);

   return get_tiler_oom_handler_idx(has_zs_crc_ext, fb->rt_count);
}

static void
setup_tiler_oom_ctx(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);
   /* Multiview FBD arrays contain only the enabled views. */
   uint32_t layer_count = calc_enabled_layer_count(cmdbuf);
   uint32_t td_count = DIV_ROUND_UP(layer_count, MAX_LAYERS_PER_TILER_DESC);

   struct cs_index counter = cs_scratch_reg32(b, 1);
   cs_move32_to(b, counter, 0);
   cs_store32(b, counter, cs_subqueue_ctx_reg(b),
              TILER_OOM_CTX_FIELD_OFFSET(counter));

   struct cs_index fbd_ptr_reg = cs_scratch_reg64(b, 6);
#if PAN_ARCH >= 14
   cs_add_imm64(b, fbd_ptr_reg, cs_sr_reg64(b, FRAGMENT, FBD_POINTER), 0);
#else
   const struct pan_fb_layout *fb = &render->fb.layout;
   const bool has_zs_crc_ext = render_needs_zs_crc_ext(cmdbuf);

   struct mali_framebuffer_pointer_packed fb_tag;
   pan_pack(&fb_tag, FRAMEBUFFER_POINTER, cfg) {
      cfg.zs_crc_extension_present = has_zs_crc_ext;
      cfg.render_target_count = fb->rt_count;
   }

   cs_add_imm64(b, fbd_ptr_reg, cs_sr_reg64(b, FRAGMENT, FBD_POINTER),
                -(int32_t)fb_tag.opaque[0]);
#endif

   /* The OOM handler may use both spill and final stores. Preserve every
    * possible CRC state address so the first IR invocation can invalidate them
    * all.
    */
   uint64_t crc_addrs[PAN_MAX_RTS * 2] = {};
   uint32_t crc_addr_count = 0;

   const struct pan_fb_store *stores[] = {
      &render->fb.spill.store,
      &render->fb.store,
   };

   for (uint32_t s = 0; s < ARRAY_SIZE(stores); s++) {
      for (uint32_t rt = 0; rt < render->fb.layout.rt_count; rt++) {
         const struct pan_fb_store_target *target = &stores[s]->rts[rt];
         uint64_t addr = target->store ? target->crc_header_addr : 0;

         if (!addr)
            continue;

         bool duplicate = false;
         for (uint32_t i = 0; i < crc_addr_count; i++) {
            if (crc_addrs[i] == addr) {
               duplicate = true;
               break;
            }
         }

         if (!duplicate)
            crc_addrs[crc_addr_count++] = addr;
      }
   }

   assert(crc_addr_count <= ARRAY_SIZE(crc_addrs));

   cs_move32_to(b, counter, crc_addr_count);
   cs_store32(b, counter, cs_subqueue_ctx_reg(b),
              TILER_OOM_CTX_FIELD_OFFSET(crc_header_addr_count));

   static_assert(ARRAY_SIZE(crc_addrs) % 4 == 0,
                 "crc_addrs must be a multiple of four");
   struct cs_index addr_regs = cs_scratch_reg_tuple(b, 8, 8);

   for (uint32_t base = 0; base < crc_addr_count; base += 4) {
      uint32_t n = MIN2(crc_addr_count - base, 4);

      for (uint32_t i = 0; i < n; i++) {
         cs_move64_to(b, cs_extract64(b, addr_regs, i * 2),
                      crc_addrs[base + i]);
      }

      cs_store(b, cs_scratch_reg_tuple(b, 8, n * 2), cs_subqueue_ctx_reg(b), BITFIELD_MASK(n * 2),
               TILER_OOM_CTX_FIELD_OFFSET(crc_header_addrs) +
                  base * sizeof(crc_addrs[0]));
   }

   cs_store64(b, fbd_ptr_reg, cs_subqueue_ctx_reg(b),
              TILER_OOM_CTX_FIELD_OFFSET(layer_fbd_ptr));

   for (uint32_t ir_pass = 0; ir_pass < PANVK_IR_PASS_COUNT; ir_pass++) {
      const uint32_t ir_descs_offset =
         TILER_OOM_CTX_FIELD_OFFSET(ir_descs) + (sizeof(uint64_t) * ir_pass);
      struct cs_index ir_fbds_reg = cs_scratch_reg64(b, 2);

      cs_move64_to(b, ir_fbds_reg, render->ir.fbds[ir_pass]);
      cs_store64(b, ir_fbds_reg, cs_subqueue_ctx_reg(b), ir_descs_offset);
   }

   struct cs_index td_count_reg = cs_scratch_reg32(b, 4);
   cs_move32_to(b, td_count_reg, td_count);
   cs_store32(b, td_count_reg, cs_subqueue_ctx_reg(b),
              TILER_OOM_CTX_FIELD_OFFSET(td_count));

   struct cs_index layer_count_index = cs_scratch_reg32(b, 5);
   cs_move32_to(b, layer_count_index, layer_count);
   cs_store32(b, layer_count_index, cs_subqueue_ctx_reg(b),
              TILER_OOM_CTX_FIELD_OFFSET(layer_count));

   cs_flush_stores(b);
}

static uint32_t
pack_32_2x16(uint16_t lo, uint16_t hi)
{
   return (((uint32_t)hi) << 16) | (uint32_t)lo;
}

#if PAN_ARCH == 15
static uint64_t
g2_ird_target_addr(const struct pan_image_view *iview,
                   struct pan_image_plane_ref pref)
{
   return GENX(pan_att_plane_addr)(pref, iview->first_level,
                                   iview->first_layer_or_z_slice);
}

/* IRD holds back a tile until the job before is done with it, but the CRC that decides whether the
 * tile has to be written at all is read earlier: it can still be that of what the job before is
 * about to replace, and a tile that goes back to that is dropped. Waiting for tile writeback does
 * not help. So a job that is not kept back by the command stream writes all its tiles if one before
 * it writes the same CRCs. False: that cannot be changed any more, the job has to be kept back.
 * PANVK_G2_IRD bit 7: leave it (negative control). */
static bool
g2_ird_no_crc_read(struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   const uint32_t count = calc_enabled_layer_count(cmdbuf);
   const uint32_t stride = calc_fbd_size(cmdbuf);
   const __typeof__(cmdbuf->state.g2_ird) *ird = &cmdbuf->state.g2_ird;
   struct pan_fb_crc_rt_info crc_info;
   bool written = ird->crc_any;

   if (!render_get_crc_info(cmdbuf, &crc_info))
      return true;
   for (uint32_t i = 0; i < ird->crc_n; i++)
      written |= ird->crc[i] == crc_info.header_addr;
   if (!written)
      return true;
   if (!render->fbds.cpu)
      return false;
   for (uint32_t i = 0; i < count; i++) {
      struct panvk_fb_layer_state *st = render->fbds.cpu + (size_t)i * stride;

      pan_unpack(&st->flags2, FRAGMENT_FLAGS_2, cur);
      cur.crc_read_enable = false;
      cur.empty_tile_read_enable = false;
      pan_pack(&st->flags2, FRAGMENT_FLAGS_2, cfg) {
         cfg = cur;
      }
   }
   return true;
}

/* PANVK_G2_IRD bit 0: list what the pass writes (depth, stencil, CRC and
 * color, in the vendor driver's order) as IRD buffers and ask for
 * image-region serialisation, so the hardware orders later fragment jobs
 * accessing them against this one. Passes it can't describe (layered,
 * multi-planar) leave FLAGS_3 at zero. The first fragment job of a command
 * buffer also waits for earlier tile writeback, as the vendor driver does. */
static void
g2_emit_ird_state(struct cs_builder *b, struct panvk_cmd_buffer *cmdbuf)
{
   const struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   const struct pan_fb_store *store = &render->fb.store;
   uint64_t ptrs[11];
   unsigned n = 0;
   bool ok = render->layer_count <= 1;

   if (ok && store->zs.store && store->zs.iview)
      ptrs[n++] = g2_ird_target_addr(
         store->zs.iview, pan_image_view_get_zs_plane(store->zs.iview));
   if (ok && store->s.store && store->s.iview)
      ptrs[n++] = g2_ird_target_addr(
         store->s.iview, pan_image_view_get_s_plane(store->s.iview));

   struct pan_fb_crc_rt_info crc_info;
   if (ok && render_get_crc_info(cmdbuf, &crc_info))
      ptrs[n++] = crc_info.header_addr;

   for (unsigned i = 0; ok && i < render->fb.layout.rt_count; i++) {
      const struct pan_fb_store_target *rt = &store->rts[i];

      if (!rt->store || !rt->iview)
         continue;
      if (n == ARRAY_SIZE(ptrs) ||
          util_format_get_num_planes(rt->iview->format) > 1) {
         ok = false;
         break;
      }
      ptrs[n++] = g2_ird_target_addr(rt->iview,
                                     pan_image_view_get_color_plane(rt->iview));
   }

   if (!ok)
      n = 0;

   cmdbuf->state.g2_ird.cur_n = n;
   memcpy(cmdbuf->state.g2_ird.cur, ptrs, n * sizeof(ptrs[0]));

   for (unsigned i = 0; i < ARRAY_SIZE(ptrs); i++) {
      cs_move64_to(b, cs_reg64(b, MALI_FRAGMENT_SR_IRD_BUFFER_POINTER_0 + 2 * i),
                   i < n ? ptrs[i] : 0);
   }

   /* A barrier before this job left the fragment self-wait to it. */
   __typeof__(cmdbuf->state.g2_ird) *ird = &cmdbuf->state.g2_ird;
   const unsigned mode = panvk_per_arch(g2_ird_mode)();
   const unsigned jobs = ird->set_any ? ird->set_jobs : 0;
   const bool same = ok && jobs && !ird->set_mixed && !ird->set_self && n == ird->set_n &&
                     !memcmp(ptrs, ird->set, n * sizeof(ptrs[0]));
   ird->decision = G2_IRD_NONE;
   if (ird->owed && jobs) {
      if (ird->force_drain)
         ird->decision = G2_IRD_DRAIN;
      else if (ok && ((same && !(mode & 64)) || (mode & 4)))
         ird->decision = G2_IRD_SKIP;
      else if (ok && (mode & 8) && jobs == 1)
         ird->decision = G2_IRD_WB;
      else
         ird->decision = G2_IRD_DRAIN;
   }
   /* Also without a barrier: the one that covers this job can have been left to a job in between
    * that waits for tile writeback only. */
   if (ird->decision != G2_IRD_DRAIN && !(mode & 128) && !g2_ird_no_crc_read(cmdbuf))
      ird->decision = G2_IRD_DRAIN;
   const bool wb_wait = !ird->started || ird->decision == G2_IRD_WB;

   struct mali_fragment_flags_3_packed flags3 = {0};
   if (ok) {
      pan_pack(&flags3, FRAGMENT_FLAGS_3, cfg) {
         cfg.ird_serialize = MALI_IRD_SERIALIZE_MODE_IMAGE_REGION;
         cfg.ird_tile_writeback_wait = wb_wait;
      }
   }
   cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, FLAGS_3), flags3.opaque[0]);
   cmdbuf->state.g2_ird.cur_ok = ok;
}
#endif

#if PAN_ARCH >= 14
static void
cs_emit_static_fragment_state(struct cs_builder *b,
                              struct panvk_cmd_buffer *cmdbuf)
{
   /* Emit the static fragment staging registers. These don't change per-layer. */

   const struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;
   const struct pan_fb_layout *fb = &render->fb.layout;

   const uint8_t sample_count = render->fb.layout.sample_count;

   const struct pan_fb_bbox fb_area_px =
      pan_fb_bbox_from_xywh(0, 0, fb->width_px, fb->height_px);
   struct pan_fb_bbox bbox_px =
      pan_fb_bbox_clamp(fb->tiling_area_px, fb_area_px);

   assert(pan_fb_bbox_is_valid(fb->tiling_area_px));
#if PAN_ARCH == 15
   const int64_t skip = debug_get_option_g2_frag_skip();
   if (skip > 0 &&
       fb->render_area_px.max_x - fb->render_area_px.min_x + 1 == skip / 10000 &&
       fb->render_area_px.max_y - fb->render_area_px.min_y + 1 == skip % 10000) {
      bbox_px.max_x = MIN2(bbox_px.max_x, bbox_px.min_x + 15);
      bbox_px.max_y = MIN2(bbox_px.max_y, bbox_px.min_y + 15);
   }
#endif

   struct mali_fragment_bounding_box_packed bbox;
   pan_pack(&bbox, FRAGMENT_BOUNDING_BOX, cfg) {
      cfg.bound_min_x = bbox_px.min_x;
      cfg.bound_min_y = bbox_px.min_y;
      cfg.bound_max_x = bbox_px.max_x;
      cfg.bound_max_y = bbox_px.max_y;
   }

   struct mali_frame_size_packed frame_size;
   pan_pack(&frame_size, FRAME_SIZE, cfg) {
      cfg.width = fb->width_px;
      cfg.height = fb->height_px;
   }

   cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MIN),
                bbox.opaque[0]);
   cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MAX),
                bbox.opaque[1]);
   cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, FRAME_SIZE), frame_size.opaque[0]);
   cs_move64_to(
      b, cs_sr_reg64(b, FRAGMENT, SAMPLE_POSITION_ARRAY_POINTER),
      dev->sample_positions->addr.dev +
         pan_sample_positions_offset(pan_sample_pattern(sample_count)));

   /* Flags 1 */
   struct mali_fragment_flags_1_packed flags1;
   pan_pack(&flags1, FRAGMENT_FLAGS_1, cfg) {
      cfg.sample_count = fb->sample_count;
      cfg.sample_pattern = pan_sample_pattern(fb->sample_count);
      cfg.effective_tile_size = fb->tile_size_px;
      cfg.point_sprite_coord_origin_max_y = false;
      cfg.first_provoking_vertex = get_first_provoking_vertex(cmdbuf);
#if PAN_ARCH == 15
      cfg.blend_suppress_inf = true;
      cfg.blend_suppress_nan = true;
      cfg.blend_suppress_signed_zero = true;
#endif

      assert(fb->rt_count > 0);
      cfg.render_target_count = fb->rt_count;
      cfg.color_buffer_allocation = fb->tile_rt_alloc_B;
   }
   cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, FLAGS_1), flags1.opaque[0]);
   if (g2_log_rt())
      mesa_logi("panvk-rt: flags1 %08x", flags1.opaque[0]);

   /* If we don't know what provoking vertex mode the application wants yet,
    * leave space to patch it later */
   if (cmdbuf->state.gfx.render.first_provoking_vertex == U_TRISTATE_UNSET) {
      cs_maybe(b, &cmdbuf->state.gfx.render.maybe_set_fbds_provoking_vertex)
      {
         /* provoking_vertex flag is bit 14 of Fragment Flags 1. */
         cs_add_imm32(b, cs_sr_reg32(b, FRAGMENT, FLAGS_1),
                      cs_sr_reg32(b, FRAGMENT, FLAGS_1), -(1 << 14));
      }
   }

#if PAN_ARCH == 15
   if (panvk_per_arch(g2_ird_mode)()) {
      g2_emit_ird_state(b, cmdbuf);
   } else if (PANVK_DEBUG(CS)) {
      /* The register poisoning at command buffer end covers them. */
      for (unsigned i = MALI_FRAGMENT_SR_FLAGS_3;
           i <= MALI_FRAGMENT_SR_IRD_BUFFER_POINTER_10 + 1; i++)
         cs_move32_to(b, cs_reg32(b, i), 0);
   }
#endif

   /* Leave the remaining RUN_FRAGMENT2 staging registers as zero. */
}
#endif /* PAN_ARCH >= 14 */



static VkResult
issue_fragment_jobs(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct cs_tracing_ctx *tracing_ctx =
      &cmdbuf->state.cs[PANVK_SUBQUEUE_FRAGMENT].tracing;
   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_FRAGMENT);
   bool has_oq_chain = cmdbuf->state.gfx.render.oq.chain != 0;
#if PAN_ARCH == 15
   if (has_oq_chain)
      panvk_g2_rec_stat(PANVK_G2_REC_OQ_CHAIN);
#endif

   /* Now initialize the fragment bits. */
   cs_update_frag_ctx(b) {
#if PAN_ARCH >= 14
      cs_emit_static_fragment_state(b, cmdbuf);
#else
      const struct pan_fb_layout *fb = &cmdbuf->state.gfx.render.fb.layout;
      cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MIN),
                   pack_32_2x16(fb->tiling_area_px.min_x,
                                fb->tiling_area_px.min_y));
      cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MAX),
                   pack_32_2x16(fb->tiling_area_px.max_x,
                                fb->tiling_area_px.max_y));
#endif
   }

#if PAN_ARCH == 15
   const unsigned ird_mode = panvk_per_arch(g2_ird_mode)();
   if (ird_mode) {
      __typeof__(cmdbuf->state.g2_ird) *ird = &cmdbuf->state.g2_ird;
      const bool same =
         ird->cur_ok && ird->set_any && !ird->set_mixed &&
         ird->cur_n == ird->set_n &&
         !memcmp(ird->cur, ird->set, ird->cur_n * sizeof(ird->cur[0]));

      /* A barrier left this job's ordering to IRD (decided in
       * g2_emit_ird_state()): fine for its own targets, but it may write
       * what earlier jobs sample, or not use IRD at all. */
      switch (ird->decision) {
      case G2_IRD_SKIP:
         panvk_g2_rec_stat(PANVK_G2_REC_IRD_SAME);
         break;
      case G2_IRD_WB:
         panvk_g2_rec_stat(PANVK_G2_REC_IRD_WB);
         ird->set_any = false;
         break;
      case G2_IRD_DRAIN:
         panvk_g2_rec_stat(ird->cur_ok ? PANVK_G2_REC_IRD_DIFF
                                       : PANVK_G2_REC_IRD_NOK);
         cs_wait_slots(b, dev->csf.sb.all_iters_mask);
         ird->set_any = false;
         ird->crc_any = false;
         ird->crc_n = 0;
         break;
      default:
         break;
      }
      struct pan_fb_crc_rt_info crc_info;
      if (render_get_crc_info(cmdbuf, &crc_info)) {
         unsigned k = 0;

         while (k < ird->crc_n && ird->crc[k] != crc_info.header_addr)
            k++;
         if (k == ARRAY_SIZE(ird->crc))
            ird->crc_any = true;
         else if (k == ird->crc_n)
            ird->crc[ird->crc_n++] = crc_info.header_addr;
      }
      if (!ird->set_any) {
         ird->set_self = false;
         ird->set_any = true;
         ird->set_jobs = 1;
         ird->set_mixed = !ird->cur_ok;
         ird->set_n = ird->cur_n;
         memcpy(ird->set, ird->cur, ird->cur_n * sizeof(ird->cur[0]));
      } else {
         ird->set_jobs++;
         if (!same)
            ird->set_mixed = true;
      }
      const struct pan_fb_store *store = &cmdbuf->state.gfx.render.fb.store;
      if ((cmdbuf->state.g2_self.read & 2) && (store->zs.store || store->s.store))
         ird->set_self = true;
      for (unsigned i = 0; (cmdbuf->state.g2_self.read & 1) && i < ARRAY_SIZE(store->rts); i++)
         ird->set_self |= store->rts[i].store;
      if (!ird->cur_ok)
         ird->need_drain = true;
      /* Nothing was waited for: a job that writes something else still has to. */
      ird->owed = ird->decision == G2_IRD_SKIP;
      ird->force_drain = false;
      ird->started = true;
   }
#endif

   bool simul_use =
      cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;

   /* The only bit we patch in FBDs is the tiler pointer. If tiler is not
    * involved (clear job) or if the update can happen in place (not
    * simultaneous use of the command buffer), we can avoid the
    * copy. */
   bool needs_tiling =
      cmdbuf->state.gfx.render.tiler || inherits_render_ctx(cmdbuf);

   /* If the command buffer can run in parallel on different queues, we need
    * to make sure each instance has its own descriptors, unless tiling is
    * not needed (AKA RUN_FRAGMENT used for clears), because then the FBD
    * descriptors are constant (no need to patch them at runtime). */
   bool free_render_descs = simul_use && needs_tiling;
   uint32_t fbd_sz = calc_fbd_size(cmdbuf);
   uint32_t td_count = 0;
   if (needs_tiling) {
      td_count = DIV_ROUND_UP(cmdbuf->state.gfx.render.layer_count,
                              MAX_LAYERS_PER_TILER_DESC);
   }

   panvk_g2_rec_stat(PANVK_G2_REC_PASSES);

   /* Update the Tiler OOM context */
   setup_tiler_oom_ctx(cmdbuf);

   /* Enable the oom handler before waiting for the vertex/tiler work.
    * At this point, the tiler oom context has been set up with the correct
    * state for this renderpass, so it's safe to enable. */
   struct cs_index addr_reg = cs_scratch_reg64(b, 0);
   struct cs_index length_reg = cs_scratch_reg32(b, 2);
   uint32_t handler_idx = calc_tiler_oom_handler_idx(cmdbuf);
   uint64_t handler_addr = dev->tiler_oom.handlers_bo->addr.dev +
                           handler_idx * dev->tiler_oom.handler_stride;
   cs_move64_to(b, addr_reg, handler_addr);
   cs_move32_to(b, length_reg, dev->tiler_oom.handler_stride);
   cs_set_exception_handler(b, MALI_CS_EXCEPTION_TYPE_TILER_OOM, addr_reg,
                            length_reg);

   /* Wait for the tiling to be done before submitting the fragment job. */
   wait_finish_tiling(cmdbuf);

   /* Disable the oom handler once the vertex/tiler work has finished.
    * We need to disable the handler at this point as the vertex/tiler subqueue
    * might continue on to the next renderpass and hit an out-of-memory
    * exception prior to the fragment subqueue setting up the tiler oom context
    * for the next renderpass.
    * By disabling the handler here, any exception will be left pending until a
    * new hander is registered, at which point the correct state has been set
    * up. */
   cs_move64_to(b, addr_reg, 0);
   cs_move32_to(b, length_reg, 0);
   cs_set_exception_handler(b, MALI_CS_EXCEPTION_TYPE_TILER_OOM, addr_reg,
                            length_reg);

   /* Applications tend to forget to describe subpass dependencies, especially
    * when it comes to write -> read dependencies on attachments. The
    * proprietary driver forces "others" invalidation as a workaround, and this
    * invalidation even became implicit (done as part of the RUN_FRAGMENT) on
    * v13+. We don't do that in panvk, but we provide a debug flag to help
    * identify those issues. */
   if (PANVK_DEBUG(IMPLICIT_OTHERS_INV)) {
      cs_flush_caches(b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_NONE,
                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE, length_reg,
                      cs_defer(0x0, SB_ID(IMM_FLUSH)));
      cs_wait_slot(b, SB_ID(IMM_FLUSH));
   }

#if PAN_ARCH == 15
   g2_pprof_stamp(cmdbuf, b, PPROF_FRAG_BEGIN, cs_now());
#endif

   struct cs_index fbd_pointer = cs_sr_reg64(b, FRAGMENT, FBD_POINTER);

   if (cmdbuf->state.gfx.render.layer_count <= 1) {
#if PAN_ARCH >= 14
      cs_update_frag_ctx(b)
         cs_emit_layer_fragment_state(b, fbd_pointer);
      cs_trace_run_fragment2(b, tracing_ctx, cs_scratch_reg_tuple(b, 0, 4),
                             false, MALI_TILE_RENDER_ORDER_Z_ORDER);
#else
      cs_trace_run_fragment(b, tracing_ctx, cs_scratch_reg_tuple(b, 0, 4),
                            false, MALI_TILE_RENDER_ORDER_Z_ORDER);
#endif
   } else {
      struct cs_index run_fragment_regs = cs_scratch_reg_tuple(b, 0, 4);
      struct cs_index remaining_layers = cs_scratch_reg32(b, 4);

      cs_move32_to(b, remaining_layers, calc_enabled_layer_count(cmdbuf));
      cs_while(b, MALI_CS_CONDITION_GREATER, remaining_layers) {
         cs_add_imm32(b, remaining_layers, remaining_layers, -1);

#if PAN_ARCH >= 14
         cs_update_frag_ctx(b)
            cs_emit_layer_fragment_state(b, fbd_pointer);
         cs_trace_run_fragment2(b, tracing_ctx, run_fragment_regs, false,
                                MALI_TILE_RENDER_ORDER_Z_ORDER);
#else
         cs_trace_run_fragment(b, tracing_ctx, run_fragment_regs, false,
                               MALI_TILE_RENDER_ORDER_Z_ORDER);
#endif

         cs_update_frag_ctx(b)
            cs_add_imm64(b, fbd_pointer, fbd_pointer, fbd_sz);
      }
   }

#if PAN_ARCH == 10
   /* CRC becomes valid only after full-frame fragment completion without IR. */
   mark_crc_valid_after_fragment(b, cmdbuf);
#endif


   struct cs_index sync_addr = cs_scratch_reg64(b, 0);
   struct cs_index sb_update_scratch_regs = cs_scratch_reg_tuple(b, 2, 2);
   struct cs_index add_val = cs_scratch_reg64(b, 4);
   struct cs_index add_val_lo = cs_scratch_reg32(b, 4);
   struct cs_index ringbuf_sync_addr = cs_scratch_reg64(b, 6);
   struct cs_index release_sz = cs_scratch_reg32(b, 8);

   struct cs_index completed = cs_scratch_reg_tuple(b, 10, 4);
   struct cs_index completed_top = cs_scratch_reg64(b, 10);
   struct cs_index completed_bottom = cs_scratch_reg64(b, 12);
   struct cs_index cur_tiler = cs_reg64(b, PANVK_CS_REG_TILER_DESC_PTR);
   struct cs_index tiler_count = cs_reg32(b, 60);
   struct cs_index oq_chain = cs_scratch_reg64(b, 10);
   struct cs_index oq_chain_lo = cs_scratch_reg32(b, 10);
   struct cs_index oq_syncobj = cs_scratch_reg64(b, 12);

   cs_move64_to(b, add_val, 1);

   if (free_render_descs) {
      cs_move32_to(b, release_sz, calc_render_descs_size(cmdbuf));
      cs_load64_to(b, ringbuf_sync_addr, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context,
                            render.desc_ringbuf.syncobj));
   }

   cs_move32_to(b, tiler_count, td_count);

#if PAN_ARCH == 15
   if ((debug_get_option_g2_pass_nosig() & 5) != 5)
#endif
   {
      cs_load64_to(b, sync_addr, cs_subqueue_ctx_reg(b),
                   offsetof(struct panvk_cs_subqueue_context, syncobjs));
      cs_add_imm64(b, sync_addr, sync_addr,
                   PANVK_SUBQUEUE_FRAGMENT * sizeof(struct panvk_cs_sync64));
   }

   cs_iter_sb_update(cmdbuf, PANVK_SUBQUEUE_FRAGMENT, sb_update_scratch_regs,
                     sb_upd_ctx) {
      /* We wait on the current iter, but we signal the next one, so that
       * the next FINISH_FRAGMENT can't start until this one is done (required
       * to guarantee that used heap chunks won't be released prematurely).
       * No need to wait for sb_upd_ctx.next_sb, this is taken care of in
       * the cs_iter_sb_update() preamble.
       */
#if PAN_ARCH >= 11
      const struct cs_async_op async = cs_defer_indirect();

      cs_set_state(b, MALI_CS_SET_STATE_TYPE_SB_SEL_DEFERRED,
                   sb_upd_ctx.regs.next_sb);
#else
      struct cs_async_op async =
         cs_defer(SB_WAIT_ITER(sb_upd_ctx.cur_sb), SB_ITER(sb_upd_ctx.next_sb));
#endif

      if (td_count == 1) {
         cs_load_to(b, completed, cur_tiler, BITFIELD_MASK(4), 40);
         cs_finish_fragment(b, true, completed_top, completed_bottom, async);
      } else if (td_count > 1) {
         cs_while(b, MALI_CS_CONDITION_GREATER, tiler_count) {
            cs_load_to(b, completed, cur_tiler, BITFIELD_MASK(4), 40);
            cs_finish_fragment(b, false, completed_top, completed_bottom,
                               async);
            cs_update_frag_ctx(b)
               cs_add_imm64(b, cur_tiler, cur_tiler, pan_size(TILER_CONTEXT));
            cs_add_imm32(b, tiler_count, tiler_count, -1);
         }
         cs_frag_end(b, async);
      }

#if PAN_ARCH >= 11
      cs_set_state_imm32(b, MALI_CS_SET_STATE_TYPE_SB_SEL_DEFERRED,
                         SB_ID(DEFERRED_SYNC));
#else
      async = cs_defer(SB_WAIT_ITER(sb_upd_ctx.cur_sb), SB_ID(DEFERRED_SYNC));
#endif

      if (free_render_descs) {
         cs_sync32_add(b, true, MALI_CS_SYNC_SCOPE_CSG, release_sz,
                       ringbuf_sync_addr, async);
      }

      if (has_oq_chain) {
         struct cs_index flush_id = oq_chain_lo;
         cs_move32_to(b, flush_id, 0);

#if PAN_ARCH >= 11
         /* FLUSH_CACHE2 is part of the deferred group so we need to
          * temporarily set DEFERRED_FLUSH here to use the right scoreboard in
          * indirect mode */
         cs_set_state_imm32(b, MALI_CS_SET_STATE_TYPE_SB_SEL_DEFERRED,
                            SB_ID(DEFERRED_FLUSH));
#else
         async = cs_defer(SB_WAIT_ITER(sb_upd_ctx.cur_sb), SB_ID(DEFERRED_FLUSH));
#endif
         cs_flush_caches(b, MALI_CS_FLUSH_MODE_CLEAN, MALI_CS_FLUSH_MODE_CLEAN,
                         MALI_CS_OTHER_FLUSH_MODE_NONE, flush_id, async);
#if PAN_ARCH >= 11
         cs_set_state_imm32(b, MALI_CS_SET_STATE_TYPE_SB_SEL_DEFERRED,
                            SB_ID(DEFERRED_SYNC));
#else
         async = cs_defer(SB_WAIT_ITER(sb_upd_ctx.cur_sb), SB_ID(DEFERRED_SYNC));
#endif

         cs_load64_to(b, oq_chain, cs_subqueue_ctx_reg(b),
                      offsetof(struct panvk_cs_subqueue_context, render.oq_chain));

         /* For WAR dependency on subqueue_context.render.oq_chain. */
         cs_flush_loads(b);

         /* We use oq_syncobj as a placeholder to reset the oq_chain. */
         cs_move64_to(b, oq_syncobj, 0);
         cs_store64(b, oq_syncobj, cs_subqueue_ctx_reg(b),
                    offsetof(struct panvk_cs_subqueue_context, render.oq_chain));

         cs_single_link_list_for_each_from(b, oq_chain,
                                           struct panvk_cs_occlusion_query, node) {
            cs_load64_to(b, oq_syncobj, oq_chain,
                         offsetof(struct panvk_cs_occlusion_query, syncobj));
            cs_sync32_set(b, true, MALI_CS_SYNC_SCOPE_CSG, add_val_lo, oq_syncobj,
                          cs_defer(SB_MASK(DEFERRED_FLUSH), SB_ID(DEFERRED_SYNC)));
         }
      }

#if PAN_ARCH == 15
      g2_pprof_stamp(cmdbuf, b, PPROF_FRAG_END, async);
      g2_pprof_done(cmdbuf);
      if (!(debug_get_option_g2_pass_nosig() & 1))
#endif
      panvk_instr_sync64_add(cmdbuf, PANVK_SUBQUEUE_FRAGMENT, true,
                             MALI_CS_SYNC_SCOPE_CSG, add_val, sync_addr, async);
   }

   /* Update the ring buffer position. */
   if (free_render_descs) {
      cs_render_desc_ringbuf_move_ptr(b, calc_render_descs_size(cmdbuf),
                                      !tracing_ctx->enabled);
   }

   /* Update the frag seqno. */
#if PAN_ARCH == 15
   if (!(debug_get_option_g2_pass_nosig() & 1))
#endif
   ++cmdbuf->state.cs[PANVK_SUBQUEUE_FRAGMENT].relative_sync_point;


   return VK_SUCCESS;
}

#if PAN_ARCH == 15
/* The fragment job of a group of passes was recorded: whoever still has to wait for work of theirs
 * waits for a sync point past it. */
static void
g2_pm_recorded(struct panvk_cmd_buffer *cmdbuf)
{
   __typeof__(cmdbuf->state.g2_pm) *pm = &cmdbuf->state.g2_pm;
   const uint32_t f = PANVK_SUBQUEUE_FRAGMENT;
   const int32_t point = ++cmdbuf->state.cs[f].relative_sync_point;

   for (uint32_t i = 0; i < PANVK_SUBQUEUE_COUNT; i++) {
      __typeof__(cmdbuf->state.g2_lazy) *lazy = &cmdbuf->state.g2_lazy;
      int32_t *waited = &cmdbuf->state.g2_quiet.waited[i][f];
      const bool pending = (lazy->mask[i] & BITFIELD_BIT(f)) && lazy->sync_point[i][f] > pm->base;

      if (i == f)
         continue;
      if (pending)
         lazy->sync_point[i][f] = point;
      if (*waited > pm->base)
         *waited = pending ? point : pm->base;
   }
   cmdbuf->state.g2_quiet.pos[f] = 0;
   cmdbuf->state.g2_ird.owed |= pm->next_owed;
   pm->next_owed = false;

   if (pm->others) {
      /* Tokens for the job wait for this, too (g2_sbw_wait()). */
      struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, f);
      struct cs_index flush_id = cs_scratch_reg32(b, 0);

      cs_move32_to(b, flush_id, 0);
      cs_flush_caches(b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_NONE, pm->others, flush_id,
                      cs_defer(dev->csf.sb.all_iters_mask, SB_ID(DEFERRED_FLUSH)));
      pm->others = MALI_CS_OTHER_FLUSH_MODE_NONE;
   }
}

static void
g2_pm_issue(struct panvk_cmd_buffer *cmdbuf)
{
   __typeof__(cmdbuf->state.g2_lazy) *lazy = &cmdbuf->state.g2_lazy;
   const bool suppress = lazy->suppress, in_render = lazy->in_render;

   /* As at the end of a pass: the fragment subqueue does the waits left pending for it, the
    * vertex/tiler subqueue does not. */
   lazy->suppress = false;
   lazy->in_render = true;

   const struct g2_unused_att u = g2_find_unused_attachments(cmdbuf);

   if (u.zs_nostore || u.zs_nopreload || u.rt_nopreload || u.rt_nostore)
      g2_skip_unused_attachments(cmdbuf, u);
   flush_tiling(cmdbuf);
   issue_fragment_jobs(cmdbuf);
   g2_pm_recorded(cmdbuf);

   cmdbuf->state.gfx.render.tiler = 0;
   cmdbuf->state.gfx.render.fbds = (struct pan_ptr){0};
   lazy->suppress = suppress;
   lazy->in_render = in_render;
}

void
panvk_per_arch(g2_pm_close)(struct panvk_cmd_buffer *cmdbuf, unsigned why)
{
   __typeof__(cmdbuf->state.g2_pm) *pm = &cmdbuf->state.g2_pm;
   __typeof__(cmdbuf->state.g2_ird) *ird = &cmdbuf->state.g2_ird;
   const bool barrier_ok = pm->barrier_ok, owed = ird->owed;

   assert(pm->hold && !pm->cont);
   panvk_g2_rec_stat(PANVK_G2_REC_PM_CLOSE + why);
   cmdbuf->state.g2_pprof.why = why;
   panvk_g2_trace("passclose why=%u", why);
   pm->hold = pm->barrier_ok = false;
   cmdbuf->state.gfx.render.tiler = pm->tiler;
   cmdbuf->state.gfx.render.fbds = pm->fbds;
   /* What barriers after the passes left to the next job stays with that. */
   ird->owed = pm->owed;
   g2_pm_issue(cmdbuf);
   ird->owed |= owed;
   pm->barrier_ok = barrier_ok;
}

void
panvk_per_arch(g2_pm_split)(struct panvk_cmd_buffer *cmdbuf, unsigned why, bool after)
{
   __typeof__(cmdbuf->state.g2_pm) *pm = &cmdbuf->state.g2_pm;
   __typeof__(cmdbuf->state.g2_ird) *ird = &cmdbuf->state.g2_ird;
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;

   assert(pm->cont && !pm->hold);
   panvk_g2_rec_stat(PANVK_G2_REC_PM_SPLIT + why);
   cmdbuf->state.g2_pprof.why = 32 + why;
   panvk_g2_trace("passsplit why=%u", why);
   pm->cont = false;
   pm->bytes = 0;
   ird->owed |= pm->owed;
   g2_pm_issue(cmdbuf);

   /* The rest of the pass begins as it would have, without the vkCmdBeginRendering of its own. */
   panvk_per_arch(cmd_init_render_state)(cmdbuf, &pm->info);
   render->g2_zs_dirty = render->g2_zs_used = render->g2_zs_read = false;
   render->g2_rt_dirty = render->g2_rt_read = 0;
   ird->owed = true;
   ird->force_drain = after;
}

/* At the end of a render pass: hold its fragment job back for the next one to go on with? */
static bool
g2_pm_try_hold(struct panvk_cmd_buffer *cmdbuf)
{
   __typeof__(cmdbuf->state.g2_pm) *pm = &cmdbuf->state.g2_pm;
   struct panvk_rendering_state *render = &cmdbuf->state.gfx.render;

   /* While the job is held, compute work can wait for the vertex/tiler subqueue, which may be out
    * of tiler memory, and the fragment subqueue for that compute work, before it gets to where it
    * frees tiler memory. So what a group has drawn has to fit in the tiler heap for sure, counting
    * a vertex for every index (g2_pm_heap_bytes()). That has 1024 chunks of 2 MB at most
    * (PANVK_G2_TILER_MAX_CHUNKS), but what it once grew to stays allocated. */
   const uint64_t limit = debug_get_option_g2_merge_mb()
                             ? (uint64_t)MIN2(debug_get_option_g2_merge_mb(), 512) << 20 : 256 * 1024;
   const uint32_t max_passes = debug_get_option_g2_merge_mb() ? debug_get_option_g2_merge_passes() : 64;
   enum panvk_g2_pm_no no = PANVK_G2_PM_OK;
   if (!render->tiler || !render->fbds.gpu || !render->fbds.cpu)
      no = PANVK_G2_PM_NO_EMPTY;
   else if (cmdbuf->state.g2_self.read) /* another pass might write what this samples in some tile */
      no = PANVK_G2_PM_NO_SELF;
   else if (render->oq.chain || cmdbuf->state.gfx.occlusion_query.syncobj ||
            cmdbuf->state.gfx.prims_generated_query.syncobj || cmdbuf->state.deferred_timestamps)
      no = PANVK_G2_PM_NO_QUERY;
   else if (pm->bytes > limit || (pm->cont && pm->passes >= max_passes))
      no = PANVK_G2_PM_NO_SIZE;
   /* Once the shared job is recorded, g2_oq_settle() sees to the queries of all its passes. A
    * query still active after the pass was refused above. */
   else if (pm->known && render->oq.last &&
            !panvk_per_arch(g2_oq_defer)(cmdbuf, render->oq.last, 1))
      no = PANVK_G2_PM_NO_QUERY;
   cmdbuf->state.g2_pprof.passes++;
   if (!pm->known || no != PANVK_G2_PM_OK) {
      cmdbuf->state.g2_pprof.why = 64 + (pm->known ? no : PANVK_G2_PM_NO_COUNT + 1);
      if (pm->known)
         panvk_g2_rec_stat(PANVK_G2_REC_PM_NO + no);
      return false;
   }

   if (!pm->cont) {
      pm->passes = 0;
      pm->owed = pm->next_owed = false;
      pm->others = MALI_CS_OTHER_FLUSH_MODE_NONE;
      pm->base = cmdbuf->state.cs[PANVK_SUBQUEUE_FRAGMENT].relative_sync_point;
   }
   pm->passes++;
   pm->owed |= cmdbuf->state.g2_ird.owed;
   cmdbuf->state.g2_ird.owed = false;
   pm->tiler = render->tiler;
   pm->fbds = render->fbds;
   pm->hold = true;
   pm->cont = false;
   render->tiler = 0;
   render->fbds = (struct pan_ptr){0};
   render->flags = 0;
   render->suspended = false;
   memset(&render->oq, 0, sizeof(render->oq));
   /* The fragment subqueue has work the next barrier has to signal for, not recorded though. */
   cmdbuf->state.g2_quiet.pos[PANVK_SUBQUEUE_FRAGMENT] = 0;
   cmdbuf->state.g2_lazy.in_render = false;
   panvk_g2_rec_stat(PANVK_G2_REC_PM_HOLD);
   return true;
}
#endif

static void
handle_deferred_queries(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);

   /* They may come from a command buffer that suspended this render pass: this one signals them. */
   cmdbuf->state.contains_timestamp_queries = true;

   for (uint32_t sq = 0; sq < PANVK_SUBQUEUE_COUNT; ++sq) {
      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, sq);
      struct cs_index current = cs_scratch_reg64(b, 0);
      struct cs_index reports = cs_scratch_reg64(b, 2);
      struct cs_index next = cs_scratch_reg64(b, 4);
      int offset = sizeof(uint64_t) * sq;

      cs_load64_to(
         b, current, cs_subqueue_ctx_reg(b),
         offsetof(struct panvk_cs_subqueue_context, render.ts_chain.head));

      cs_while(b, MALI_CS_CONDITION_NEQUAL, current) {

         cs_load64_to(b, reports, current,
                      offsetof(struct panvk_cs_timestamp_query, reports));

         cs_if(b, MALI_CS_CONDITION_NEQUAL, reports)
            cs_store_state(b, reports, offset, MALI_CS_STATE_TIMESTAMP,
                           cs_defer(dev->csf.sb.all_iters_mask, SB_ID(LS)));

         cs_load64_to(b, next, current,
                      offsetof(struct panvk_cs_timestamp_query, node.next));

         if (sq == PANVK_QUERY_TS_INFO_SUBQUEUE) {
            /* WAR on panvk_cs_timestamp_query::next. */
            cs_flush_loads(b);
            struct cs_index tmp = cs_scratch_reg64(b, 6);
            cs_move64_to(b, tmp, 0);
            cs_store64(b, tmp, current,
                       offsetof(struct panvk_cs_timestamp_query, node.next));

            cs_single_link_list_add_tail(
               b, cs_subqueue_ctx_reg(b),
               offsetof(struct panvk_cs_subqueue_context, render.ts_done_chain),
               current, offsetof(struct panvk_cs_timestamp_query, node),
               cs_scratch_reg_tuple(b, 10, 4));
         }

         cs_add_imm64(b, current, next, 0);
      }

      cs_move64_to(b, current, 0);
      cs_store64(
         b, current, cs_subqueue_ctx_reg(b),
         offsetof(struct panvk_cs_subqueue_context, render.ts_chain.head));
      cs_flush_stores(b);
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_per_arch(CmdEndRendering2KHR)(
   VkCommandBuffer commandBuffer,
   UNUSED const VkRenderingEndInfoKHR *pRenderingEndInfo)
{
   VK_FROM_HANDLE(panvk_cmd_buffer, cmdbuf, commandBuffer);
   bool suspending = cmdbuf->state.gfx.render.flags & VK_RENDERING_SUSPENDING_BIT;
   VkResult result;

#if PAN_ARCH == 15
   const struct g2_unused_att unused_att =
      !suspending && !inherits_render_ctx(cmdbuf) ? g2_find_unused_attachments(cmdbuf)
                                                  : (struct g2_unused_att){0};
#else
   const struct { bool zs_nostore, zs_nopreload; uint8_t rt_nostore, rt_nopreload; } unused_att = {0};
#endif

   if (panvk_g2_diagnostics) {
      /* Per colour attachment, one digit: load (0 none, 1 clear, 2 image) + 4 if stored + 8 if
       * it has a CRC table. */
      char rtops[MAX_RTS + 1] = {0};
      const struct panvk_rendering_state *tr = &cmdbuf->state.gfx.render;

      for (unsigned rt = 0; rt < tr->fb.layout.rt_count && rt < MAX_RTS; rt++) {
         const unsigned v = (tr->fb.layout.rt_formats[rt] == PIPE_FORMAT_NONE
                                ? 0
                                : (unsigned)tr->fb.load.rts[rt].in_bounds_load) |
                            (tr->fb.store.rts[rt].store ? 4 : 0) |
                            (tr->fb.store.rts[rt].crc_header_addr ? 8 : 0);
         rtops[rt] = "0123456789abcdef"[v & 15];
      }
      panvk_g2_trace("endpass suspend=%d zsdirty=%d zsused=%d zsread=%d zsnostore=%d zsnopre=%d rtdirty=%#x "
                     "rtread=%#x rtnostore=%#x rtnopre=%#x rtops=%s draws=%u verts=%llu nfs=%u "
                     "fs=%u:%u,%u:%u,%u:%u,%u:%u zl=%u sl=%u zst=%u sst=%u zf=%u sf=%u "
                     "area=%ux%u zsusemask=%u zsskipstore=%u zsskipload=%u",
                     suspending, cmdbuf->state.gfx.render.g2_zs_dirty,
                     !!tr->g2_zs_used, tr->g2_zs_read,
                     !!unused_att.zs_nostore,
                     !!unused_att.zs_nopreload, cmdbuf->state.gfx.render.g2_rt_dirty,
                     cmdbuf->state.gfx.render.g2_rt_read, unused_att.rt_nostore,
                     unused_att.rt_nopreload, rtops[0] ? rtops : "-",
                     cmdbuf->state.g2_passlog.draws,
                     (unsigned long long)cmdbuf->state.g2_passlog.verts,
                     cmdbuf->state.g2_passlog.nfs,
                     cmdbuf->state.g2_passlog.fs_bytes[0], cmdbuf->state.g2_passlog.fs_regs[0],
                     cmdbuf->state.g2_passlog.fs_bytes[1], cmdbuf->state.g2_passlog.fs_regs[1],
                     cmdbuf->state.g2_passlog.fs_bytes[2], cmdbuf->state.g2_passlog.fs_regs[2],
                     cmdbuf->state.g2_passlog.fs_bytes[3], cmdbuf->state.g2_passlog.fs_regs[3],
                     (unsigned)tr->fb.load.z.in_bounds_load, (unsigned)tr->fb.load.s.in_bounds_load,
                     (unsigned)tr->fb.store.zs.store, (unsigned)tr->fb.store.s.store,
                     (unsigned)tr->fb.layout.z_format, (unsigned)tr->fb.layout.s_format,
                     (unsigned)(tr->fb.layout.render_area_px.max_x - tr->fb.layout.render_area_px.min_x + 1),
                     (unsigned)(tr->fb.layout.render_area_px.max_y - tr->fb.layout.render_area_px.min_y + 1),
                     tr->g2_zs_used, unused_att.zs_nostore, unused_att.zs_nopreload);
   }

#if PAN_ARCH == 15
   /* The profiler has passes that can not be merged counted as well. */
   if (unlikely(cmdbuf->state.g2_pm.known ||
                to_panvk_device(cmdbuf->vk.base.device)->g2_pprof) &&
       g2_pm_try_hold(cmdbuf)) {
      if (panvk_g2_diagnostics)
         g2_merge_end(cmdbuf, true);
      return;
   }
   const bool g2_pm_cont = cmdbuf->state.g2_pm.cont;
   if (g2_pm_cont)
      cmdbuf->state.g2_ird.owed |= cmdbuf->state.g2_pm.owed;

   const bool g2_drop_pass = !suspending && !inherits_render_ctx(cmdbuf) &&
                             cmdbuf->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&
                             (((debug_get_option_g2_empty_clear_opt() & 1) &&
                               g2_empty_linear_clear(cmdbuf, false)) ||
                              (g2_empty_linear_clear(cmdbuf, true) &&
                               g2_defer_empty_clear(cmdbuf)));
   if (g2_drop_pass && panvk_g2_diagnostics)
      panvk_g2_trace("emptyclear drop %ux%u", cmdbuf->state.gfx.render.fb.layout.width_px,
                     cmdbuf->state.gfx.render.fb.layout.height_px);
#else
   const bool g2_drop_pass = false;
#endif

   if (!suspending && !g2_drop_pass) {
      /* If no draw was performed, we should ensure sample count is valid and that we emit tile size */
      panvk_per_arch(cmd_select_tile_size)(cmdbuf);

      /* A clear or a resolve in the tile buffer needs the fragment job even without draws */
      const struct pan_fb_load *fb_load = &cmdbuf->state.gfx.render.fb.load;
      const struct pan_fb_resolve *fb_resolve = &cmdbuf->state.gfx.render.fb.resolve;
      bool needs_frag = fb_load->z.in_bounds_load == PAN_FB_LOAD_CLEAR ||
                        fb_load->s.in_bounds_load == PAN_FB_LOAD_CLEAR ||
                        fb_resolve->z.iview || fb_resolve->s.iview;
      for (unsigned rt = 0; rt < PAN_MAX_RTS; rt++) {
         if (fb_load->rts[rt].in_bounds_load == PAN_FB_LOAD_CLEAR || fb_resolve->rts[rt].iview)
            needs_frag = true;
      }

      if (needs_frag && !inherits_render_ctx(cmdbuf)) {
         bool needs_crc_tiler =
            (cmdbuf->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) &&
            render_needs_crc_patch(cmdbuf);
         result =
            needs_crc_tiler ? get_render_ctx(cmdbuf) : get_fb_descs(cmdbuf);

         if (result != VK_SUCCESS)
            return;
      }

      /* Flush the last occlusion query before ending the render pass if
       * this query has ended while we were inside the render pass. */
      if (cmdbuf->state.gfx.render.oq.last !=
          cmdbuf->state.gfx.occlusion_query.syncobj) {
         result = wrap_prev_oq(cmdbuf);
         if (result != VK_SUCCESS)
            return;
      }

      if (cmdbuf->state.gfx.render.fbds.gpu || inherits_render_ctx(cmdbuf)) {
#if PAN_ARCH == 15
         if (unused_att.zs_nostore || unused_att.zs_nopreload || unused_att.rt_nopreload ||
             unused_att.rt_nostore)
            g2_skip_unused_attachments(cmdbuf, unused_att);
#endif
         flush_tiling(cmdbuf);
         issue_fragment_jobs(cmdbuf);
#if PAN_ARCH == 15
         if (g2_pm_cont)
            g2_pm_recorded(cmdbuf);
         cmdbuf->state.g2_pm.cont = false;
#endif

         /* Deferred timestamps are only chained by timestamp writes inside a
          * render pass, here or in an executed secondary (which marks this
          * command buffer), or before a suspend this pass resumes from.
          * Timestamps written outside render passes don't chain anything, and
          * walking the empty chain on every subqueue after each pass costs
          * command-stream time and keeps the compute subqueue from counting
          * as quiet at the next barrier. */
         if (cmdbuf->state.deferred_timestamps ||
             (cmdbuf->state.gfx.render.flags & VK_RENDERING_RESUMING_BIT))
         {
#if PAN_ARCH == 15
            panvk_per_arch(g2_track_own_compute)(cmdbuf, true);
#endif
            handle_deferred_queries(cmdbuf);
#if PAN_ARCH == 15
            panvk_per_arch(g2_track_own_compute)(cmdbuf, false);
#endif
         }
      }
   } else if (suspending && !inherits_render_ctx(cmdbuf)) {
      /* If we're suspending the render pass and we didn't inherit the render
       * context, we need to emit it now, so it's available when the render pass
       * is resumed. */
      VkResult result = get_render_ctx(cmdbuf);
      if (result != VK_SUCCESS)
         return;
   }

   memset(&cmdbuf->state.gfx.render.fbds, 0,
          sizeof(cmdbuf->state.gfx.render.fbds));
   memset(&cmdbuf->state.gfx.render.oq, 0, sizeof(cmdbuf->state.gfx.render.oq));
   cmdbuf->state.gfx.render.tiler = 0;

   /* If we're finished with this render pass, make sure we reset the flags
    * so any barrier encountered after EndRendering() doesn't try to flush
    * draws. */
   cmdbuf->state.gfx.render.flags = 0;
   cmdbuf->state.gfx.render.suspended = suspending;

#if PAN_ARCH == 15
   /* A pass without a fragment job of its own is not part of the next one's. */
   if (!suspending)
      memset(&cmdbuf->state.g2_pprof, 0, sizeof(cmdbuf->state.g2_pprof));
   if (panvk_g2_diagnostics)
      g2_merge_end(cmdbuf, !suspending && !g2_drop_pass && !inherits_render_ctx(cmdbuf));
#endif

   /* If we're not suspending, we need to resolve attachments. */
   if (!suspending)
      panvk_per_arch(cmd_meta_resolve_attachments)(cmdbuf);

#if PAN_ARCH == 15
   cmdbuf->state.g2_lazy.in_render = false;
#endif

   struct panvk_instr_end_args instr_info = {
      .render = {
         .flags = cmdbuf->state.gfx.render.flags,
         .fb = &cmdbuf->state.gfx.render.fb.layout,
      }};
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct cs_async_op trace_op = cs_defer(dev->csf.sb.all_iters_mask, 0);
   if (unlikely(u_trace_enabled(cmdbuf->utrace.uts[PANVK_SUBQUEUE_VERTEX_TILER].utctx)))
      panvk_per_arch(panvk_instr_end_work_async)(
         PANVK_SUBQUEUE_VERTEX_TILER, cmdbuf, PANVK_INSTR_WORK_TYPE_RENDER,
         &instr_info, trace_op);
   if (unlikely(u_trace_enabled(cmdbuf->utrace.uts[PANVK_SUBQUEUE_FRAGMENT].utctx)))
      panvk_per_arch(panvk_instr_end_work_async)(
         PANVK_SUBQUEUE_FRAGMENT, cmdbuf, PANVK_INSTR_WORK_TYPE_RENDER,
         &instr_info, trace_op);
}

static void
emit_scissor_box(struct panvk_cmd_buffer *cmdbuf, struct vk_meta_rect rect)
{
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   struct mali_scissor_packed scissor;
   pan_pack(&scissor, SCISSOR, cfg) {
      cfg.scissor_minimum_x = CLAMP(rect.x0, 0, UINT16_MAX);
      cfg.scissor_minimum_y = CLAMP(rect.y0, 0, UINT16_MAX);
      cfg.scissor_maximum_x = CLAMP(rect.x1 - 1, 0, UINT16_MAX);
      cfg.scissor_maximum_y = CLAMP(rect.y1 - 1, 0, UINT16_MAX);
   }

   cs_update_vt_ctx(b) {
      cs_move64_to(b, cs_sr_reg64(b, IDVS, SCISSOR_BOX),
                   scissor.opaque[0] | ((uint64_t)scissor.opaque[1] << 32));
   }
}

static void
panvk_per_arch(cmd_draw_fullscreen)(struct vk_command_buffer *cmd,
                                    struct vk_meta_device *meta,
                                    uint32_t rect_count,
                                    const struct vk_meta_rect *rects,
                                    uint32_t layer_count)
{
   VkResult result;
   uint64_t bds_gpu, zsd_gpu;
   struct panvk_dcd_flags dcd_flags;
   float z = rects[0].z;
   struct panvk_draw_info draw = {0};
   struct panvk_cmd_buffer *cmdbuf =
      container_of(cmd, struct panvk_cmd_buffer, vk);
   cmdbuf->state.gfx.fs.required =
      fs_required(&cmdbuf->state.gfx, &cmdbuf->vk.dynamic_graphics_state);
   if (panvk_g2_diagnostics && !cmdbuf->state.gfx.fs.required) {
      panvk_g2_rec_stat(PANVK_G2_REC_NOFS);
      if (fs_required_ex(&cmdbuf->state.gfx, &cmdbuf->vk.dynamic_graphics_state, false))
         panvk_g2_rec_stat(PANVK_G2_REC_NOFS_NEW);
   }
   struct vk_rasterization_state rs = cmdbuf->vk.dynamic_graphics_state.rs;
   const struct panvk_shader_variant *vs =
      panvk_shader_hw_variant(cmdbuf->state.gfx.vs.shader);
   const struct panvk_shader_variant *fs =
      panvk_shader_only_variant(get_fs(cmdbuf));
   const struct panvk_shader_desc_info *vs_desc_info =
      &cmdbuf->state.gfx.vs.shader->desc_info;
   const struct panvk_shader_desc_info *fs_desc_info =
      fs ? &cmdbuf->state.gfx.fs.shader->desc_info : 0;
   const bool depth_write_enable =
      cmdbuf->vk.dynamic_graphics_state.ds.depth.write_enable;
   const bool fixed_func_depth_write =
      depth_write_enable && !(fs && fs->info.fs.writes_depth);
#if PAN_ARCH == 15
   if (unlikely(cmdbuf->state.g2_pm.cont))
      g2_pm_draw(cmdbuf, fs ? cmdbuf->state.gfx.fs.shader : NULL,
                 debug_get_option_g2_merge_mb() ? 4096 : 4);
   const unsigned track = panvk_per_arch(g2_vt_track)();
   if (track & 2) {
      const struct panvk_shader *track_fs = fs ? cmdbuf->state.gfx.fs.shader : NULL;
      struct g2_draw_mem d;

      prepare_vi(cmdbuf);
      g2_draw_mem_fill(&d, cmdbuf, &draw, track_fs);
      /* The command stream reads the predicate and the uniforms promoted for the shader. */
      if (cmdbuf->state.g2_lazy.mask[PANVK_SUBQUEUE_VERTEX_TILER] &&
          (cmdbuf->state.cond_render.enabled || (fs && fs->fau.promo_count)))
         panvk_per_arch(g2_flush_lazy_waits_ex)(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER, 0,
                                                PANVK_G2_LAZY_SITE_DRAW);
      g2_track_draw_accesses(cmdbuf, &d, track_fs, track, panvk_per_arch(g2_vt_async)());
   }
#endif
   struct cs_builder *b =
      panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_VERTEX_TILER);

   set_provoking_vertex_mode(cmdbuf, U_TRISTATE_UNSET);
   result = update_tls(cmdbuf);
   if (result != VK_SUCCESS)
      return;

   if (!inherits_render_ctx(cmdbuf)) {
      result = get_render_ctx(cmdbuf);
      if (result != VK_SUCCESS)
         return;
   }

   if (gfx_state_dirty(cmdbuf, DESC_STATE) || gfx_state_dirty(cmdbuf, VS) ||
       gfx_state_dirty(cmdbuf, FS)) {
      uint32_t used_set_mask =
         vs_desc_info->used_set_mask | (fs ? fs_desc_info->used_set_mask : 0);
      struct panvk_descriptor_state *desc_state = &cmdbuf->state.gfx.desc_state;

      result = panvk_per_arch(cmd_prepare_push_descs)(cmdbuf, desc_state,
                                                      used_set_mask);
      if (result != VK_SUCCESS)
         return;
   }

   result = prepare_fs_desc(cmdbuf);
   if (result != VK_SUCCESS)
      return;

   result = build_blend(cmdbuf, fs, &bds_gpu);
   if (result != VK_SUCCESS)
      return;

   panvk_per_arch(cmd_prepare_draw_sysvals)(cmdbuf, &draw, fs);

   result = prepare_push_uniforms(cmdbuf, &draw, vs, fs);
   if (result != VK_SUCCESS)
      return;

   prepare_fs(cmdbuf, fs);

   build_dcd_flags(cmdbuf, fs, cmdbuf->state.gfx.occlusion_query.mode,
                   &dcd_flags, false);
#if PAN_ARCH == 15
   /* g2_pm_draw() may have split the pass after CmdClearAttachments
    * recorded the clear in the previous pass's attachment masks. */
   g2_note_dcd_attachments(cmdbuf, &dcd_flags);
#endif

   if (fixed_func_depth_write) {
      rs.depth_clamp_enable = true;
      rs.depth_clip_enable = VK_MESA_DEPTH_CLIP_ENABLE_FALSE;
      rs.depth_bias.enable = rects[0].z != 0.0f;
      rs.depth_bias.constant_factor = INFINITY;
      rs.depth_bias.slope_factor = 0.0f;
      rs.depth_bias.clamp = rects[0].z;
   }

   result = build_zsd(cmdbuf, dcd_flags.earlyzs, &rs, &zsd_gpu);
   if (result != VK_SUCCESS)
      return;

   for (uint32_t i = 0; i < rect_count; i++) {
      struct vk_meta_rect rect = rects[i];
      if (rect.x1 <= rect.x0 || rect.y1 <= rect.y0)
         continue;

      struct pan_ptr dcd = panvk_cmd_alloc_desc(cmdbuf, DRAW);
      if (!dcd.gpu)
         return;

      if (fixed_func_depth_write && z != rect.z) {
         z = rect.z;
         rs.depth_bias.enable = rect.z != 0.0f;
         rs.depth_bias.clamp = rect.z;
         result = build_zsd(cmdbuf, dcd_flags.earlyzs, &rs, &zsd_gpu);
         if (result != VK_SUCCESS)
            return;
      }

      pan_cast_and_pack(dcd.cpu, DRAW, cfg) {
         cfg.blend = bds_gpu;
         cfg.blend_count = cmdbuf->state.gfx.render.fb.layout.rt_count;
         cfg.depth_stencil = zsd_gpu;
#if PAN_ARCH >= 12
         if (fs) {
            cfg.fragment_resources = cmdbuf->state.gfx.fs.desc.res_table;
            cfg.fragment_shader = panvk_priv_mem_dev_addr(fs->spd);
            cfg.thread_storage = cmdbuf->state.gfx.tsd;
            cfg.fragment_fau.pointer = cmdbuf->state.gfx.fs.push_uniforms;
            cfg.fragment_fau.count = fs->fau.total_count;
         }
#else
         cfg.minimum_z = fixed_func_depth_write ? rect.z : 0.0f;
         cfg.maximum_z = fixed_func_depth_write ? rect.z : 1.0f;
         if (fs) {
            cfg.shader.resources = cmdbuf->state.gfx.fs.desc.res_table;
            cfg.shader.shader = panvk_priv_mem_dev_addr(fs->spd);
            cfg.shader.thread_storage = cmdbuf->state.gfx.tsd;
            cfg.shader.fau = cmdbuf->state.gfx.fs.push_uniforms;
            cfg.shader.fau_count = fs->fau.total_count;
         }
#endif
      };

      struct mali_draw_packed *packed_dcd = dcd.cpu;
      packed_dcd->opaque[0] = dcd_flags.flags_0.opaque[0];
      packed_dcd->opaque[1] = dcd_flags.flags_1.opaque[0];
      packed_dcd->opaque[5] = dcd_flags.flags_2.opaque[0];

      panvk_cond_render(cmdbuf, b) {
         emit_scissor_box(cmdbuf, rect);
         cmd_run_fullscreen(cmdbuf, dcd.gpu, false, rect.layer, layer_count);
      }
   }
}

void
panvk_per_arch(cmd_draw_rects)(struct vk_command_buffer *cmd,
                               struct vk_meta_device *meta, uint32_t rect_count,
                               const struct vk_meta_rect *rects)
{
   if (rect_count == 0)
      return;
   panvk_per_arch(cmd_draw_fullscreen)(cmd, meta, rect_count, rects, 1);
}

void
panvk_per_arch(cmd_draw_volume)(struct vk_command_buffer *cmd,
                                struct vk_meta_device *meta,
                                const struct vk_meta_rect *rect,
                                uint32_t layer_count)
{
   if (layer_count == 0)
      return;
   panvk_per_arch(cmd_draw_fullscreen)(cmd, meta, 1, rect, layer_count);
}
