/*
 * Copyright (C) 2026 NXP
 * Copyright © 2025 Arm Ltd.
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2026 Google LLC
 *
 * Derived from tu_image.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include "pan_afbc.h"
#include "pan_props.h"
#include "kmod/kbase_kmod.h"

#include "panvk_android.h"
#include "panvk_bc_emu.h"
#include "panvk_device.h"
#include "panvk_device_memory.h"
#include "panvk_entrypoints.h"
#include "panvk_image.h"
#include "panvk_instance.h"
#include "panvk_physical_device.h"
#include "panvk_priv_bo.h"

#include "drm-uapi/drm_fourcc.h"
#include "util/u_atomic.h"
#include "util/log.h"
#include "util/u_debug.h"
#include "util/u_drm.h"

#include "vk_format.h"
#include "vk_log.h"
#include "vk_object.h"
#include "vk_util.h"

#include "panvk_g2_trace.h"
#include "util/u_atomic.h"


static enum mali_texture_dimension
panvk_image_type_to_mali_tex_dim(VkImageType type)
{
   switch (type) {
   case VK_IMAGE_TYPE_1D:
      return MALI_TEXTURE_DIMENSION_1D;
   case VK_IMAGE_TYPE_2D:
      return MALI_TEXTURE_DIMENSION_2D;
   case VK_IMAGE_TYPE_3D:
      return MALI_TEXTURE_DIMENSION_3D;
   default:
      UNREACHABLE("Invalid image type");
   }
}

static struct pan_image_usage
get_iusage(struct panvk_image *image, const VkImageCreateInfo *create_info)
{
   const struct wsi_image_create_info *wsi_info =
      vk_find_struct_const(create_info->pNext, WSI_IMAGE_CREATE_INFO_MESA);
   struct pan_image_usage iusage = {0};

   if (image->vk.usage &
       (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT))
      iusage.bind |= PAN_BIND_SAMPLER_VIEW;

   if (image->vk.usage & VK_IMAGE_USAGE_STORAGE_BIT)
      iusage.bind |= PAN_BIND_STORAGE_IMAGE;

   if (image->vk.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
      iusage.bind |= PAN_BIND_DEPTH_STENCIL;

   if (image->vk.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
      iusage.bind |= PAN_BIND_RENDER_TARGET;

   iusage.standard_sparse_mapping_granularity =
      !!(image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT);
   iusage.host_copy =
      !!(image->vk.usage & VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT);
   iusage.legacy_scanout = wsi_info && wsi_info->scanout;
   iusage.wsi = wsi_info != NULL;

   return iusage;
}

static unsigned
get_plane_count(struct panvk_image *image)
{
   /* An emulated BC format carries its hidden hardware-format plane (panvk_bc_emu.h). */
   if (panvk_bc_emu_format(to_panvk_physical_device(image->vk.base.device->physical),
                           image->vk.format))
      return 2;

   bool combined_ds = vk_format_aspects(image->vk.format) ==
                      (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);

   /* Only depth+stencil images can be made multiplanar behind the scene. */
   if (!combined_ds)
      return vk_format_get_plane_count(image->vk.format);

   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(image->vk.base.device->physical);
   unsigned arch = pan_arch(phys_dev->kmod.dev->props.gpu_id);

   /* Z32_S8X24 is not supported on v9+, and we don't want to use it
    * on v7- anyway, because it's less efficient than the multiplanar
    * alternative.
    */
   if (image->vk.format == VK_FORMAT_D32_SFLOAT_S8_UINT)
      return 2;

   assert(image->vk.format == VK_FORMAT_D24_UNORM_S8_UINT);

   /* We can do AFBC(S8) on Valhall and we're thus better off using planar
    * Z24+S8 so we can use AFBC when separateDepthStencilLayouts=true.
    */
   return arch >= 9 ? 2 : 1;
}

static enum pipe_format
select_depth_plane_pfmt(struct panvk_image *image, uint64_t mod)
{
   switch (image->vk.format) {
   case VK_FORMAT_X8_D24_UNORM_PACK32:
   case VK_FORMAT_D24_UNORM_S8_UINT:
      /* We only use packed Z24 when AFBC is involved, to simplify copies on on
       * AFBC resources.
       */
      return drm_is_afbc(mod) ? PIPE_FORMAT_Z24_UNORM_PACKED
                              : PIPE_FORMAT_Z24X8_UNORM;
   case VK_FORMAT_D32_SFLOAT_S8_UINT:
      return PIPE_FORMAT_Z32_FLOAT;
   default:
      UNREACHABLE("Invalid depth+stencil format");
   }
}

static enum pipe_format
select_stencil_plane_pfmt(struct panvk_image *image)
{
   switch (image->vk.format) {
   case VK_FORMAT_D24_UNORM_S8_UINT:
   case VK_FORMAT_D32_SFLOAT_S8_UINT:
      return PIPE_FORMAT_S8_UINT;
   default:
      UNREACHABLE("Invalid depth+stencil format");
   }
}

static enum pipe_format
select_plane_pfmt(struct panvk_image *image, uint64_t mod, unsigned plane)
{
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(image->vk.base.device->physical);
   unsigned arch = pan_arch(phys_dev->kmod.dev->props.gpu_id);
   if (panvk_image_is_planar_depth_stencil(image)) {
      return plane > 0 ? select_stencil_plane_pfmt(image)
                       : select_depth_plane_pfmt(image, mod);
   } else if (image->vk.format == VK_FORMAT_X8_D24_UNORM_PACK32 && arch >= 9) {
      /* X8_D24 can be lowered to D24 on Valhall if AFBC is enabled. */
      return select_depth_plane_pfmt(image, mod);
   }

   if (plane == 1 && panvk_bc_emu_format(phys_dev, image->vk.format))
      return vk_format_to_pipe_format(panvk_bc_emu_carrier(phys_dev, image->vk.format));

   VkFormat plane_format = vk_format_get_plane_format(image->vk.format, plane);
   return vk_format_to_pipe_format(plane_format);
}

static bool
panvk_image_supports_tiled_block_copies(struct panvk_image *image)
{
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(image->vk.base.device->physical);
   /* PANVK_G2_TILED_BLOCKS (default 1): U-interleaved tiles hold 4x4 blocks whatever the block footprint, and the
    * copy shaders swizzle block coordinates, so any 2D block size can be tiled (ASTC 5x5 to 12x12 too). 0 keeps
    * the old rule, 4x4 blocks only; other footprints are then LINEAR. */
   static int any_block = -1;
   if (any_block < 0)
      any_block = debug_get_num_option("PANVK_G2_TILED_BLOCKS", 1) != 0;
   return pan_arch(phys_dev->kmod.dev->props.gpu_id) >= 15 &&
          image->vk.image_type == VK_IMAGE_TYPE_2D &&
          vk_format_is_compressed(image->vk.format) &&
          util_format_get_blockdepth(vk_format_to_pipe_format(image->vk.format)) == 1 &&
          (any_block || (vk_format_get_blockwidth(image->vk.format) == 4 &&
                         vk_format_get_blockheight(image->vk.format) == 4)) &&
          !panvk_bc_emu_format(phys_dev, image->vk.format);
}

/* PANVK_G2_AFBC_ZS_LAYERS (default 0: Tiny Glade writes 4% less to memory with 1, and takes 2-3%
 * more GPU cycles): compress depth images with several layers, such as
 * shadow map cascades, too. Not those with 24 bits of depth, which copies read as R8G8B8: that has
 * faulted on compressed ones. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_afbc_zs_layers, "PANVK_G2_AFBC_ZS_LAYERS", false)

static bool
g2_afbc_zs_layers(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_D16_UNORM:
   case VK_FORMAT_D32_SFLOAT:
   case VK_FORMAT_D32_SFLOAT_S8_UINT:
      return debug_get_option_g2_afbc_zs_layers();
   default:
      return false;
   }
}

static bool
panvk_image_can_use_mod(struct panvk_image *image,
                        const struct pan_image_usage *iusage, uint64_t mod,
                        bool optimal_only)
{
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(image->vk.base.device->physical);
   unsigned arch = pan_arch(phys_dev->kmod.dev->props.gpu_id);
   const bool g2_compressed = arch >= 15 &&
      image->vk.tiling == VK_IMAGE_TILING_OPTIMAL &&
      vk_format_is_compressed(image->vk.format);
   const bool tiled_block_copies =
      panvk_image_supports_tiled_block_copies(image) &&
      !(image->vk.create_flags & VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT);
   const bool forced_linear = PANVK_DEBUG(LINEAR) ||
                              image->vk.tiling == VK_IMAGE_TILING_LINEAR ||
                              image->vk.image_type == VK_IMAGE_TYPE_1D ||
                              (g2_compressed && !tiled_block_copies);

   /* If the image is meant to be linear, don't bother testing the
    * other cases. */
   if (forced_linear)
      return mod == DRM_FORMAT_MOD_LINEAR;

   if (g2_compressed && mod != DRM_FORMAT_MOD_LINEAR &&
       mod != DRM_FORMAT_MOD_ARM_16X16_BLOCK_U_INTERLEAVED)
      return false;

   assert(image->vk.tiling == VK_IMAGE_TILING_OPTIMAL ||
          image->vk.tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT);

   if (drm_is_afbc(mod)) {
      if (arch == 15 && image->vk.format == VK_FORMAT_R32G32_UINT &&
          pan_g2_afbc_rg32_uint_only() &&
          (image->vk.tiling != VK_IMAGE_TILING_OPTIMAL || image->vk.external_handle_types ||
           image->vk.create_flags || image->vk.samples != 1 || image->vk.mip_levels != 1 ||
           image->vk.array_layers != 1 || !(image->vk.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)))
         return false;

      /* PANVK_G2_AFBC_DROP: AFBC_FORMAT_MOD_* bits (hex) whose modifiers are
       * not used, to compare AFBC variants. Default 0. */
      static int64_t afbc_drop = -1;
      if (afbc_drop < 0)
         afbc_drop = debug_get_num_option("PANVK_G2_AFBC_DROP", 0);
      /* Knob bit 40 (0x10000000000) drops 16x16 superblocks, bit 41 32x8.
       * Bit 42 limits the knob to images with TRANSFER_DST usage, bit 43 to
       * images without it. */
      const bool has_dst = image->vk.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      if (!((afbc_drop >> 42 & 1) && !has_dst) &&
          !((afbc_drop >> 43 & 1) && has_dst)) {
         if (mod & afbc_drop & 0xffffffffull & ~(uint64_t)AFBC_FORMAT_MOD_BLOCK_SIZE_MASK)
            return false;
         if ((afbc_drop >> 40 & 1) && pan_afbc_superblock_width(mod) == 16)
            return false;
         if ((afbc_drop >> 41 & 1) && pan_afbc_superblock_width(mod) == 32)
            return false;
      }

      /* AFBC explicitly disabled. */
      if (PANVK_DEBUG(NO_AFBC) ||
          (arch >= 15 && vk_format_is_depth_or_stencil(image->vk.format) &&
           (image->vk.mip_levels > 1 ||
            (image->vk.array_layers > 1 && !g2_afbc_zs_layers(image->vk.format)))))
         return false;

      /* The application asked for an uncompressed image. */
      if (image->vk.compr_flags & VK_IMAGE_COMPRESSION_DISABLED_EXT)
         return false;

      /* Can't do AFBC if store/host copy is requested. */
      if ((image->vk.usage | image->vk.stencil_usage) &
          (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_HOST_TRANSFER_BIT))
         return false;

      /* Can't do AFBC on v7- if mutable format is requested. */
      if ((image->vk.create_flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) &&
          arch <= 7)
         return false;

      /* Disable AFBC on YUV-planar for now. */
      if (vk_format_get_plane_count(image->vk.format) > 1)
         return false;

      /* We can't have separate depth/stencil layout transitions with
       * interleaved ZS, so make sure we disallow AFBC on ZS unless
       * it's using a planar layout.
       */
      if (image->vk.base.device->enabled_features.separateDepthStencilLayouts &&
          panvk_image_is_interleaved_depth_stencil(image))
         return false;

      /* Aliased images not supported yet for single <-> multiplanar.
       * The disjoint flag is what limits this to single <-> multiplanar.
       * TODO: this can be relaxed once we have multiplanar AFBC. */
      if ((image->vk.create_flags & VK_IMAGE_CREATE_ALIAS_BIT) &&
          (image->vk.create_flags & VK_IMAGE_CREATE_DISJOINT_BIT))
         return false;

      /* On v6 and earlier, we can't reliably resolve directly to AFBC images
       * (see avoid_direct_resolve_to() in panvk_vX_cmd_draw.c).  For MS2SS,
       * this means we know a priori that the single-sampled image is going to
       * be a resolve target.  It's better to leave it uncompressed than to
       * eat the separate resolves.
       */
      if ((image->vk.create_flags &
           VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT) &&
          arch < 7)
         return false;
   }

   /* Multiplanar YUV with U-interleaving or interleaved_64k isn't supported by
    * the HW. We also need to make sure images that can be aliased to planes of
    * multi-planar images remain compatible with the aliased images, so don't
    * allow U-interleaving or interleaved_64k for those either.
    */
   if ((mod == DRM_FORMAT_MOD_ARM_16X16_BLOCK_U_INTERLEAVED ||
        mod == DRM_FORMAT_MOD_ARM_INTERLEAVED_64K) &&
       (vk_format_get_plane_count(image->vk.format) > 1 ||
        vk_image_can_be_aliased_to_yuv_plane(&image->vk)))
      return false;

   if (mod == DRM_FORMAT_MOD_ARM_16X16_BLOCK_U_INTERLEAVED) {
      /* If we're dealing with a compressed format that requires non-compressed
       * views we can't use U_INTERLEAVED tiling because the tiling is different
       * between compressed and non-compressed formats. If we wanted to support
       * format re-interpretation we would have to specialize the shaders
       * accessing non-compressed image views (coordinate patching for
       * sampled/storage image, frag_coord patching for color attachments). Let's
       * keep things simple for now and make all compressed images that
       * have VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT set linear. */
      if (image->vk.create_flags & VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT)
         return false;
   }

   /* Defer the rest of the checks to the mod handler. */
   struct pan_image_props iprops = {
      .modifier = mod,
      .dim = panvk_image_type_to_mali_tex_dim(image->vk.image_type),
      .array_size = image->vk.array_layers,
      .nr_samples = image->vk.samples,
      .nr_slices = image->vk.mip_levels,
   };

   for (uint8_t plane = 0; plane < image->plane_count; plane++) {
      iprops.format = select_plane_pfmt(image, mod, plane);
      iprops.extent_px = (struct pan_image_extent){
         .width = vk_format_get_plane_width(image->vk.format, plane,
                                            image->vk.extent.width),
         .height = vk_format_get_plane_height(image->vk.format, plane,
                                              image->vk.extent.height),
         .depth = image->vk.extent.depth,
      };

      enum pan_mod_support supported =
         pan_image_test_props(&phys_dev->kmod.dev->props, &iprops, iusage);
      if (supported == PAN_MOD_NOT_SUPPORTED ||
          (supported == PAN_MOD_NOT_OPTIMAL && optimal_only))
         return false;
   }

   return true;
}

/* PANVK_G2_ANB_CRC=1 (default 1 since 2.68; 0 turns it off): Android swapchain images get
 * transaction elimination. TOTK title scene, 8 rounds: GPU_ACTIVE per triangle -1.6% on average,
 * every round lower, L2 write stall 14.4 -> 12.5; images with STORAGE usage (LOR) are left out.
 * They are imported linear gralloc buffers (the vendor driver gets the same layout) with no
 * room for a CRC table, so the table and its header go into a buffer of their own, bound
 * next to the image memory. Only the GPU writes these buffers and the compositor only reads
 * them, so a tile whose CRC matches the one recorded for this buffer still holds the same
 * pixels and its write-back can be skipped. */
static unsigned
panvk_g2_anb_crc_level(void)
{
   static int level = -1;
   if (level < 0)
      level = MAX2(debug_get_num_option("PANVK_G2_ANB_CRC", 1), 0);
   return level;
}

/* PANVK_G2_ANB_CRC=2 also takes swapchain images with STORAGE usage. Storage writes do not
 * update the CRC table, so this is only for measuring: a shader that writes the swapchain
 * image through a storage descriptor would leave tiles stale. */
bool
panvk_g2_anb_crc(void)
{
   return panvk_g2_anb_crc_level() >= 1;
}

static bool
panvk_image_anb_crc(struct panvk_image *image)
{
#ifdef VK_USE_PLATFORM_ANDROID_KHR
   return vk_image_is_android_native_buffer(&image->vk) && panvk_g2_anb_crc();
#else
   return false;
#endif
}

/* PANVK_G2_WSI_AFBC (default 1 since 2.69, 0 asks for linear again): see panvk_android.c. Off Android the default is 0
 * and 1 offers the AFBC modifiers to the window system (panvk_get_mod_format_caps). */
bool
panvk_g2_wsi_afbc(void)
{
   static int enabled = -1;
   if (enabled < 0)
      enabled = debug_get_bool_option("PANVK_G2_WSI_AFBC", DETECT_OS_ANDROID);
   return enabled;
}

/* PANVK_G2_WSI_STORAGE (default 1). Storage writes need an uncompressed swapchain buffer. 0 refuses storage usage for
 * AHardwareBuffer images, which is what the Android 16 loader asks about when a swapchain is created: an application
 * that then retries without it (Lost Odyssey Recomp does) presents with a draw into a compressed buffer. */
bool
panvk_g2_wsi_storage(void)
{
   static int enabled = -1;
   if (enabled < 0)
      enabled = debug_get_bool_option("PANVK_G2_WSI_STORAGE", true);
   return enabled;
}

static uint64_t
panvk_image_get_explicit_mod(
   struct panvk_image *image, const struct pan_image_usage *iusage,
   const VkImageDrmFormatModifierExplicitCreateInfoEXT *explicit)
{
   uint64_t mod = explicit->drmFormatModifier;

   assert(!vk_format_is_depth_or_stencil(image->vk.format));
   assert(image->vk.samples == 1);
   assert(image->vk.image_type != VK_IMAGE_TYPE_3D);
   /* An AFBC buffer from outside (a gralloc swapchain buffer with PANVK_G2_WSI_AFBC) is
    * only taken in a layout this GPU and this image's usage can handle. The caller fails
    * image creation on an invalid modifier. */
   /* panvk_image_can_use_mod only chooses among our own modifiers and lets AFBC flags we do
    * not implement (CBR, DB, BCH, USM, 64x4 blocks) through, so the modifier must also be
    * one of ours. Tiled headers without the solid-colour flag are taken as the same layout
    * with it (MediaTek's gralloc reports it that way). */
   PAN_SUPPORTED_MODIFIERS(supported_mods);
   const uint64_t listed_mod =
      drm_is_afbc(mod) && (mod & AFBC_FORMAT_MOD_TILED) ? mod | AFBC_FORMAT_MOD_SC : mod;
   /* XRing's ARM gralloc gives screen-size render + composer buffers 16x16 blocks with YTR,
    * split and sparse (0x0800000000000071). Not one we pick for our own images, but the GPU
    * writes it (the vendor driver does) and every flag in it is one we implement. */
   const uint64_t gralloc_mod = DRM_FORMAT_MOD_ARM_AFBC(
      AFBC_FORMAT_MOD_BLOCK_SIZE_16x16 | AFBC_FORMAT_MOD_SPARSE | AFBC_FORMAT_MOD_SPLIT |
      AFBC_FORMAT_MOD_YTR);
   if ((panvk_g2_wsi_afbc() || !DETECT_OS_ANDROID) && drm_is_afbc(mod) &&
       ((mod != gralloc_mod &&
         !drm_find_modifier(listed_mod, supported_mods, ARRAY_SIZE(supported_mods))) ||
        !panvk_image_can_use_mod(image, iusage, mod, false))) {
      mesa_loge("panvk: AFBC modifier 0x%" PRIx64 " cannot be imported (format %d, usage 0x%x)",
                mod, image->vk.format, (unsigned)image->vk.usage);
      return DRM_FORMAT_MOD_INVALID;
   }

   assert(panvk_image_can_use_mod(image, iusage, mod, false));

   return mod;
}

static uint64_t
panvk_image_get_mod_from_list(struct panvk_image *image,
                              const struct pan_image_usage *iusage,
                              const uint64_t *mods, uint32_t mod_count)
{
   PAN_SUPPORTED_MODIFIERS(supported_mods);

   for (unsigned pass = 0; pass < 2; pass++) {
      for (unsigned i = 0; i < ARRAY_SIZE(supported_mods); ++i) {
         if (!panvk_image_can_use_mod(image, iusage, supported_mods[i],
                                      pass == 0))
            continue;

         if (!mod_count ||
             drm_find_modifier(supported_mods[i], mods, mod_count)) {
            static int log_mods = -1;
            if (log_mods < 0)
               log_mods = debug_get_bool_option("PANVK_G2_LOG_MODS", false);
            if (log_mods)
               mesa_logi("panvk-mod: fmt %d %ux%u usage 0x%x pass %u mod 0x%" PRIx64,
                         image->vk.format, image->vk.extent.width,
                         image->vk.extent.height, (unsigned)image->vk.usage, pass,
                         supported_mods[i]);
            return supported_mods[i];
         }
      }
   }

   /* If we reached that point without finding a proper modifier, there's
    * a serious issue. */
   assert(!"Invalid modifier");
   return DRM_FORMAT_MOD_INVALID;
}

static uint64_t
panvk_image_get_mod(struct panvk_image *image,
                    const VkImageCreateInfo *pCreateInfo)
{
   struct pan_image_usage iusage = get_iusage(image, pCreateInfo);

   if (pCreateInfo->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
      const VkImageDrmFormatModifierListCreateInfoEXT *mod_list =
         vk_find_struct_const(pCreateInfo->pNext,
                              IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT);
      const VkImageDrmFormatModifierExplicitCreateInfoEXT *explicit_mod =
         vk_find_struct_const(
            pCreateInfo->pNext,
            IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT);

      if (explicit_mod)
         return panvk_image_get_explicit_mod(image, &iusage, explicit_mod);

      if (mod_list)
         return panvk_image_get_mod_from_list(image, &iusage,
                   mod_list->pDrmFormatModifiers,
                   mod_list->drmFormatModifierCount);

      assert(!"Missing modifier info");
   }

   /* legacy scanout (images without any external modifier info) should default to LINEAR. */
   if (iusage.legacy_scanout)
      return DRM_FORMAT_MOD_LINEAR;

   /* Without external dependencies, pick the best modifier that supports the image. */
   return panvk_image_get_mod_from_list(image, &iusage, NULL, 0);
}

static bool
is_disjoint(const struct panvk_image *image)
{
   assert((image->plane_count > 1 &&
           !vk_format_is_depth_or_stencil(image->vk.format)) ||
          (image->vk.create_flags & VK_IMAGE_CREATE_ALIAS_BIT) ||
          !(image->vk.create_flags & VK_IMAGE_CREATE_DISJOINT_BIT));
   return image->vk.create_flags & VK_IMAGE_CREATE_DISJOINT_BIT;
}

static inline bool
strict_import(struct panvk_image *image)
{
   /* We can't do strict imports for AFBC because a Vulkan-based compositor
    * might be importing buffers from clients that are relying on the old
    * behavior. The only exception is AFBC(YUV) because support for these
    * formats was added after we started enforcing WSI pitch. */
   return !drm_is_afbc(image->vk.drm_format_mod) ||
          vk_format_get_ycbcr_info(image->vk.format);
}

static struct pan_image_props
get_pan_image_props(const struct vk_image *image, enum pipe_format pfmt,
                    uint32_t plane, bool has_crc)
{
   return (struct pan_image_props){
      .modifier = image->drm_format_mod,
      .format = pfmt,
      .dim = panvk_image_type_to_mali_tex_dim(image->image_type),
      .extent_px =
         {
            .width = vk_format_get_plane_width(image->format, plane,
                                               image->extent.width),
            .height = vk_format_get_plane_height(image->format, plane,
                                                 image->extent.height),
            .depth = image->extent.depth,
         },
      .array_size = image->array_layers,
      .nr_samples = image->samples,
      .nr_slices = image->mip_levels,
      .crc = plane == 0 && has_crc,
   };
}

/* PANVK_G2_CRC_BPP (debug.mesa.panvk.g2.crc.bpp), experiment, default 4: largest pixel size
 * in bytes that still gets a CRC table. Upstream stops at 4; LOR's scene targets are
 * RGBA16F (8 bytes), so they never get transaction elimination. Needs PANVK_G2_AFBC_CRC=1
 * as well when the target is AFBC. */
static unsigned
panvk_g2_crc_bpp(void)
{
   static int bpp = -1;
   if (bpp < 0)
      bpp = CLAMP(debug_get_num_option("PANVK_G2_CRC_BPP", 4), 0, 16);
   return bpp;
}

static bool
panvk_should_checksum(struct panvk_image *image,
                      const VkImageCreateInfo *pCreateInfo)
{
   if (PANVK_DEBUG(NO_CRC))
      return false;

   const bool anb_crc = panvk_image_anb_crc(image);
   const VkImageDrmFormatModifierExplicitCreateInfoEXT *explicit_info =
      vk_find_struct_const(pCreateInfo->pNext,
                           IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT);
   if (explicit_info && !anb_crc)
      return false;

   /* Linear images are only allowed if they are WSI images created
    * internally. Otherwise, they can be modified on host without the CRC
    * tracking knowing about it. */
   const struct wsi_image_create_info *wsi_info =
      vk_find_struct_const(pCreateInfo->pNext, WSI_IMAGE_CREATE_INFO_MESA);
   if ((image->vk.tiling == VK_IMAGE_TILING_LINEAR ||
        image->vk.drm_format_mod == DRM_FORMAT_MOD_LINEAR) &&
       !wsi_info && !anb_crc)
      return false;

   if (pCreateInfo->imageType != VK_IMAGE_TYPE_2D ||
       pCreateInfo->arrayLayers != 1 ||
       !(pCreateInfo->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ||
       pCreateInfo->flags & (VK_IMAGE_CREATE_SPARSE_BINDING_BIT |
                             VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) ||
       pCreateInfo->usage &
          (VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
           (anb_crc && panvk_g2_anb_crc_level() >= 2 ? 0 : VK_IMAGE_USAGE_STORAGE_BIT) |
           VK_IMAGE_USAGE_HOST_TRANSFER_BIT))
      return false;

   /* WSI images created internally are safe even when aliasing since they use
    * identical layouts and bind the same memory. */
   if ((pCreateInfo->flags & VK_IMAGE_CREATE_ALIAS_BIT) && !wsi_info)
      return false;

   enum pipe_format pfmt =
      select_plane_pfmt(image, image->vk.drm_format_mod, 0);
   unsigned bytes_per_pixel =
      MAX2(image->vk.samples, 1) * util_format_get_blocksize(pfmt);
   return bytes_per_pixel <= panvk_g2_crc_bpp();
}

static VkResult
panvk_image_init_layouts(struct panvk_image *image,
                         const VkImageCreateInfo *pCreateInfo)
{
   /* For single plane:
    * - 1 x panvk_image -> 1 x (1 x pan_image -> 1 x pan_image_plane)
    *
    * For multi-plane Z/S and sw YUV:
    * - 1 x panvk_image -> N x (1 x pan_image -> 1 x pan_image_plane)
    *
    * For hw YUV texturing:
    * - 1 x panvk_image -> 1 x (1 x pan_image -> N x pan_image_plane)
    */
   struct panvk_device *dev = to_panvk_device(image->vk.base.device);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   unsigned arch = pan_arch(phys_dev->kmod.dev->props.gpu_id);
   const VkImageDrmFormatModifierExplicitCreateInfoEXT *explicit_info =
      vk_find_struct_const(
         pCreateInfo->pNext,
         IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT);
   const struct wsi_image_create_info *wsi_info =
      vk_find_struct_const(pCreateInfo->pNext, WSI_IMAGE_CREATE_INFO_MESA);

   const struct pan_mod_handler *mod_handler =
      pan_mod_get_handler(arch, image->vk.drm_format_mod);
   const bool should_checksum =
      arch >= 10 && panvk_should_checksum(image, pCreateInfo);
   const bool crc_external = should_checksum && panvk_image_anb_crc(image);
   if (panvk_image_anb_crc(image))
      mesa_logi("panvk: ANB CRC %s: %ux%u format %d usage 0x%x flags 0x%x tiling %d "
                "modifier 0x%" PRIx64 " samples %u layers %u",
                should_checksum ? "on" : "off", image->vk.extent.width,
                image->vk.extent.height, image->vk.format, (unsigned)image->vk.usage,
                (unsigned)image->vk.create_flags, image->vk.tiling, image->vk.drm_format_mod,
                image->vk.samples, image->vk.array_layers);
   image->crc_safe_external = should_checksum && (wsi_info != NULL || crc_external);
   if (!mod_handler)
      return panvk_errorf(image->vk.base.device, VK_ERROR_INITIALIZATION_FAILED,
                          "no layout handler for modifier 0x%" PRIx64,
                          image->vk.drm_format_mod);

   /* initialize pan_image props and mod_handler */
   if (panvk_image_use_yuv_tex(arch, image->vk.format)) {
      const enum pipe_format pfmt = vk_format_to_pipe_format(image->vk.format);
      image->planes[0].image = (struct pan_image){
         .props = get_pan_image_props(&image->vk, pfmt, 0, should_checksum),
         .mod_handler = mod_handler,
      };
      image->planes[0].image.props.crc_external =
         image->planes[0].image.props.crc && crc_external;
   } else {
      for (uint8_t plane = 0; plane < image->plane_count; plane++) {
         const enum pipe_format pfmt =
            select_plane_pfmt(image, image->vk.drm_format_mod, plane);
         image->planes[plane].image = (struct pan_image){
            .props =
               get_pan_image_props(&image->vk, pfmt, plane, should_checksum),
            .mod_handler = mod_handler,
         };
         image->planes[plane].image.props.crc_external =
            image->planes[plane].image.props.crc && crc_external;
      }
   }

   /* initialize plane layout */
   const bool use_strict_import = strict_import(image);
   struct pan_image_layout_constraints plane_layout = {
      .offset_B = 0,
   };
   for (uint8_t plane = 0; plane < image->plane_count; plane++) {
      if (explicit_info) {
         plane_layout = (struct pan_image_layout_constraints){
            .offset_B = explicit_info->pPlaneLayouts[plane].offset,
            .wsi_row_pitch_B = explicit_info->pPlaneLayouts[plane].rowPitch,
            .wsi_array_pitch_B = explicit_info->pPlaneLayouts[plane].arrayPitch,
            .strict = use_strict_import,
         };
      }

      struct pan_image *pan_img = PAN_IMAGE_FROM(arch, image, plane);
      const uint8_t pan_plane = PAN_IMAGE_PLANE_INDEX_FROM(arch, image, plane);

      pan_img->planes[pan_plane] = &image->planes[plane].plane;
      if (!pan_image_layout_init(arch, pan_img, pan_plane, &plane_layout)) {
         return panvk_error(image->vk.base.device,
                            VK_ERROR_INITIALIZATION_FAILED);
      }

      if (!is_disjoint(image) && !explicit_info)
         plane_layout.offset_B += image->planes[plane].plane.layout.data_size_B;
   }

   return VK_SUCCESS;
}

static void
panvk_image_pre_mod_select_meta_adjustments(struct panvk_image *image)
{
   const VkImageAspectFlags aspects = vk_format_aspects(image->vk.format);
   const VkImageUsageFlags all_usage =
      image->vk.usage | image->vk.stencil_usage;

   /* We do image blit/resolve with vk_meta, so when an image is flagged as
    * being a potential transfer source, we also need to add the sampled usage.
    */
   if (image->vk.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
      image->vk.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
   if (image->vk.stencil_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
      image->vk.stencil_usage |= VK_IMAGE_USAGE_SAMPLED_BIT;

   /* Similarly, image that can be a transfer destination can be attached
    * as a color or depth-stencil attachment by vk_meta. */
   if (image->vk.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) {
      if (aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
         image->vk.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;

      if (aspects & VK_IMAGE_ASPECT_COLOR_BIT)
         image->vk.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   }

   if (image->vk.stencil_usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)
      image->vk.stencil_usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;

   /* vk_meta creates 2D array views of 3D images. */
   if (all_usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT &&
       image->vk.image_type == VK_IMAGE_TYPE_3D)
      image->vk.create_flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;

   /* Needed for resolve operations. */
   if (image->vk.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
      image->vk.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;

   if (image->vk.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT &&
       aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
      image->vk.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;

   if (image->vk.stencil_usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
      image->vk.stencil_usage |= VK_IMAGE_USAGE_SAMPLED_BIT;

   if ((image->vk.usage &
        (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) &&
       vk_format_is_compressed(image->vk.format)) {
      /* We need to be able to create RGBA views of compressed formats for
       * vk_meta copies.
       *
       * FIXME: this might cause LINEAR to be used instead of a better modifier.
       * See https://gitlab.freedesktop.org/panfrost/mesa/-/issues/271 for
       * details.
       */
      image->vk.create_flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
      if (!panvk_image_supports_tiled_block_copies(image))
         image->vk.create_flags |= VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT;
   }
}

static void
panvk_image_post_mod_select_meta_adjustments(struct panvk_image *image)
{
   const VkImageAspectFlags aspects = vk_format_aspects(image->vk.format);

   /* If the image didn't end up using AFBC, we should add the storage flag
    * to allow vkmeta to take the compute based copying path. */
   if ((image->vk.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
       (aspects & VK_IMAGE_ASPECT_COLOR_BIT) &&
       !drm_is_afbc(image->vk.drm_format_mod)) {
      image->vk.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
   }
}

static uint64_t
panvk_image_plane_size(const struct panvk_image *image, unsigned plane)
{
   const struct pan_image_layout *layout = &image->planes[plane].plane.layout;
   return layout->slices[0].offset_B + layout->data_size_B;
}

static uint64_t
panvk_image_get_total_size(const struct panvk_image *image)
{
   if (image->g2_plain.size)
      return image->g2_plain.size;

   uint64_t size = 0;
   for (uint8_t plane = 0; plane < image->plane_count; plane++)
      size = MAX2(size, panvk_image_plane_size(image, plane));
   return size;
}

/* CRCs say what a tile holds as long as nobody but the image writes there. With memory shared
 * between resources (transient targets), another one writes the pixels but not the CRCs, and when
 * the image is cleared to what it held before, tiles are dropped and keep what the other one left.
 * Nor may the CRCs be cleared when the image is bound: the other one can be in use.
 * VK_IMAGE_CREATE_ALIAS_BIT, which says so, is not needed for this. So keep all bound memory in a
 * tree. An image bound to memory in use gets no CRCs; one whose memory something else is bound to
 * later does not rely on them any more (passes being recorded count on it having them, and command
 * buffers recorded before still read them, so they have to stay right).
 * PANVK_G2_CRC_ALIAS (debug.mesa.panvk.g2.crc.alias), default true. */
DEBUG_GET_ONCE_BOOL_OPTION(g2_crc_alias, "PANVK_G2_CRC_ALIAS", true)

static void
g2_alias_no_crc(struct panvk_image *image, bool bound)
{
   if (!image)
      return;

   /* Only plane 0 can have them. */
   struct pan_image_props *props = &image->planes[0].image.props;

   if (!props->crc || props->crc_external || props->crc_shared)
      return;
   if (bound)
      p_atomic_set(&props->crc_shared, true);
   else
      props->crc = false;
   panvk_g2_trace("crcalias %ux%u format %d bound %d", image->vk.extent.width,
                  image->vk.extent.height, image->vk.format, bound);
}

/* Returns false when nothing else is bound to any of the memory. */
static bool
g2_alias_add_locked(struct panvk_device *dev, struct panvk_g2_alias_entry *e,
                    struct panvk_image *image, uint64_t lo, uint64_t size)
{
   bool shared = false;

   simple_mtx_assert_locked(&dev->g2_alias.lock);
   if (!debug_get_option_g2_crc_alias() || e->listed || !lo || !size ||
       pan_arch(dev->kmod.dev->props.gpu_id) != 15)
      return true;

   /* The tree has 32-bit keys: pages, then a closer look. */
   assert((lo + size - 1) >> 44 == 0);
   e->lo = lo;
   e->hi = lo + size;
   e->crc = image;
   e->node.interval = (struct uinterval){lo >> 12, (lo + size - 1) >> 12};

   uinterval_tree_foreach(struct panvk_g2_alias_entry, o, e->node.interval,
                          &dev->g2_alias.tree, node) {
      if (o->lo >= e->hi || e->lo >= o->hi)
         continue;
      g2_alias_no_crc(o->crc, true);
      g2_alias_no_crc(e->crc, false);
      shared = true;
   }
   uinterval_tree_insert(&dev->g2_alias.tree, &e->node);
   e->listed = true;
   return shared;
}

void
panvk_g2_alias_add(struct panvk_device *dev, struct panvk_g2_alias_entry *e,
                   struct panvk_image *image, uint64_t lo, uint64_t size)
{
   simple_mtx_lock(&dev->g2_alias.lock);
   g2_alias_add_locked(dev, e, image, lo, size);
   simple_mtx_unlock(&dev->g2_alias.lock);
}

void
panvk_g2_alias_remove(struct panvk_device *dev, struct panvk_g2_alias_entry *e)
{
   if (!e->listed)
      return;
   simple_mtx_lock(&dev->g2_alias.lock);
   uinterval_tree_remove(&dev->g2_alias.tree, &e->node);
   e->listed = false;
   simple_mtx_unlock(&dev->g2_alias.lock);
}

/* Report the VA ranges of a bound non-sparse image. Disjoint images can place
 * each plane in a different allocation, so they are reported individually.
 * Otherwise the planes share a base and a single range covers the image.
 */
static void
panvk_image_report_binding(struct panvk_device *dev, struct panvk_image *image,
                           VkDeviceAddressBindingTypeEXT type)
{
   if (is_disjoint(image)) {
      for (unsigned plane = 0; plane < image->plane_count; plane++) {
         if (!image->planes[plane].plane.base)
            continue;
         panvk_address_binding_report(dev, &image->vk.base,
                                      image->planes[plane].plane.base,
                                      panvk_image_plane_size(image, plane),
                                      type);
      }
   } else if (image->planes[0].plane.base) {
      /* Its own memory, not what panvk_g2_plain_use() gave the uncompressed form. */
      const struct panvk_image *own =
         image->g2_plain.bo && image->g2_plain.swapped ? image->g2_plain.other : image;

      panvk_address_binding_report(dev, &image->vk.base,
                                   own->planes[0].plane.base,
                                   panvk_image_get_total_size(image), type);
   }
}

static uint64_t
panvk_image_get_sparse_size(const struct panvk_image *image)
{
   struct panvk_device *device = to_panvk_device(image->vk.base.device);
   uint64_t image_size = panvk_image_get_total_size(image);
   uint64_t page_size = panvk_get_gpu_page_size(device);
   return ALIGN_POT(image_size, page_size);
}

/* PANVK_G2_AFBC_STORAGE (debug.mesa.panvk.g2.afbc.storage), default 3. Storage writes cannot go to AFBC, so
 * images with storage usage are not compressed. yuzu and what came from it (Eden) ask for that usage
 * on every colour target whose format allows it, and hardly ever store to one. 2: compress them, and
 * decompress an image when a storage descriptor is written for it. That is only right for an
 * application that writes its descriptors while it records the commands that use them, in the order
 * the commands execute, as those do: descriptors written before that keep the compressed image. 3: 2
 * for those only, by engine name. 1: MEASUREMENT ONLY, storage writes to the compressed images are
 * dropped. 0: off. The uncompressed form only gets memory when it is needed.
 * The thread that writes a descriptor has to be the one that records: with 2 there is no recording
 * thread (panvk_g2_rec_init()). */
DEBUG_GET_ONCE_NUM_OPTION(g2_afbc_storage, "PANVK_G2_AFBC_STORAGE", 3)

unsigned
panvk_g2_afbc_storage(struct vk_physical_device *phys_dev)
{
   const unsigned mode = debug_get_option_g2_afbc_storage();

   if (pan_arch(to_panvk_physical_device(phys_dev)->kmod.dev->props.gpu_id) != 15)
      return 0;
   if (mode != 3)
      return mode;
   const char *engine = phys_dev->instance->app_info.engine_name;

   return engine && !strcmp(engine, "yuzu Emulator") ? 2 : 0;
}

static unsigned
g2_afbc_storage_mode(const struct panvk_image *image, const VkImageCreateInfo *info)
{
   const VkImageUsageFlags both = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
   const unsigned mode = panvk_g2_afbc_storage(image->vk.base.device->physical);

   if (image->vk.format == VK_FORMAT_R32G32_UINT && pan_g2_afbc_rg32_uint_only())
      return 0;

   if (!mode ||
       (image->vk.usage & both) != both || (info->usage & both) != both ||
       (image->vk.usage & VK_IMAGE_USAGE_HOST_TRANSFER_BIT) ||
       (image->vk.create_flags & ~(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT |
                                   VK_IMAGE_CREATE_EXTENDED_USAGE_BIT |
                                   VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)) ||
       (image->vk.compr_flags & VK_IMAGE_COMPRESSION_DISABLED_EXT) ||
       image->vk.external_handle_types || image->plane_count != 1 ||
       image->vk.tiling != VK_IMAGE_TILING_OPTIMAL || image->vk.image_type != VK_IMAGE_TYPE_2D ||
       image->vk.samples != 1 || vk_find_struct_const(info->pNext, WSI_IMAGE_CREATE_INFO_MESA))
      return 0;
   /* Leave textures alone: they get their contents once, from a buffer, which takes a render pass
    * when they are compressed. */
   if (image->vk.mip_levels != 1 || image->vk.array_layers != 1 ||
       image->vk.extent.width * image->vk.extent.height < 128 * 128)
      return 0;
   return mode;
}

/* The same image without compression. */
static VkResult
g2_plain_init(struct panvk_image *plain, const VkImageCreateInfo *info)
{
   plain->vk.compr_flags |= VK_IMAGE_COMPRESSION_DISABLED_EXT;
   return panvk_image_init(plain, info);
}

/* Whether this thread binds descriptors. */
static __thread bool g2_plain_self;

/* Something else for each thread. */
const void *
panvk_g2_plain_thread(void)
{
   return &g2_plain_self;
}

void
panvk_g2_plain_binds(void)
{
   g2_plain_self = true;
}

/* What images were stored to: an application that stores to one is likely to make more like it, and
 * those need not be compressed first. Two kinds in the same place only cost the compression, or the
 * copy. Only with 3: 2 converts every image, for tests. */
static uint64_t
g2_plain_kind(const struct panvk_image *image)
{
   return (uint64_t)image->vk.extent.width << 48 | (uint64_t)image->vk.extent.height << 32 |
          image->vk.format;
}

static uint64_t *
g2_plain_seen(struct panvk_device *dev, const struct panvk_image *image)
{
   return &dev->g2_plain.seen[(g2_plain_kind(image) * 0x9e3779b97f4a7c15ull) >> 58];
}

static bool
g2_plain_likely(struct panvk_device *dev, const struct panvk_image *image)
{
   return debug_get_option_g2_afbc_storage() == 3 &&
          p_atomic_read(g2_plain_seen(dev, image)) == g2_plain_kind(image);
}

/* Memory for the uncompressed form. Not that of the image: commands not executed yet, and
 * descriptors written before, read the compressed one there. */
static bool
g2_plain_alloc(struct panvk_device *dev, struct panvk_image *image)
{
   struct panvk_image *plain = image->g2_plain.other;
   struct panvk_image_plane *plane = &plain->planes[0];
   const struct pan_image_slice_layout *slice = &plane->plane.layout.slices[0];

   if (panvk_priv_bo_create(dev, panvk_image_get_total_size(plain), 0,
                            VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, &image->g2_plain.bo) != VK_SUCCESS) {
      static uint32_t logged;

      image->g2_plain.bo = NULL;
      if (p_atomic_inc_return(&logged) <= 16)
         mesa_loge("panvk g2: no memory for a %ux%u image without compression, storage writes to "
                   "it are lost", image->vk.extent.width, image->vk.extent.height);
      return false;
   }

   struct panvk_priv_bo *bo = image->g2_plain.bo;
   plane->plane.base = bo->addr.dev;
   if (plane->image.props.crc) {
      const uint64_t offset = slice->crc.header_offset_B;
      const uint64_t size = PAN_CRC_HEADER_SIZE_B + slice->crc.size_B;

      memset((uint8_t *)bo->addr.host + offset, 0, size);
      pan_kmod_queue_bo_map_sync(bo->bo, offset, (uint8_t *)bo->addr.host + offset, size,
                                 PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);
   }
   return true;
}

/* A storage descriptor is being written for the image. False: it cannot be stored to. */
bool
panvk_g2_plain_use(struct panvk_device *dev, struct panvk_image *image)
{
   if (p_atomic_read(&image->g2_plain.used))
      return true;
   simple_mtx_lock(&dev->g2_plain.lock);
   if (!image->g2_plain.used) {
      if (!g2_plain_alloc(dev, image)) {
         simple_mtx_unlock(&dev->g2_plain.lock);
         return false;
      }
      p_atomic_set(g2_plain_seen(dev, image), g2_plain_kind(image));
      p_atomic_set(&image->g2_plain.used, 1);
      image->g2_plain.thread = g2_plain_self ? panvk_g2_plain_thread() : NULL;
      list_addtail(&image->g2_plain.link, &dev->g2_plain.images);
      p_atomic_inc(&dev->g2_plain.count);
   }
   simple_mtx_unlock(&dev->g2_plain.lock);
   return true;
}

/* Commands recorded from here on use the uncompressed form, g2_plain.other is the compressed one.
 * Holds g2_plain.lock, for views being made. */
void
panvk_g2_plain_swap(struct panvk_device *dev, struct panvk_image *image)
{
   struct panvk_image *other = image->g2_plain.other;

   simple_mtx_assert_locked(&dev->g2_plain.lock);
   assert(!image->g2_plain.swapped);
   SWAP(image->planes[0], other->planes[0]);
   image->planes[0].image.planes[0] = &image->planes[0].plane;
   other->planes[0].image.planes[0] = &other->planes[0].plane;
   SWAP(image->vk.drm_format_mod, other->vk.drm_format_mod);
   image->g2_plain.swapped = true;
}

VkResult
panvk_image_init(struct panvk_image *image,
                 const VkImageCreateInfo *pCreateInfo)
{
   /* Needs to happen early for some panvk_image_ helpers to work. */
   image->plane_count = get_plane_count(image);

   /* Add any create/usage flags that might be needed for meta operations.
    * This is run before the modifier selection because some
    * usage/create_flags influence the modifier selection logic. */
   panvk_image_pre_mod_select_meta_adjustments(image);

   /* Now that we've patched the create/usage flags, we can proceed with the
    * modifier selection. */
   const VkImageUsageFlags usage = image->vk.usage;
   const unsigned g2_storage = g2_afbc_storage_mode(image, pCreateInfo);
   if (g2_storage)
      image->vk.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT;
   image->vk.drm_format_mod = panvk_image_get_mod(image, pCreateInfo);
   image->vk.usage = usage;
   if (panvk_g2_diagnostics) {
      static uint32_t g2_images;
      if (p_atomic_inc_return(&g2_images) <= 20000)
         panvk_g2_trace("image fmt=%u type=%u tiling=%u usage=%#x flags=%#x %ux%ux%u mips=%u "
                        "layers=%u samples=%u mod=%#" PRIx64,
                        image->vk.format, image->vk.image_type, image->vk.tiling,
                        usage, image->vk.create_flags, image->vk.extent.width,
                        image->vk.extent.height, image->vk.extent.depth, image->vk.mip_levels,
                        image->vk.array_layers, image->vk.samples, image->vk.drm_format_mod);
   }

   /* Some modifiers like AFBC affect some decisions we make for vkmeta, but
    * we don't want to outright prevent these modifiers. If those weren't used,
    * we apply additional flags here. */
   panvk_image_post_mod_select_meta_adjustments(image);

   VkResult result = panvk_image_init_layouts(image, pCreateInfo);
   if (result == VK_SUCCESS && g2_storage == 2 && drm_is_afbc(image->vk.drm_format_mod)) {
      struct panvk_image plain = {0};

      vk_image_init(image->vk.base.device, &plain.vk, pCreateInfo);
      result = g2_plain_init(&plain, pCreateInfo);
      if (result == VK_SUCCESS) {
         image->g2_plain.size = MAX2(panvk_image_get_total_size(image),
                                     panvk_image_get_total_size(&plain));
      }
      vk_image_finish(&plain.vk);
   }
   return result;
}

/* False when the memory cannot be mapped. */
static bool
g2_zero_mem(struct panvk_device_memory *mem, uint64_t offset, uint64_t size)
{
   const bool temporary_map = mem->addr.host == NULL;
   uint8_t *cpu_map = temporary_map ? pan_kmod_bo_mmap(mem->bo, PROT_READ | PROT_WRITE,
                                                       MAP_SHARED, NULL)
                                    : mem->addr.host;

   if (cpu_map == NULL || cpu_map == MAP_FAILED)
      return false;
   memset(cpu_map + offset, 0, size);
   pan_kmod_queue_bo_map_sync(mem->bo, offset, cpu_map + offset, size,
                              PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);
   if (temporary_map)
      os_munmap(cpu_map, pan_kmod_bo_size(mem->bo));
   return true;
}

static void
panvk_image_plane_bind_mem(struct panvk_device *dev,
                           struct panvk_image_plane *plane,
                           struct panvk_device_memory *mem, uint64_t offset)
{
   plane->plane.base = mem->addr.dev + offset;
   plane->mem = mem;
   plane->mem_offset = offset;

   if (plane->image.props.crc && plane->image.props.crc_external) {
      struct pan_image_slice_layout *slice = &plane->plane.layout.slices[0];
      const uint64_t size = PAN_CRC_HEADER_SIZE_B + slice->crc.size_B;

      if (!plane->crc_bo &&
          panvk_priv_bo_create(dev, size, 0, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT,
                               &plane->crc_bo) != VK_SUCCESS) {
         plane->image.props.crc = false;
         return;
      }

      memset(plane->crc_bo->addr.host, 0, size);
      pan_kmod_queue_bo_map_sync(plane->crc_bo->bo, 0, plane->crc_bo->addr.host, size,
                                 PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);

      /* Every user adds the CRC offsets to plane.base, so offsets that wrap around (u64)
       * land in the CRC buffer. */
      slice->crc.header_offset_B = plane->crc_bo->addr.dev - plane->plane.base;
      slice->crc.offset_B = slice->crc.header_offset_B + PAN_CRC_HEADER_SIZE_B;
      mesa_logi("panvk: ANB CRC buffer %" PRIu64 " bytes at 0x%" PRIx64 " for image at 0x%" PRIx64
                ", row stride %u", size, plane->crc_bo->addr.dev, plane->plane.base,
                (unsigned)slice->crc.stride_B);
      return;
   }
   /* Zero-initialize CRC state. If CRC state is not mapped on the host, do a
    * temporary mapping just for this operation. */
   if (plane->image.props.crc) {
      const struct pan_image_slice_layout *slice =
         &plane->plane.layout.slices[0];
      uint64_t state_offset = offset + slice->crc.header_offset_B;

      bool temporary_map = mem->addr.host == NULL;
      uint8_t *cpu_map = temporary_map
                            ? pan_kmod_bo_mmap(mem->bo, PROT_READ | PROT_WRITE,
                                               MAP_SHARED, NULL)
                            : mem->addr.host;
      if (cpu_map == 0 || cpu_map == MAP_FAILED) {
         plane->image.props.crc = false;
         return;
      }

      size_t crc_size = PAN_CRC_HEADER_SIZE_B + slice->crc.size_B;
      memset(cpu_map + state_offset, 0, crc_size);
      pan_kmod_queue_bo_map_sync(mem->bo, state_offset, cpu_map + state_offset,
                                 crc_size, PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);

      if (temporary_map) {
         int ret = os_munmap(cpu_map, pan_kmod_bo_size(mem->bo));
         assert(!ret);
      }
   }
}

static void
panvk_image_plane_bind_addr(struct panvk_device *dev,
                            struct panvk_image_plane *plane,
                            uint64_t addr)
{
   plane->plane.base = addr;
}

static void
create_ms_images(struct panvk_device *dev, struct panvk_image *img,
                 const VkImageCreateInfo *pCreateInfo,
                 const VkAllocationCallbacks *pAllocator)
{
   struct panvk_physical_device *pdev =
      to_panvk_physical_device(dev->vk.physical);

   VkPhysicalDeviceImageFormatInfo2 info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
      .format = pCreateInfo->format,
      .type = pCreateInfo->imageType,
      .tiling = pCreateInfo->tiling,
      .usage = pCreateInfo->usage,
      .flags = pCreateInfo->flags,
   };
   VkImageFormatProperties2 properties = {};
   panvk_GetPhysicalDeviceImageFormatProperties2(
      vk_physical_device_to_handle(&pdev->vk), &info, &properties);

   VkImageCreateInfo ms_img_info = *pCreateInfo;

   assert(ms_img_info.flags &
          VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT);
   ms_img_info.flags &=
      ~VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT;

   for (uint32_t msaa_idx = 0; msaa_idx < ARRAY_SIZE(img->ms_imgs);
        ++msaa_idx) {
      VkSampleCountFlagBits msaa = 1 << (msaa_idx + 1);

      if ((properties.imageFormatProperties.sampleCounts & msaa) == 0) {
         img->ms_imgs[msaa_idx] = VK_NULL_HANDLE;
         continue;
      }

      ms_img_info.samples = msaa;

      panvk_CreateImage(panvk_device_to_handle(dev), &ms_img_info, pAllocator,
                        &img->ms_imgs[msaa_idx]);

      struct panvk_image *res = panvk_image_from_handle(img->ms_imgs[msaa_idx]);
      assert(res->vk.format == img->vk.format);
      assert(res->plane_count == img->plane_count);
   }
}

/* See Vulkan spec, 35.4.3. Standard Sparse Image Block Shapes for details */
enum {
   STANDARD_SPARSE_BLOCK_SIZE_B = 65536,
};

VKAPI_ATTR VkResult VKAPI_CALL
panvk_CreateImage(VkDevice device, const VkImageCreateInfo *pCreateInfo,
                  const VkAllocationCallbacks *pAllocator, VkImage *pImage)
{
   VK_FROM_HANDLE(panvk_device, dev, device);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);
   VkResult result;

   if (panvk_android_is_gralloc_image(pCreateInfo)) {
      return panvk_android_create_gralloc_image(device, pCreateInfo, pAllocator,
                                                pImage);
   }

   if (wsi_common_is_swapchain_image(pCreateInfo)) {
      return wsi_common_create_swapchain_image(&phys_dev->wsi_device,
                                               pCreateInfo,
                                               pImage);
   }

   struct panvk_image *image =
      vk_image_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*image));
   if (!image)
      return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   result = panvk_image_init(image, pCreateInfo);
   if (result != VK_SUCCESS) {
      vk_image_destroy(&dev->vk, pAllocator, &image->vk);
      return result;
   }

   if (image->g2_plain.size) {
      image->g2_plain.other = vk_image_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*image));
      result = image->g2_plain.other ? g2_plain_init(image->g2_plain.other, pCreateInfo)
                                     : panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
      if (result != VK_SUCCESS)
         goto err_destroy_image;
      p_atomic_set(&dev->g2_plain.on, 1);
   }

   /* The app's usage, not the one widened for vk_meta above. */
   image->bc_emu.linear_sampled = pCreateInfo->tiling == VK_IMAGE_TILING_LINEAR &&
                                  (pCreateInfo->usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
                                  panvk_bc_emu_format(phys_dev, image->vk.format);

   uint64_t size = panvk_image_get_total_size(image);

   /*
    * From the Vulkan spec:
    *
    *    If the size of the resultant image would exceed maxResourceSize, then
    *    vkCreateImage must fail and return VK_ERROR_OUT_OF_DEVICE_MEMORY.
    */
   if (size > panvk_get_max_resource_size(phys_dev)) {
      result = panvk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      goto err_destroy_image;
   }

   if (image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) {
      uint64_t va_range = panvk_image_get_sparse_size(image);
      /* Sparse images must be aligned to the sparse block size */
      uint64_t alignment =
         MAX2(pan_choose_gpu_va_alignment(dev->kmod.vm, va_range),
              STANDARD_SPARSE_BLOCK_SIZE_B);

      image->sparse.device_address =
         panvk_as_alloc(dev, PANVK_NO_EXEC_VA_HEAP, va_range, alignment);
      if (!image->sparse.device_address) {
         result = panvk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);
         goto err_destroy_image;
      }

      for (unsigned plane = 0; plane < image->plane_count; plane++) {
         panvk_image_plane_bind_addr(dev, &image->planes[plane],
                                     image->sparse.device_address);
      }

      if ((image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT) ||
          PANVK_DEBUG(FORCE_BLACKHOLE)) {
         /* Map last so that we don't have a possibility of getting any more
          * errors, in which case we'd have to unmap.
          */
         struct pan_kmod_vm_op map = {
            .type = PAN_KMOD_VM_OP_TYPE_MAP,
            .va = {
               .start = image->sparse.device_address,
               .size = va_range,
            },
            .flags = PAN_KMOD_VM_OP_OP_MAP_SPARSE,
         };

         int ret = pan_kmod_vm_bind(dev->kmod.vm, PAN_KMOD_VM_OP_MODE_IMMEDIATE,
                                    &map, 1);
         if (ret) {
            result = panvk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);
            goto err_free_va;
         }
      }
   }

   if (image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT)
      panvk_address_binding_report(dev, &image->vk.base,
                                   image->sparse.device_address,
                                   panvk_image_get_sparse_size(image),
                                   VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT);

   if (pCreateInfo->flags &
       VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT)
      create_ms_images(dev, image, pCreateInfo, pAllocator);

   *pImage = panvk_image_to_handle(image);
   return VK_SUCCESS;

err_free_va:
   if (image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT)
      panvk_as_free(dev, image->sparse.device_address,
                    panvk_image_get_sparse_size(image));

err_destroy_image:
   if (image->g2_plain.other)
      vk_image_destroy(&dev->vk, pAllocator, &image->g2_plain.other->vk);
   vk_image_destroy(&dev->vk, pAllocator, &image->vk);
   return result;
}

VKAPI_ATTR void VKAPI_CALL
panvk_DestroyImage(VkDevice _device, VkImage _image,
                   const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   VK_FROM_HANDLE(panvk_image, image, _image);

   if (!image)
      return;

#ifdef VK_USE_PLATFORM_ANDROID_KHR
   if (image->vk.anb_memory &&
       pan_kmod_dev_is_kbase(device->kmod.dev) &&
       pan_arch(device->kmod.dev->props.gpu_id) == 15)
      pan_kmod_kbase_csf_wait_idle(device->kmod.dev);
#endif

   panvk_bc_emu_untrack_image(device, image);
   for (uint8_t plane = 0; plane < PANVK_MAX_PLANES; plane++)
      panvk_g2_alias_remove(device, &image->g2_alias[plane]);

   if (image->vk.create_flags &
       VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT) {
      for (uint32_t i = 0; i < ARRAY_SIZE(image->ms_imgs); ++i) {
         panvk_DestroyImage(_device, image->ms_imgs[i], pAllocator);
      }
   }

   if (image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) {
      uint64_t va_range = panvk_image_get_sparse_size(image);

      panvk_address_binding_report(device, &image->vk.base,
                                   image->sparse.device_address, va_range,
                                   VK_DEVICE_ADDRESS_BINDING_TYPE_UNBIND_EXT);

      struct pan_kmod_vm_op unmap = {
         .type = PAN_KMOD_VM_OP_TYPE_UNMAP,
         .va = {
            .start = image->sparse.device_address,
            .size = va_range,
         },
      };
      ASSERTED int ret = pan_kmod_vm_bind(
         device->kmod.vm, PAN_KMOD_VM_OP_MODE_IMMEDIATE, &unmap, 1);
      assert(!ret);

      panvk_as_free(device, image->sparse.device_address, va_range);
   } else {
      panvk_image_report_binding(device, image,
                                 VK_DEVICE_ADDRESS_BINDING_TYPE_UNBIND_EXT);
   }

   for (unsigned plane = 0; plane < image->plane_count; plane++) {
      if (image->planes[plane].crc_bo)
         panvk_priv_bo_unref(image->planes[plane].crc_bo);
   }

   if (image->g2_plain.other) {
      simple_mtx_lock(&device->g2_plain.lock);
      if (image->g2_plain.used && !image->g2_plain.swapped) {
         list_del(&image->g2_plain.link);
         p_atomic_dec(&device->g2_plain.count);
      }
      simple_mtx_unlock(&device->g2_plain.lock);
      vk_image_destroy(&device->vk, pAllocator, &image->g2_plain.other->vk);
      if (image->g2_plain.bo)
         panvk_priv_bo_unref(image->g2_plain.bo);
   }

   vk_image_destroy(&device->vk, pAllocator, &image->vk);
}

static void
get_image_subresource_layout(const struct panvk_image *image,
                             const VkImageSubresource2 *subres2,
                             VkSubresourceLayout2 *layout2)
{
   const VkImageSubresource *subres = &subres2->imageSubresource;
   VkSubresourceLayout *layout = &layout2->subresourceLayout;
   unsigned plane = panvk_plane_index(image, subres->aspectMask);
   assert(plane < PANVK_MAX_PLANES);

   const struct pan_image_slice_layout *slice_layout =
      &image->planes[plane].plane.layout.slices[subres->mipLevel];

   layout->offset =
      slice_layout->offset_B +
      (subres->arrayLayer * image->planes[plane].plane.layout.array_stride_B);
   layout->size = slice_layout->crc.size_B &&
                        !image->planes[plane].image.props.crc_external
                     ? slice_layout->crc.header_offset_B -
                                                slice_layout->offset_B
                                           : slice_layout->size_B;
   layout->arrayPitch = image->planes[plane].plane.layout.array_stride_B;

   if (drm_is_afbc(image->vk.drm_format_mod)) {
      struct panvk_physical_device *phys_dev =
         to_panvk_physical_device(image->vk.base.device->physical);
      unsigned arch = pan_arch(phys_dev->kmod.dev->props.gpu_id);
      const struct pan_image *pan_img = PAN_IMAGE_FROM(arch, image, plane);
      const uint8_t pan_plane = PAN_IMAGE_PLANE_INDEX_FROM(arch, image, plane);

      /* row/depth pitch expressed in (AFBC superblocks * payload size). */
      layout->rowPitch =
         pan_image_get_wsi_row_pitch(pan_img, pan_plane, subres->mipLevel);
      layout->depthPitch = slice_layout->afbc.surface_stride_B;
   } else {
      layout->rowPitch = slice_layout->tiled_or_linear.row_stride_B;
      layout->depthPitch = slice_layout->tiled_or_linear.surface_stride_B;
   }

   VkImageCompressionPropertiesEXT *compression_props =
      vk_find_struct(layout2->pNext, IMAGE_COMPRESSION_PROPERTIES_EXT);
   if (compression_props) {
      panvk_image_set_compression_props(compression_props,
                                        drm_is_afbc(image->vk.drm_format_mod));
   }

   VkSubresourceHostMemcpySize *memcpy_size =
      vk_find_struct(layout2->pNext, SUBRESOURCE_HOST_MEMCPY_SIZE);
   if (memcpy_size) {
      /* When copying to/from a D24S8 image, we can't use the normal memcpy
       * path because we need to interleave the depth/stencil components. For
       * the stencil aspect, the copied data only needs 1 byte/px instead of 4.
       */
      if (image->vk.format == VK_FORMAT_D24_UNORM_S8_UINT &&
          image->plane_count == 1) {
         switch (subres->aspectMask) {
            case VK_IMAGE_ASPECT_DEPTH_BIT:
               memcpy_size->size = slice_layout->size_B;
               break;
            case VK_IMAGE_ASPECT_STENCIL_BIT:
               memcpy_size->size = slice_layout->size_B / 4;
               break;
            default:
               UNREACHABLE("invalid aspect");
         }
      } else {
         memcpy_size->size = slice_layout->size_B;
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_GetImageSubresourceLayout2(VkDevice device, VkImage image,
                                 const VkImageSubresource2 *pSubresource,
                                 VkSubresourceLayout2 *pLayout)
{
   VK_FROM_HANDLE(panvk_image, img, image);

   get_image_subresource_layout(img, pSubresource, pLayout);
}

VKAPI_ATTR void VKAPI_CALL
panvk_GetDeviceImageSubresourceLayoutKHR(
   VkDevice device, const VkDeviceImageSubresourceInfoKHR *pInfo,
   VkSubresourceLayout2KHR *pLayout)
{
   VK_FROM_HANDLE(panvk_device, dev, device);
   struct panvk_image image = {0};

   vk_image_init(&dev->vk, &image.vk, pInfo->pCreateInfo);
   panvk_image_init(&image, pInfo->pCreateInfo);
   get_image_subresource_layout(&image, pInfo->pSubresource, pLayout);
   vk_image_finish(&image.vk);
}

static uint64_t
panvk_image_get_sparse_binding_granularity(struct panvk_image *image)
{
   struct panvk_device *dev = to_panvk_device(image->vk.base.device);

   assert(image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT);

   if (image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT)
      return panvk_get_sparse_block_desc(image->vk.image_type, image->vk.format).size_B;

   return panvk_get_gpu_page_size(dev);
}

static void
append_ms_to_ss_memory_reqs(VkMemoryRequirements2 *pMemoryRequirements,
                            const VkMemoryRequirements2 *append)
{
   pMemoryRequirements->memoryRequirements.alignment =
      MAX2(pMemoryRequirements->memoryRequirements.alignment,
           append->memoryRequirements.alignment);
   /* After the previous images, align this images start properly. */
   pMemoryRequirements->memoryRequirements.size =
      align(pMemoryRequirements->memoryRequirements.size,
            append->memoryRequirements.alignment);
   pMemoryRequirements->memoryRequirements.size +=
      append->memoryRequirements.size;
   pMemoryRequirements->memoryRequirements.memoryTypeBits &=
      append->memoryRequirements.memoryTypeBits;
   assert(pMemoryRequirements->memoryRequirements.memoryTypeBits != 0);
}

VKAPI_ATTR void VKAPI_CALL
panvk_GetImageMemoryRequirements2(VkDevice device,
                                  const VkImageMemoryRequirementsInfo2 *pInfo,
                                  VkMemoryRequirements2 *pMemoryRequirements)
{
   VK_FROM_HANDLE(panvk_image, image, pInfo->image);
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(image->vk.base.device->physical);

   /* For sparse resources alignment specifies binding granularity, rather than
    * the alignment requirement. It's up to us to satisfy the alignment
    * requirement when allocating the VA range.
    */
   const uint64_t alignment =
      image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT
         ? panvk_image_get_sparse_binding_granularity(image)
         : 4096;
   const VkImagePlaneMemoryRequirementsInfo *plane_info =
      vk_find_struct_const(pInfo->pNext, IMAGE_PLANE_MEMORY_REQUIREMENTS_INFO);
   const bool disjoint = is_disjoint(image);
   const VkImageAspectFlags aspects =
      plane_info ? plane_info->planeAspect : image->vk.aspects;
   uint8_t plane = panvk_plane_index(image, aspects);
   const uint64_t size_non_sparse =
      disjoint ? image->planes[plane].plane.layout.data_size_B :
      panvk_image_get_total_size(image);
   const uint64_t size =
      image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT
         ? align64(size_non_sparse, alignment)
         : size_non_sparse;

   pMemoryRequirements->memoryRequirements.memoryTypeBits =
      BITFIELD_MASK(phys_dev->memory.type_count);
   pMemoryRequirements->memoryRequirements.alignment = alignment;
   pMemoryRequirements->memoryRequirements.size = size;

   vk_foreach_struct(sType, ext, pMemoryRequirements->pNext) {
      switch (sType) {
      case VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS: {
         VkMemoryDedicatedRequirements *dedicated = ext;
         dedicated->requiresDedicatedAllocation =
            vk_image_is_android_hardware_buffer(&image->vk);
         dedicated->prefersDedicatedAllocation = dedicated->requiresDedicatedAllocation;
         break;
      }
      default:
         vk_debug_ignored_stype(sType);
         break;
      }
   }

   if (image->vk.create_flags &
       VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT) {
      for (uint32_t i = 0; i < ARRAY_SIZE(image->ms_imgs); ++i) {
         if (image->ms_imgs[i] == VK_NULL_HANDLE)
            continue;

         VkImageMemoryRequirementsInfo2 info = *pInfo;
         info.image = image->ms_imgs[i];

         VkMemoryRequirements2 sub_reqs_2 = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
            .memoryRequirements = {},
         };
         panvk_GetImageMemoryRequirements2(device, &info, &sub_reqs_2);
         append_ms_to_ss_memory_reqs(pMemoryRequirements, &sub_reqs_2);
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_GetDeviceImageMemoryRequirements(VkDevice device,
                                       const VkDeviceImageMemoryRequirements *pInfo,
                                       VkMemoryRequirements2 *pMemoryRequirements)
{
   VK_FROM_HANDLE(panvk_device, dev, device);

   /* Make a copy so we can turn off the ms2ss flag. */
   VkDeviceImageMemoryRequirements info = *pInfo;
   VkImageCreateInfo create_info = *(pInfo->pCreateInfo);
   create_info.flags &=
      ~VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT;
   info.pCreateInfo = &create_info;

   struct panvk_image image = {0};
   vk_image_init(&dev->vk, &image.vk, &create_info);
   panvk_image_init(&image, &create_info);

   VkImageMemoryRequirementsInfo2 info2 = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
      .image = panvk_image_to_handle(&image),
   };
   panvk_GetImageMemoryRequirements2(device, &info2, pMemoryRequirements);
   vk_image_finish(&image.vk);

   if (pInfo->pCreateInfo->flags &
       VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT) {
      for (uint32_t msaa_idx = 0; msaa_idx < ARRAY_SIZE(image.ms_imgs);
           ++msaa_idx) {
         /* idx 0 has sample count 2, 1 has sample count 4, ... */
         create_info.samples = 1 << (msaa_idx + 1);
         create_info.flags &=
            ~VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT;

         VkMemoryRequirements2 msaa_reqs = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
            .memoryRequirements = {},
         };
         panvk_GetDeviceImageMemoryRequirements(device, &info, &msaa_reqs);
         append_ms_to_ss_memory_reqs(pMemoryRequirements, &msaa_reqs);
      }
   }
}

/* Sparse block extents, in texel blocks, single sample.
 * Indexed by log2(texel block size in bytes).
 * See Vulkan spec, 35.4.3. Standard Sparse Image Block Shapes for details. */
static struct VkExtent3D standard_sparse_2d_blocks[] = {
   /*  1 */ {256, 256, 1},
   /*  2 */ {256, 128, 1},
   /*  4 */ {128, 128, 1},
   /*  8 */ {128, 64, 1},
   /* 16 */ {64, 64, 1},
};

struct panvk_sparse_block_desc
panvk_get_sparse_block_desc(VkImageType type, VkFormat format)
{
   const struct util_format_description *fmt_desc = vk_format_description(format);

   uint32_t texel_block_size_B = fmt_desc->block.bits / 8;

   switch (type) {
   case VK_IMAGE_TYPE_2D:
   case VK_IMAGE_TYPE_3D: {
      if (!util_is_power_of_two_nonzero(texel_block_size_B))
         break;

      uint32_t texel_block_size_B_log2 = util_logbase2(texel_block_size_B);
      if (texel_block_size_B_log2 >= ARRAY_SIZE(standard_sparse_2d_blocks))
         break;
      struct VkExtent3D extent = standard_sparse_2d_blocks[texel_block_size_B_log2];

      assert(extent.width * extent.height * extent.depth * texel_block_size_B == STANDARD_SPARSE_BLOCK_SIZE_B);

      extent.width *= fmt_desc->block.width;
      extent.height *= fmt_desc->block.height;
      extent.depth *= fmt_desc->block.depth;

      return (struct panvk_sparse_block_desc){
         .extent = extent,
         .size_B = STANDARD_SPARSE_BLOCK_SIZE_B,
         .standard = type == VK_IMAGE_TYPE_2D,
      };
   }

   default:
      break;
   }

   return (struct panvk_sparse_block_desc){};
}

VkSparseImageFormatProperties
panvk_get_sparse_image_fmt_props(VkImageType type, VkFormat format)
{
   struct panvk_sparse_block_desc sblock_desc = panvk_get_sparse_block_desc(type, format);
   if (!panvk_sparse_block_is_valid(sblock_desc))
      return (VkSparseImageFormatProperties){};

   VkSparseImageFormatProperties fmt_props = {};
   fmt_props.aspectMask = vk_format_aspects(format);
   fmt_props.imageGranularity = sblock_desc.extent;
   if (!sblock_desc.standard)
      fmt_props.flags |= VK_SPARSE_IMAGE_FORMAT_NONSTANDARD_BLOCK_SIZE_BIT;
   return fmt_props;
}

VKAPI_ATTR void VKAPI_CALL
panvk_GetImageSparseMemoryRequirements2(
   VkDevice device, const VkImageSparseMemoryRequirementsInfo2 *pInfo,
   uint32_t *pSparseMemoryRequirementCount,
   VkSparseImageMemoryRequirements2 *pSparseMemoryRequirements)
{
   VK_FROM_HANDLE(panvk_image, image, pInfo->image);
   VK_OUTARRAY_MAKE_TYPED(VkSparseImageMemoryRequirements2, out, pSparseMemoryRequirements,
                          pSparseMemoryRequirementCount);

   if (!(image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT))
      return;

   /* We only support single-plane images right now. See
    * https://gitlab.freedesktop.org/panfrost/mesa/-/issues/243 details. */
   unsigned plane_idx = 0;

   struct panvk_sparse_block_desc sblock = panvk_get_sparse_block_desc(image->vk.image_type, image->vk.format);
   assert(panvk_sparse_block_is_valid(sblock));

   struct panvk_image_plane *plane = &image->planes[plane_idx];

   unsigned mip_tail_first_lod = 0;
   uint64_t mip_tail_begin = 0;
   for (unsigned level = 0; level < plane->image.props.nr_slices; level++) {
      uint64_t offset = plane->plane.layout.slices[level].offset_B;
      if (!util_is_aligned(offset, sblock.size_B))
         break;
      mip_tail_first_lod = level;
      mip_tail_begin = offset;
   }

   uint64_t mip_tail_end = plane->plane.layout.array_stride_B;

   vk_outarray_append_typed(VkSparseImageMemoryRequirements2, &out, p) {
      p->memoryRequirements = (VkSparseImageMemoryRequirements){
         .formatProperties = panvk_get_sparse_image_fmt_props(image->vk.image_type, image->vk.format),
         .imageMipTailFirstLod = mip_tail_first_lod,
         .imageMipTailSize = mip_tail_end - mip_tail_begin,
         .imageMipTailOffset = mip_tail_begin,
         .imageMipTailStride = plane->plane.layout.array_stride_B,
      };
   }
}

VKAPI_ATTR void VKAPI_CALL
panvk_GetDeviceImageSparseMemoryRequirements(VkDevice device,
                                             const VkDeviceImageMemoryRequirements *pInfo,
                                             uint32_t *pSparseMemoryRequirementCount,
                                             VkSparseImageMemoryRequirements2 *pSparseMemoryRequirements)
{
   VK_FROM_HANDLE(panvk_device, dev, device);

   struct panvk_image image = {0};
   vk_image_init(&dev->vk, &image.vk, pInfo->pCreateInfo);
   panvk_image_init(&image, pInfo->pCreateInfo);

   VkImageSparseMemoryRequirementsInfo2 info2 = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_SPARSE_MEMORY_REQUIREMENTS_INFO_2,
      .image = panvk_image_to_handle(&image),
   };
   panvk_GetImageSparseMemoryRequirements2(device, &info2,
      pSparseMemoryRequirementCount, pSparseMemoryRequirements);
   vk_image_finish(&image.vk);
}

static VkResult panvk_image_bind(struct panvk_device *dev,
                                 const VkBindImageMemoryInfo *bind_info);

static void
bind_ms_images(struct panvk_device *dev, const VkBindImageMemoryInfo *bind_info)
{
   VK_FROM_HANDLE(panvk_image, image, bind_info->image);

   uint64_t total_size = 0;
   {
      VkImageMemoryRequirementsInfo2 reqs_info = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
         .image = bind_info->image,
      };
      VkMemoryRequirements2 reqs2 = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
         .memoryRequirements = {},
      };
      panvk_GetImageMemoryRequirements2(panvk_device_to_handle(dev), &reqs_info,
                                        &reqs2);

      total_size = reqs2.memoryRequirements.size;
   }

   uint64_t sub_sz[ARRAY_SIZE(image->ms_imgs)];
   uint64_t sub_al[ARRAY_SIZE(image->ms_imgs)];

   for (uint32_t i = 0; i < ARRAY_SIZE(image->ms_imgs); ++i) {
      if (image->ms_imgs[i] == VK_NULL_HANDLE) {
         sub_sz[i] = 0;
         sub_al[i] = 1;
         continue;
      }

      VkImageMemoryRequirementsInfo2 reqs_info = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
         .image = image->ms_imgs[i],
      };
      VkMemoryRequirements2 reqs2 = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
         .memoryRequirements = {},
      };
      panvk_GetImageMemoryRequirements2(panvk_device_to_handle(dev), &reqs_info,
                                        &reqs2);

      sub_sz[i] = reqs2.memoryRequirements.size;
      sub_al[i] = reqs2.memoryRequirements.alignment;
   }

   /*
    *           sub_imgs_aligned_size
    *        ----------------------------
    * [ base, sub_0, sub_1, sub_2, sub_3 ]
    *  -->-> -->->       ...      ------>
    *  sz a  sz a                size only
    */
   uint64_t sub_imgs_aligned_size = 0;
   for (uint32_t i = 0; i < ARRAY_SIZE(image->ms_imgs); ++i) {
      sub_imgs_aligned_size += sub_sz[i];
      if (i < ARRAY_SIZE(image->ms_imgs) - 1) {
         sub_imgs_aligned_size = align(sub_imgs_aligned_size, sub_al[i + 1]);
      }
   }

   uint64_t sub_image_offset =
      bind_info->memoryOffset + total_size - sub_imgs_aligned_size;

   for (uint32_t i = 0; i < ARRAY_SIZE(image->ms_imgs); ++i) {
      if (image->ms_imgs[i] == VK_NULL_HANDLE)
         continue;

      sub_image_offset = align(sub_image_offset, sub_al[i]);

      VkBindImageMemoryInfo sub_bind_info = {
         .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
         .image = image->ms_imgs[i],
         .memory = bind_info->memory,
         .memoryOffset = sub_image_offset,
      };

      ASSERTED const VkResult res = panvk_image_bind(dev, &sub_bind_info);
      assert(res == VK_SUCCESS);

      sub_image_offset += sub_sz[i];
   }
}

static VkResult
panvk_image_bind(struct panvk_device *dev,
                 const VkBindImageMemoryInfo *bind_info)
{
   VK_FROM_HANDLE(panvk_image, image, bind_info->image);
   VK_FROM_HANDLE(panvk_device_memory, mem, bind_info->memory);
   uint64_t offset = bind_info->memoryOffset;

   assert(!(image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT));

   if (!mem) {
      VkDeviceMemory mem_handle;
#ifdef VK_USE_PLATFORM_ANDROID_KHR
      VkResult result =
         panvk_android_get_wsi_memory(dev, bind_info, &mem_handle);
      if (result != VK_SUCCESS)
         return result;
#else
      const VkBindImageMemorySwapchainInfoKHR *swapchain_info =
         vk_find_struct_const(bind_info->pNext,
                              BIND_IMAGE_MEMORY_SWAPCHAIN_INFO_KHR);
      assert(swapchain_info && swapchain_info->swapchain != VK_NULL_HANDLE);
      mem_handle = wsi_common_get_memory(swapchain_info->swapchain,
                                         swapchain_info->imageIndex);
#endif
      mem = panvk_device_memory_from_handle(mem_handle);
      offset = 0;
   }

   assert(mem);
   if (is_disjoint(image)) {
      const VkBindImagePlaneMemoryInfo *plane_info =
         vk_find_struct_const(bind_info->pNext, BIND_IMAGE_PLANE_MEMORY_INFO);
      const uint8_t plane =
         panvk_plane_index(image, plane_info->planeAspect);
      simple_mtx_lock(&dev->g2_alias.lock);
      g2_alias_add_locked(dev, &image->g2_alias[plane], image, mem->addr.dev + offset,
                          panvk_image_plane_size(image, plane));
      panvk_image_plane_bind_mem(dev, &image->planes[plane], mem, offset);
      simple_mtx_unlock(&dev->g2_alias.lock);
      /* Disjoint planes are bound one per call, so report just this one to
       * avoid re-emitting a BIND for planes bound by earlier calls.
       */
      panvk_address_binding_report(dev, &image->vk.base,
                                   image->planes[plane].plane.base,
                                   panvk_image_plane_size(image, plane),
                                   VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT);
   } else {
      /* Binding clears the CRCs. Keep others from binding, and then using, the memory till then. */
      simple_mtx_lock(&dev->g2_alias.lock);
      const bool shared =
         g2_alias_add_locked(dev, &image->g2_alias[0], image, mem->addr.dev + offset,
                             panvk_image_get_total_size(image));
      for (unsigned plane = 0; plane < image->plane_count; plane++)
         panvk_image_plane_bind_mem(dev, &image->planes[plane], mem, offset);
      if (image->g2_plain.other) {
         const struct pan_image_slice_layout *slice = &image->planes[0].plane.layout.slices[0];

         /* The emulator starts passes with the old contents of new images. Whatever was in the
          * memory is no valid header, and what another resource has there is not ours to clear. */
         if (shared || g2_plain_likely(dev, image) ||
             !g2_zero_mem(mem, offset + slice->offset_B, slice->afbc.header.surface_size_B)) {
            struct panvk_image_plane *plain = &image->g2_plain.other->planes[0];

            if (shared)
               plain->image.props.crc = false;
            panvk_image_plane_bind_mem(dev, plain, mem, offset);
            simple_mtx_lock(&dev->g2_plain.lock);
            image->g2_plain.used = 1;
            panvk_g2_plain_swap(dev, image);
            simple_mtx_unlock(&dev->g2_plain.lock);
         }
      }
      simple_mtx_unlock(&dev->g2_alias.lock);
      panvk_image_report_binding(dev, image,
                                 VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT);
   }

   if (!!(image->vk.create_flags &
          VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT))
      bind_ms_images(dev, bind_info);

   if (image->bc_emu.linear_sampled)
      panvk_bc_emu_track_linear(dev, image);

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_BindImageMemory2(VkDevice device, uint32_t bindInfoCount,
                       const VkBindImageMemoryInfo *pBindInfos)
{
   VK_FROM_HANDLE(panvk_device, dev, device);
   VkResult result = VK_SUCCESS;

   for (uint32_t i = 0; i < bindInfoCount; i++) {
      const VkBindMemoryStatus *bind_status =
         vk_find_struct_const(&pBindInfos[i], BIND_MEMORY_STATUS);
      VkResult bind_result = panvk_image_bind(dev, &pBindInfos[i]);
      if (bind_status)
         *bind_status->pResult = bind_result;
      if (bind_result != VK_SUCCESS)
         result = bind_result;
   }

   return result;
}
