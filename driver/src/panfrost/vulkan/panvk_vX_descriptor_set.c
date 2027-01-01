/*
 * Copyright © 2024 Collabora Ltd.
 * Copyright © 2025 Arm Ltd.
 * Copyright © 2026 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <fcntl.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>

#include "util/mesa-blake3.h"
#include "vk_alloc.h"
#include "vk_common_entrypoints.h"
#include "vk_descriptor_update_template.h"
#include "vk_descriptors.h"
#include "vk_format.h"
#include "vk_log.h"
#include "vk_util.h"

#include "util/bitset.h"
#include "util/u_debug.h"

#include "genxml/gen_macros.h"

#include "panvk_buffer.h"
#include "panvk_buffer_view.h"
#include "panvk_descriptor_set.h"
#include "panvk_descriptor_set_layout.h"
#include "panvk_device.h"
#include "panvk_device_memory.h"
#include "panvk_entrypoints.h"
#include "panvk_g2_trace.h"
#include "panvk_image.h"
#include "panvk_image_view.h"
#include "panvk_macros.h"
#include "panvk_priv_bo.h"
#include "panvk_sampler.h"

#if PAN_ARCH == 15
DEBUG_GET_ONCE_BOOL_OPTION(g2_desc_sparse, "PANVK_G2_DESC_SPARSE", false)
#endif

static const void *
get_desc_slot_ptr(struct panvk_descriptor_set *set, uint32_t binding,
                  uint32_t elem, struct panvk_subdesc_info subdesc)
{
   const struct panvk_descriptor_set_binding_layout *binding_layout =
      &set->layout->bindings[binding];

   uint32_t offset = panvk_get_desc_index(binding_layout, elem, subdesc);

   assert(offset < set->layout->desc_count);

   return (char *)set->descs.host + offset * PANVK_DESCRIPTOR_SIZE;
}

static void
write_desc_data(struct panvk_descriptor_set *set, uint32_t binding,
                uint32_t elem, struct panvk_subdesc_info subdesc,
                uint32_t desc_offset, const void *desc_data, size_t desc_size)
{
   const struct panvk_descriptor_set_binding_layout *binding_layout =
      &set->layout->bindings[binding];

   uint32_t index = panvk_get_desc_index(binding_layout, elem, subdesc);

   assert(index < set->layout->desc_count);
   assert(index + DIV_ROUND_UP(desc_size, PANVK_DESCRIPTOR_SIZE) <=
          set->layout->desc_count);

   uint32_t offset_B = desc_offset + index * PANVK_DESCRIPTOR_SIZE;

#if PAN_ARCH == 15
   if (set->descs.dirty_max && desc_size) {
      const size_t end = offset_B + desc_size;
      const size_t gap = offset_B > set->descs.dirty_max
                           ? offset_B - set->descs.dirty_max
                           : end < set->descs.dirty_min ? set->descs.dirty_min - end : 0;
      if (gap >= 4096 && debug_get_option_g2_desc_sparse() &&
          set->pool && set->pool->mem.bo)
         panvk_per_arch(descriptor_set_flush)(set);
   }
#endif

   memcpy((char *)set->descs.host + offset_B, desc_data, desc_size);

   set->descs.dirty_min = MIN2(set->descs.dirty_min, offset_B);
   set->descs.dirty_max = MAX2(set->descs.dirty_max, offset_B + desc_size);
}

#define write_desc(set, binding, elem, desc, subdesc)                          \
   do {                                                                        \
      static_assert(sizeof(*(desc)) == PANVK_DESCRIPTOR_SIZE,                  \
                    "wrong descriptor size");                                  \
      write_desc_data(set, binding, elem, subdesc, 0,                          \
                      (desc), PANVK_DESCRIPTOR_SIZE);                          \
   } while (0)

#if PAN_ARCH >= 9
#define write_nulldesc(set, binding, elem, subdesc)                            \
   do {                                                                        \
      struct mali_null_descriptor_packed null_desc;                            \
      pan_pack(&null_desc, NULL_DESCRIPTOR, cfg)                               \
         ;                                                                     \
      write_desc(set, binding, elem, &null_desc, (subdesc));                   \
   } while (0)
#else
/* See panvk_device::null_descs. */
static void
write_nulldesc_v7(struct panvk_descriptor_set *set, uint32_t binding, uint32_t elem,
                  struct panvk_subdesc_info subdesc, VkDescriptorType type)
{
   const struct panvk_device *dev = to_panvk_device(set->base.device);
   const uint32_t *desc;
   uint32_t zero[8] = {0};

   switch (type) {
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
      desc = dev->null_descs.valid ? dev->null_descs.tex : NULL;
      break;
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
      desc = dev->null_descs.valid ? dev->null_descs.img : NULL;
      break;
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      desc = dev->null_descs.valid ? dev->null_descs.texel : NULL;
      break;
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
      /* Size 0 behind the bounds check that nullDescriptor forces on (panvk_ssbo_robustness). */
      struct panvk_ssbo_addr *ssbo = (struct panvk_ssbo_addr *)zero;
      ssbo->base_addr = dev->null_descs.zero_addr;
      desc = zero;
      break;
   }
   default:
      /* The 4 KB of zeroes as a UBO: a null UBO only has to read zeros. Not a 0-entry UBO: a
       * pointer 0 read-faults the job, and 0 entries at a mapped pointer made the job end
       * TERMINATED (measured, probe/mali/robust/vkrobust.c). */
      pan_pack((struct mali_uniform_buffer_packed *)zero, UNIFORM_BUFFER, cfg) {
         cfg.pointer = dev->null_descs.zero_addr;
         cfg.entries = 4096 / 16;
      }
      desc = zero;
      break;
   }
   if (desc)
      write_desc_data(set, binding, elem, subdesc, 0, desc, PANVK_DESCRIPTOR_SIZE);
}

#define write_nulldesc(set, binding, elem, subdesc)                            \
   do {                                                                        \
   } while (0)
#endif

static void
write_sampler_desc(struct panvk_descriptor_set *set,
                   const VkDescriptorImageInfo *const pImageInfo,
                   uint32_t binding, uint32_t elem, bool write_immutable)
{
   const struct panvk_descriptor_set_binding_layout *binding_layout =
      &set->layout->bindings[binding];

   struct panvk_sampler *sampler;

   if (binding_layout->immutable_samplers) {
      if (!write_immutable)
         return;
      sampler = binding_layout->immutable_samplers[elem];
   } else {
      if (!pImageInfo)
         return;
      sampler = panvk_sampler_from_handle(pImageInfo->sampler);
   }

   if (!sampler) {
      for (uint8_t plane = 0; plane < binding_layout->samplers_per_desc;
           plane++)
         write_nulldesc(set, binding, elem,
                        get_sampler_subdesc_info(binding_layout->type, plane));
      return;
   }

   for (uint8_t plane = 0; plane < sampler->desc_count; plane++) {
      write_desc(set, binding, elem, &sampler->descs[plane],
                 get_sampler_subdesc_info(binding_layout->type, plane));
   }
}

static void
write_image_view_desc(struct panvk_descriptor_set *set,
                      const VkDescriptorImageInfo *const pImageInfo,
                      uint32_t binding, uint32_t elem, VkDescriptorType type)
{
   if (!pImageInfo)
      return;

   const struct panvk_descriptor_set_binding_layout *binding_layout =
      &set->layout->bindings[binding];

   if (pImageInfo->imageView == VK_NULL_HANDLE) {
      for (uint8_t plane = 0; plane < binding_layout->textures_per_desc;
           plane++) {
#if PAN_ARCH < 9
         write_nulldesc_v7(set, binding, elem,
                           type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                              ? NO_SUBDESC
                              : get_tex_subdesc_info(type, plane),
                           type);
#else
         write_nulldesc(set, binding, elem,
                        get_tex_subdesc_info(binding_layout->type, plane));
#endif
      }
      return;
   }

   VK_FROM_HANDLE(panvk_image_view, view, pImageInfo->imageView);

#if PAN_ARCH == 15
   if (panvk_g2_diagnostics && type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
      struct panvk_image *image = container_of(view->vk.image, struct panvk_image, vk);
      if (!p_atomic_xchg(&image->g2_sto_seen, 1))
         panvk_g2_trace("image stored %ux%u fmt=%d view=%d usage=%#x afbc=%d", image->vk.extent.width,
                        image->vk.extent.height, image->vk.format, view->vk.view_format,
                        image->vk.usage, drm_is_afbc(image->vk.drm_format_mod));
   }
#endif

#if PAN_ARCH == 15
   if (view->has_g2_plain) {
      struct panvk_image *image = container_of(view->vk.image, struct panvk_image, vk);
      struct panvk_device *dev = to_panvk_device(image->vk.base.device);
      const bool storage = type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      const bool plain = storage ? panvk_g2_plain_use(dev, image)
                                 : p_atomic_read(&image->g2_plain.used) != 0;

      if (plain && !p_atomic_read(&view->g2_plain.ready))
         panvk_per_arch(g2_plain_view_init)(dev, view);
      for (uint8_t plane = 0; plane < binding_layout->textures_per_desc; plane++) {
         const struct panvk_subdesc_info subdesc = get_tex_subdesc_info(type, plane);

         if (storage && !plain) /* out of memory */
            write_nulldesc(set, binding, elem, subdesc);
         else
            write_desc(set, binding, elem,
                       storage ? &view->descs.storage_tex[0]
                       : plain ? &view->g2_plain.tex : &view->descs.tex[0], subdesc);
      }
      return;
   }
#endif

   for (uint8_t plane = 0; plane < binding_layout->textures_per_desc; plane++) {
      struct panvk_subdesc_info subdesc = get_tex_subdesc_info(type, plane);
#if PAN_ARCH >= 9
      if (type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && drm_is_afbc(view->vk.image->drm_format_mod))
         write_nulldesc(set, binding, elem, subdesc); /* PANVK_G2_AFBC_STORAGE=1 */
      else if (type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
         write_desc(set, binding, elem, &view->descs.storage_tex[plane],
                    subdesc);
      else
         write_desc(set, binding, elem, &view->descs.tex[plane], subdesc);
#else
      if (type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
         write_desc(set, binding, elem, &view->descs.img_attrib_buf,
                    NO_SUBDESC);
      else
         write_desc(set, binding, elem, &view->descs.tex[plane], subdesc);
#endif
   }
}

static void
write_buffer_desc(struct panvk_descriptor_set *set,
                  const VkDescriptorBufferInfo *const info, uint32_t binding,
                  uint32_t elem, VkDescriptorType type)
{
   if (info->buffer == VK_NULL_HANDLE) {
#if PAN_ARCH < 9
      write_nulldesc_v7(set, binding, elem, NO_SUBDESC, type);
#else
      write_nulldesc(set, binding, elem, NO_SUBDESC);
#endif
      return;
   }

   VK_FROM_HANDLE(panvk_buffer, buffer, info->buffer);
   const uint64_t range = panvk_buffer_range(buffer, info->offset, info->range);
   assert(range <= UINT32_MAX);

#if PAN_ARCH < 9
   if (type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
      struct panvk_ssbo_addr desc = {
         .base_addr = panvk_buffer_gpu_ptr(buffer, info->offset),
         .size = align(range, 4),
      };

      write_desc(set, binding, elem, &desc, NO_SUBDESC);
   } else {
      struct {
         struct mali_uniform_buffer_packed ubo;
         uint32_t pad[6];
      } padded_desc = {0};

      pan_pack(&padded_desc.ubo, UNIFORM_BUFFER, cfg) {
         cfg.pointer = panvk_buffer_gpu_ptr(buffer, info->offset);
         cfg.entries = DIV_ROUND_UP(range, 16);
      }

      write_desc(set, binding, elem, &padded_desc, NO_SUBDESC);
   }
#else
   const bool is_ssbo = type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
   struct mali_buffer_packed desc;

   pan_pack(&desc, BUFFER, cfg) {
      cfg.address = panvk_buffer_gpu_ptr(buffer, info->offset);
      cfg.size = align(range, is_ssbo ? 4 : 16);
   }

   struct panvk_device *dev = to_panvk_device(set->base.device);
   if (unlikely(p_atomic_read(&dev->g2_host_imports)) && !is_ssbo)
      panvk_g2_import_clean(dev, panvk_buffer_gpu_ptr(buffer, info->offset), range,
                            PANVK_G2_IMPORT_CLEAN_STATIC);

   write_desc(set, binding, elem, &desc, NO_SUBDESC);
#endif
}

static void
write_dynamic_buffer_desc(struct panvk_descriptor_set *set,
                          const VkDescriptorBufferInfo *const info,
                          uint32_t binding, uint32_t elem)
{
   /* Default to memory sink (OOB address) */
   uint64_t dev_addr = 0x8ull << 60;
   uint64_t range = 0;

   if (info->buffer != VK_NULL_HANDLE) {
      VK_FROM_HANDLE(panvk_buffer, buffer, info->buffer);

      dev_addr = panvk_buffer_gpu_ptr(buffer, info->offset);
      range = panvk_buffer_range(buffer, info->offset, info->range);
   }

   const struct panvk_descriptor_set_binding_layout *binding_layout =
      &set->layout->bindings[binding];
   uint32_t dyn_buf_idx = binding_layout->desc_idx + elem;

   assert(range <= UINT32_MAX);
   assert(dyn_buf_idx < ARRAY_SIZE(set->dyn_bufs));

   set->dyn_bufs[dyn_buf_idx].dev_addr = dev_addr;
   set->dyn_bufs[dyn_buf_idx].size = range;
}

static void
write_buffer_view_desc(struct panvk_descriptor_set *set,
                       const VkBufferView bufferView, uint32_t binding,
                       uint32_t elem, VkDescriptorType type)
{
   if (bufferView == VK_NULL_HANDLE) {
#if PAN_ARCH < 9
      write_nulldesc_v7(set, binding, elem, NO_SUBDESC, type);
#else
      write_nulldesc(set, binding, elem, NO_SUBDESC);
#endif
      return;
   }

   VK_FROM_HANDLE(panvk_buffer_view, view, bufferView);

#if PAN_ARCH < 9
   struct {
      struct mali_attribute_buffer_packed attr_buf_desc;
      struct mali_attribute_packed attr_desc;
      uint32_t pad[2];
   } padded_desc = {
      .attr_buf_desc = view->descs.attrib_buf,
      .attr_desc = view->descs.attrib,
   };

   write_desc(set, binding, elem, &padded_desc, NO_SUBDESC);
#else
   write_desc(set, binding, elem, &view->descs.buf, NO_SUBDESC);
#endif
}

static void
write_iub(struct panvk_descriptor_set *set, uint32_t binding,
          uint32_t dst_offset, uint32_t count, const void *data)
{
   /* First slot is the actual buffer descriptor. */
   write_desc_data(set, binding, 1, NO_SUBDESC, dst_offset, data, count);
}

static void
panvk_desc_set_report(struct panvk_descriptor_pool *pool,
                      struct panvk_descriptor_set *set,
                      VkDeviceAddressBindingTypeEXT type)
{
   if (set->desc_count && pool->mem.bo)
      panvk_address_binding_report(to_panvk_device(pool->base.device),
                                   &set->base, set->descs.dev,
                                   set->desc_count * PANVK_DESCRIPTOR_SIZE,
                                   type);
}

/* Give back what a set holds besides its descriptors. A set that was never used holds nothing. */
static void
panvk_desc_set_finish(struct panvk_descriptor_pool *pool,
                      struct panvk_descriptor_set *set)
{
   /* Discard constness to call vk_descriptor_set_layout_unref(). */
   struct panvk_descriptor_set_layout *set_layout =
      (struct panvk_descriptor_set_layout *)set->layout;

   if (set->layout_ref)
      vk_descriptor_set_layout_unref(pool->base.device, &set_layout->vk);
   vk_object_base_finish(&set->base);
}

static bool
panvk_desc_pool_sets_hold(const struct panvk_descriptor_pool *pool)
{
   return p_atomic_read_relaxed(&pool->sets_hold) ||
          p_atomic_read_relaxed(&pool->base.device->private_data_next_index);
}

/* Linear pools: free the sets from first_set on. What they hold is given back when they are used
 * again or the pool is destroyed: a reset would have to fetch every one of them otherwise. */
static void
panvk_desc_pool_rewind(struct panvk_descriptor_pool *pool, uint32_t first_set,
                       uint32_t free_descs)
{
   if (!list_is_empty(&pool->base.device->physical->instance->debug_utils.callbacks)) {
      for (uint32_t i = first_set; i < pool->next_set; i++)
         panvk_desc_set_report(pool, &pool->sets[i],
                               VK_DEVICE_ADDRESS_BINDING_TYPE_UNBIND_EXT);
   }

   pool->used_sets = MAX2(pool->used_sets, pool->next_set);
   pool->next_set = first_set;
   pool->free_descs = free_descs;
}

/* heap: give the descriptors back too. A reset does that for all sets at once. */
static void
panvk_desc_pool_free_set(struct panvk_descriptor_pool *pool,
                         struct panvk_descriptor_set *set, bool heap)
{
   uintptr_t set_idx = set - pool->sets;
   assert(set_idx < pool->max_sets);

   if (!BITSET_TEST(pool->free_sets, set_idx)) {
      panvk_desc_set_report(pool, set,
                            VK_DEVICE_ADDRESS_BINDING_TYPE_UNBIND_EXT);

      if (set->desc_count && heap)
         util_vma_heap_free(
            &pool->desc_heap,
            pool->mem.bo ? set->descs.dev : (uintptr_t)set->descs.host,
            set->desc_count * PANVK_DESCRIPTOR_SIZE);

      BITSET_SET(pool->free_sets, set_idx);
      pool->first_free_word = MIN2(pool->first_free_word, BITSET_BITWORD(set_idx));

      panvk_desc_set_finish(pool, set);
      memset(set, 0, offsetof(struct panvk_descriptor_set, dyn_bufs));
   }
}

static void
panvk_destroy_descriptor_pool(struct panvk_device *device,
                              const VkAllocationCallbacks *pAllocator,
                              struct panvk_descriptor_pool *pool)
{
   if (pool->linear) {
      panvk_desc_pool_rewind(pool, 0, 0);
      if (panvk_desc_pool_sets_hold(pool)) {
         for (uint32_t i = 0; i < pool->used_sets; i++)
            panvk_desc_set_finish(pool, &pool->sets[i]);
      }
   } else {
      for (uint32_t i = 0; i < pool->max_sets; i++)
         panvk_desc_pool_free_set(pool, &pool->sets[i], false);
      if (pool->desc_heap_size)
         util_vma_heap_finish(&pool->desc_heap);
   }

   for (uint32_t i = 0; i < ARRAY_SIZE(pool->layouts); i++)
      if (pool->layouts[i].layout)
         vk_descriptor_set_layout_unref(&device->vk, &pool->layouts[i].layout->vk);

   if (pool->desc_bo)
      panvk_priv_bo_unref(pool->desc_bo);
   else
      vk_free2(&device->vk.alloc, pAllocator, pool->mem.host);

   vk_object_free(&device->vk, pAllocator, pool);
}

static VkResult
panvk_init_pool_memory(struct panvk_device *device,
                       struct panvk_descriptor_pool *pool,
                       const VkDescriptorPoolCreateInfo *pCreateInfo,
                       uint64_t pool_size,
                       const VkAllocationCallbacks *pAllocator)
{
   if (!(pCreateInfo->flags & VK_DESCRIPTOR_POOL_CREATE_HOST_ONLY_BIT_EXT)) {
      uint32_t bo_flags =
         panvk_device_adjust_bo_flags(device, PAN_KMOD_BO_FLAG_WB_MMAP);
      VkResult result = panvk_priv_bo_create_for(device, PANVK_G2_LEDGER_DESC_POOL, pool_size,
                                                 bo_flags, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT,
                                                 &pool->desc_bo);
      if (result != VK_SUCCESS)
         return result;

      uint64_t bo_size = pool->desc_bo->bo->size;
      assert(pool_size <= bo_size);

      pool->mem.dev = pool->desc_bo->addr.dev;
      pool->mem.host = pool->desc_bo->addr.host;
      pool->mem.bo = pool->desc_bo->bo;
      pool->desc_heap_size = bo_size;
   } else {
      void *pool_mem = vk_alloc2(&device->vk.alloc, pAllocator, pool_size, 8,
                                 VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (!pool_mem)
         return VK_ERROR_OUT_OF_HOST_MEMORY;

      /* A host-only pool has no bo backing it. */
      pool->desc_bo = NULL;
      pool->mem.host = pool_mem;
      pool->desc_heap_size = pool_size;
   }

   if (pool->linear)
      pool->free_descs = pool->desc_heap_size / PANVK_DESCRIPTOR_SIZE;
   else
      util_vma_heap_init(&pool->desc_heap,
                         pool->mem.bo ? pool->mem.dev : (uintptr_t)pool->mem.host,
                         pool->desc_heap_size);

   return VK_SUCCESS;
}

VkResult
panvk_per_arch(CreateSamplerYcbcrConversion)(
   VkDevice _device, const VkSamplerYcbcrConversionCreateInfo *pCreateInfo,
   const VkAllocationCallbacks *pAllocator, VkSamplerYcbcrConversion *pYcbcrConversion)
{
   VK_FROM_HANDLE(panvk_device, device, _device);

   p_atomic_set(&device->ycbcr_seen, 1);
   return vk_common_CreateSamplerYcbcrConversion(_device, pCreateInfo, pAllocator,
                                                 pYcbcrConversion);
}

VkResult
panvk_per_arch(CreateDescriptorPool)(
   VkDevice _device, const VkDescriptorPoolCreateInfo *pCreateInfo,
   const VkAllocationCallbacks *pAllocator, VkDescriptorPool *pDescriptorPool)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   const bool linear =
      !(pCreateInfo->flags & VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT);

   VK_MULTIALLOC(ma);
   VK_MULTIALLOC_DECL(&ma, struct panvk_descriptor_pool, pool, 1);
   VK_MULTIALLOC_DECL(&ma, BITSET_WORD, free_sets,
                      linear ? 0 : BITSET_WORDS(pCreateInfo->maxSets));
   VK_MULTIALLOC_DECL(&ma, struct panvk_descriptor_set, sets,
                      pCreateInfo->maxSets);

   if (!vk_object_multizalloc(&device->vk, &ma, pAllocator,
                              VK_OBJECT_TYPE_DESCRIPTOR_POOL))
      return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   /* PANVK_G2_MEM_SAVE bit 5: a combined image sampler takes more than a texture and a sampler only
    * with a YCbCr conversion. The application is told to ask for more then
    * (combinedImageSamplerDescriptorCount); one that does not still gets the room once there is a
    * conversion. The size of inline uniform blocks is in bytes. A pool that frees single sets keeps
    * the room, it hides fragmentation. */
   const bool exact = linear && (panvk_g2_mem_save() & 32);
   const bool ycbcr = !exact || p_atomic_read(&device->ycbcr_seen);
   const VkDescriptorPoolInlineUniformBlockCreateInfo *iub_info = vk_find_struct_const(
      pCreateInfo->pNext, DESCRIPTOR_POOL_INLINE_UNIFORM_BLOCK_CREATE_INFO);

   uint32_t desc_count = 0;
   for (unsigned i = 0; i < pCreateInfo->poolSizeCount; ++i) {
      if (exact && iub_info &&
          pCreateInfo->pPoolSizes[i].type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
         /* panvk_get_iub_desc_count() of every block, each rounded up */
         desc_count += pCreateInfo->pPoolSizes[i].descriptorCount / PANVK_DESCRIPTOR_SIZE;
      } else if (!vk_descriptor_type_is_dynamic(pCreateInfo->pPoolSizes[i].type)) {
         const struct panvk_descriptor_set_binding_layout layout = {
            .type = pCreateInfo->pPoolSizes[i].type,
            .textures_per_desc = ycbcr ? PANVK_MAX_PLANES : 1,
            .samplers_per_desc = ycbcr ? PANVK_MAX_DESCS_PER_SAMPLER : 1,
         };
         desc_count += panvk_get_desc_stride(&layout) *
                       pCreateInfo->pPoolSizes[i].descriptorCount;
      }
   }

   if (exact && iub_info)
      desc_count += 2 * iub_info->maxInlineUniformBlockBindings;

   /* initialize to all ones to indicate all sets are free */
   if (!linear)
      BITSET_SET_COUNT(free_sets, 0, pCreateInfo->maxSets);
   pool->linear = linear;
   pool->free_sets = free_sets;
   pool->sets = sets;
   pool->max_sets = pCreateInfo->maxSets;

   if (desc_count) {
      /* adjust desc_count to account for 1 dummy sampler per descriptor set */
      desc_count += pool->max_sets;

      uint64_t pool_size = desc_count * PANVK_DESCRIPTOR_SIZE;
      VkResult result = panvk_init_pool_memory(device, pool, pCreateInfo,
                                               pool_size, pAllocator);
      if (result != VK_SUCCESS) {
         panvk_destroy_descriptor_pool(device, pAllocator, pool);
         return result;
      }
   }

   *pDescriptorPool = panvk_descriptor_pool_to_handle(pool);
   return VK_SUCCESS;
}

void
panvk_per_arch(DestroyDescriptorPool)(VkDevice _device, VkDescriptorPool _pool,
                                      const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   VK_FROM_HANDLE(panvk_descriptor_pool, pool, _pool);

   if (pool)
      panvk_destroy_descriptor_pool(device, pAllocator, pool);
}

static void
desc_set_write_immutable_samplers(struct panvk_descriptor_set *set,
                                  uint32_t variable_count)
{
   const struct panvk_descriptor_set_layout *layout = set->layout;

   for (uint32_t b = 0; b < layout->binding_count; b++) {
      if (layout->bindings[b].type != VK_DESCRIPTOR_TYPE_SAMPLER &&
          layout->bindings[b].type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
         continue;

      if (layout->bindings[b].immutable_samplers == NULL)
         continue;

      uint32_t array_size = layout->bindings[b].desc_count;

      if (layout->bindings[b].flags &
          VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT_EXT)
         array_size = variable_count;

      for (uint32_t j = 0; j < array_size; j++) {
         struct panvk_sampler *sampler =
            layout->bindings[b].immutable_samplers[j];
         if (!sampler) {
            for (uint8_t plane = 0;
                 plane < layout->bindings[b].samplers_per_desc; plane++)
               write_nulldesc(
                  set, b, j,
                  get_sampler_subdesc_info(layout->bindings[b].type, plane));
            continue;
         }
         for (uint8_t plane = 0; plane < sampler->desc_count; plane++) {
            write_desc(set, b, j,
                       &sampler->descs[plane],
                       get_sampler_subdesc_info(layout->bindings[b].type,
                                                plane));
         }
      }
   }
}

static void
panvk_init_iub(struct panvk_descriptor_set *set, uint32_t binding,
               uint32_t variable_count)
{
   const struct panvk_descriptor_set_binding_layout *binding_layout =
      &set->layout->bindings[binding];

   bool has_variable_count =
      binding_layout->flags &
      VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT_EXT;

   /* The first element is the buffer descriptor. */
   uint32_t iub_data_offset =
      panvk_get_desc_index(binding_layout, 1, NO_SUBDESC) *
      PANVK_DESCRIPTOR_SIZE;
   uint64_t iub_data_dev = set->descs.dev + iub_data_offset;
   uint32_t iub_desc_count = has_variable_count ?
      panvk_get_iub_desc_count(variable_count) : binding_layout->desc_count;
   uint32_t iub_size_dev = panvk_get_iub_size(iub_desc_count);

#if PAN_ARCH < 9
   struct {
      struct mali_uniform_buffer_packed ubo;
      uint32_t pad[6];
   } padded_desc = {0};

   pan_pack(&padded_desc.ubo, UNIFORM_BUFFER, cfg) {
      cfg.pointer = iub_data_dev;
      cfg.entries = iub_size_dev;
   }
   write_desc(set, binding, 0, &padded_desc, NO_SUBDESC);
#else
   struct mali_buffer_packed desc;

   pan_pack(&desc, BUFFER, cfg) {
      cfg.address = iub_data_dev;
      cfg.size = align(iub_size_dev, 16);
   }
   write_desc(set, binding, 0, &desc, NO_SUBDESC);
#endif
}

/* What the pool knows of a layout, NULL if the slots it may use all belong to other ones. A slot
 * is never given back while the pool lives, and the reference it holds keeps the address from
 * being reused by another layout. */
static const struct panvk_desc_pool_layout *
panvk_desc_pool_get_layout(struct panvk_descriptor_pool *pool,
                           struct panvk_descriptor_set_layout *layout)
{
   const uintptr_t a = (uintptr_t)layout;
   const unsigned h = (a >> 4) ^ (a >> 12);

   if (likely(pool->last_layout.layout == layout))
      return &pool->last_layout;

   for (unsigned i = 0; i < PANVK_DESC_POOL_PROBES; i++) {
      struct panvk_desc_pool_layout *l =
         &pool->layouts[(h + i) % PANVK_DESC_POOL_LAYOUTS];

      if (l->layout && l->layout != layout)
         continue;
      if (!l->layout) {
         vk_descriptor_set_layout_ref(&layout->vk);
         l->layout = layout;
         l->bindings = layout->bindings;
         l->desc_count = layout->desc_count;
         l->dyn_buf_count = layout->dyn_buf_count;
         l->plain = layout->plain;
      }
      pool->last_layout = *l;
      return l;
   }
   return NULL;
}

static VkResult
panvk_desc_pool_allocate_set(struct panvk_descriptor_pool *pool,
                             struct panvk_descriptor_set_layout *layout,
                             uint32_t variable_count,
                             struct panvk_descriptor_set **out)
{
   const struct panvk_desc_pool_layout *known = panvk_desc_pool_get_layout(pool, layout);
   const bool plain = known ? known->plain : layout->plain;
   uint32_t num_descs = known ? known->desc_count : layout->desc_count;

#if defined(__GNUC__)
   /* The update that follows looks the bindings up. */
   if (known) {
      __builtin_prefetch(&layout->desc_count);
      __builtin_prefetch(known->bindings);
      __builtin_prefetch((const char *)known->bindings + 64);
   }
#endif

   if (!plain && layout->binding_count) {
      uint32_t last_binding = layout->binding_count - 1;

      if ((layout->bindings[last_binding].flags &
           VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT_EXT) &&
          !vk_descriptor_type_is_dynamic(layout->bindings[last_binding].type)) {
         if (layout->bindings[last_binding].type ==
             VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
            num_descs -= layout->bindings[last_binding].desc_count;
            num_descs += panvk_get_iub_desc_count(variable_count);
         } else {
            uint32_t desc_stride =
               panvk_get_desc_stride(&layout->bindings[last_binding]);

            num_descs -= layout->bindings[last_binding].desc_count * desc_stride;
            num_descs += variable_count * desc_stride;
         }
      }
   }

   struct panvk_descriptor_set *set;
   uint64_t descs_offset = 0;

   if (pool->linear) {
      if (pool->next_set == pool->max_sets || pool->free_descs < num_descs)
         return panvk_error(pool, VK_ERROR_OUT_OF_POOL_MEMORY);

      set = &pool->sets[pool->next_set++];
      pool->free_descs -= num_descs;
      descs_offset = (uint64_t)pool->free_descs * PANVK_DESCRIPTOR_SIZE;
      if (unlikely(panvk_desc_pool_sets_hold(pool)))
         panvk_desc_set_finish(pool, set);
   } else {
      uint64_t descs_size = num_descs * PANVK_DESCRIPTOR_SIZE;
      const uint32_t words = BITSET_WORDS(pool->max_sets);
      uint32_t word = pool->first_free_word;
      while (word < words && !pool->free_sets[word])
         word++;
      pool->first_free_word = word;
      const uint32_t first_free_set =
         word < words ? word * BITSET_WORDBITS + ffs(pool->free_sets[word]) : 0;
      if (first_free_set == 0 || pool->desc_heap.free_size < descs_size)
         return panvk_error(pool, VK_ERROR_OUT_OF_POOL_MEMORY);

      if (num_descs) {
         const uint64_t addr = util_vma_heap_alloc(&pool->desc_heap, descs_size,
                                                   PANVK_DESCRIPTOR_SIZE);
         if (!addr)
            return panvk_error(pool, VK_ERROR_FRAGMENTED_POOL);
         descs_offset =
            addr - (pool->mem.bo ? pool->mem.dev : (uintptr_t)pool->mem.host);
      }
      set = &pool->sets[first_free_set - 1];
      BITSET_CLEAR(pool->free_sets, first_free_set - 1);
   }

   vk_object_base_init(pool->base.device, &set->base,
                       VK_OBJECT_TYPE_DESCRIPTOR_SET);
   if (!known) {
      vk_descriptor_set_layout_ref(&layout->vk);
      p_atomic_set(&pool->sets_hold, true);
   }
   set->layout_ref = !known;
   set->pool = pool;
   set->layout = layout;
   set->desc_count = num_descs;
   set->descs.dev = num_descs && pool->mem.bo ? pool->mem.dev + descs_offset : 0;
   set->descs.host = (char *)pool->mem.host + descs_offset;
#if defined(__GNUC__)
   /* The update that follows writes the descriptors and flushes them. */
   if (set->descs.dev) {
      __builtin_prefetch(set->descs.host, 1);
      if (num_descs > 2)
         __builtin_prefetch((char *)set->descs.host + 64, 1);
      __builtin_prefetch(&pool->mem.bo->flags);
   }
#endif
   panvk_desc_set_report(pool, set, VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT);
   set->descs.dirty_min = SIZE_MAX;
   set->descs.dirty_max = 0;
   if (known ? known->dyn_buf_count : layout->dyn_buf_count)
      memset(set->dyn_bufs, 0, sizeof(set->dyn_bufs));
   *out = set;
   if (plain)
      return VK_SUCCESS;

   if (layout->g2_clear) {
      for (uint32_t b = 0; b < layout->binding_count; b++) {
         const struct panvk_descriptor_set_binding_layout *bl = &layout->bindings[b];

         if (!panvk_g2_binding_clear(bl))
            continue;
         /* A null descriptor is all zeroes. */
         const size_t lo = (size_t)bl->desc_idx * PANVK_DESCRIPTOR_SIZE;
         const size_t size =
            (size_t)bl->desc_count * panvk_get_desc_stride(bl) * PANVK_DESCRIPTOR_SIZE;

         memset((char *)set->descs.host + lo, 0, size);
         set->descs.dirty_min = MIN2(set->descs.dirty_min, lo);
         set->descs.dirty_max = MAX2(set->descs.dirty_max, lo + size);
      }
   }

   desc_set_write_immutable_samplers(set, variable_count);
   for (uint32_t b = 0; b < layout->binding_count; ++b) {
      if (layout->bindings[b].type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK)
         panvk_init_iub(set, b, variable_count);
   }

   return VK_SUCCESS;
}

/* For one thread at a time: threads that each allocate from pools of their own would write the same
 * cache lines for every set otherwise, and mix their orders. Several may still be in here while
 * another one takes over: the worst that comes of it is a useless prefetch. */
static void
panvk_desc_order_next(struct panvk_desc_order *order,
                      struct panvk_descriptor_pool *pool)
{
#define E(i) order->e[(i) % PANVK_DESC_ORDER_SIZE]
#define READ(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define WRITE(x, v) __atomic_store_n(&(x), v, __ATOMIC_RELAXED)
   /* The address of left_out tells the threads apart. */
   static __thread uint32_t left_out, seen;
   const uintptr_t thread = (uintptr_t)&left_out, last = READ(order->thread);
   if (last != thread) {
      /* Take over once the other one allocates no more: nothing new between two looks at it. */
      if (last) {
         if (++left_out % 32)
            return;
         const uint32_t now = READ(order->at);
         if (now != seen) {
            seen = now;
            return;
         }
      }
      WRITE(order->thread, thread);
   }

   const uintptr_t self = (uintptr_t)pool;
   const uint32_t at = READ(order->at);

   if (READ(E(at - 1).pool) == self)
      return;

   uint32_t follow = READ(order->follow) + 1;
   const bool in_turn = READ(E(follow).pool) == self;
   if (!in_turn) {
      follow++;
      if (READ(E(follow).pool) != self)
         follow = pool->order;
   }
   WRITE(order->follow, follow);

   /* Two ahead. The next one was that a moment ago, unless the order is broken here. */
   for (uint32_t i = in_turn ? 2 : 1; i <= 2; i++) {
      const uintptr_t next = READ(E(follow + i).pool);
      const uintptr_t bindings = READ(E(follow + i).bindings);

      for (uint32_t line = 0; line < 3; line++)
         __builtin_prefetch((void *)(next + line * 64), 1);
      for (uint32_t line = 0; line < 2; line++)
         __builtin_prefetch((void *)(bindings + line * 64));
   }

   WRITE(E(at).pool, self);
   WRITE(E(at).bindings, (uintptr_t)pool->last_layout.bindings);
   pool->order = at;
   WRITE(order->at, at + 1);
#undef E
#undef READ
#undef WRITE
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_per_arch(SetDebugUtilsObjectNameEXT)(
   VkDevice _device, const VkDebugUtilsObjectNameInfoEXT *pNameInfo)
{
   if (pNameInfo->objectType == VK_OBJECT_TYPE_DESCRIPTOR_SET) {
      struct vk_object_base *base = vk_object_base_from_u64_handle(
         pNameInfo->objectHandle, pNameInfo->objectType);
      struct panvk_descriptor_set *set =
         container_of(base, struct panvk_descriptor_set, base);

      p_atomic_set(&set->pool->sets_hold, true);
   }
   return vk_common_SetDebugUtilsObjectNameEXT(_device, pNameInfo);
}

VkResult
panvk_per_arch(AllocateDescriptorSets)(
   VkDevice _device, const VkDescriptorSetAllocateInfo *pAllocateInfo,
   VkDescriptorSet *pDescriptorSets)
{
   VK_FROM_HANDLE(panvk_descriptor_pool, pool, pAllocateInfo->descriptorPool);
   VkResult result = VK_SUCCESS;
   unsigned i;

   struct panvk_descriptor_set *set = NULL;
   const uint32_t first_set = pool->next_set;
   const uint32_t free_descs = pool->free_descs;

   const VkDescriptorSetVariableDescriptorCountAllocateInfo *var_desc_count =
      vk_find_struct_const(
         pAllocateInfo->pNext,
         DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO);

   /* allocate a set of buffers for each shader to contain descriptors */
   for (i = 0; i < pAllocateInfo->descriptorSetCount; i++) {
      VK_FROM_HANDLE(panvk_descriptor_set_layout, layout,
                     pAllocateInfo->pSetLayouts[i]);
      /* If descriptorSetCount is zero or this structure is not included in
       * the pNext chain, then the variable lengths are considered to be zero.
       */
      const uint32_t variable_count =
         var_desc_count && var_desc_count->descriptorSetCount > 0
            ? var_desc_count->pDescriptorCounts[i]
            : 0;

      result = panvk_desc_pool_allocate_set(pool, layout, variable_count, &set);
      if (result != VK_SUCCESS)
         goto err_free_sets;

      pDescriptorSets[i] = panvk_descriptor_set_to_handle(set);
   }

   if (pool->linear && set) {
      struct panvk_desc_order *order = to_panvk_device(pool->base.device)->desc_order;
      if (order)
         panvk_desc_order_next(order, pool);
   }

   return VK_SUCCESS;

err_free_sets:
   if (pool->linear)
      panvk_desc_pool_rewind(pool, first_set, free_descs);
   else
      panvk_per_arch(FreeDescriptorSets)(_device, pAllocateInfo->descriptorPool, i,
                                         pDescriptorSets);
   for (i = 0; i < pAllocateInfo->descriptorSetCount; i++)
      pDescriptorSets[i] = VK_NULL_HANDLE;

   return result;
}

VkResult
panvk_per_arch(FreeDescriptorSets)(VkDevice _device,
                                   VkDescriptorPool descriptorPool,
                                   uint32_t descriptorSetCount,
                                   const VkDescriptorSet *pDescriptorSets)
{
   VK_FROM_HANDLE(panvk_descriptor_pool, pool, descriptorPool);

   /* The call is not valid then: leave the sets to the next reset. */
   if (pool->linear)
      return VK_SUCCESS;

   for (unsigned i = 0; i < descriptorSetCount; i++) {
      VK_FROM_HANDLE(panvk_descriptor_set, set, pDescriptorSets[i]);

      if (set)
         panvk_desc_pool_free_set(pool, set, true);
   }
   return VK_SUCCESS;
}

VkResult
panvk_per_arch(ResetDescriptorPool)(VkDevice _device, VkDescriptorPool _pool,
                                    VkDescriptorPoolResetFlags flags)
{
   VK_FROM_HANDLE(panvk_descriptor_pool, pool, _pool);

   if (pool->linear) {
      panvk_desc_pool_rewind(pool, 0, pool->desc_heap_size / PANVK_DESCRIPTOR_SIZE);
      return VK_SUCCESS;
   }

   /* Only the sets in use: a game that resets a large pool every frame otherwise pays for
    * every slot the pool could hold. The last word of ~free_sets can have bits past
    * max_sets, hence the bound check. */
   const unsigned words = BITSET_WORDS(pool->max_sets);
   for (unsigned w = 0; w < words; w++) {
      BITSET_WORD used = ~pool->free_sets[w];
      while (used) {
         const uint32_t i = w * BITSET_WORDBITS + (ffs(used) - 1);
         used &= used - 1;
         if (i < pool->max_sets)
            panvk_desc_pool_free_set(pool, &pool->sets[i], false);
      }
   }

   if (pool->desc_heap_size) {
      util_vma_heap_finish(&pool->desc_heap);
      util_vma_heap_init(&pool->desc_heap,
                         pool->mem.bo ? pool->mem.dev : (uintptr_t)pool->mem.host,
                         pool->desc_heap_size);
   }
   BITSET_SET_COUNT(pool->free_sets, 0, pool->max_sets);
   pool->first_free_word = 0;
   return VK_SUCCESS;
}

VkResult
panvk_per_arch(descriptor_set_write)(struct panvk_descriptor_set *set,
                                     const VkWriteDescriptorSet *write,
                                     bool write_immutable_samplers)
{
   switch (write->descriptorType) {
   case VK_DESCRIPTOR_TYPE_SAMPLER:
      for (uint32_t j = 0; j < write->descriptorCount; j++) {
         write_sampler_desc(set, write->pImageInfo + j, write->dstBinding,
                            write->dstArrayElement + j,
                            write_immutable_samplers);
      }
      break;

   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
      for (uint32_t j = 0; j < write->descriptorCount; j++) {
         write_image_view_desc(set, write->pImageInfo + j, write->dstBinding,
                               write->dstArrayElement + j,
                               write->descriptorType);
         write_sampler_desc(set, write->pImageInfo + j, write->dstBinding,
                            write->dstArrayElement + j,
                            write_immutable_samplers);
      }
      break;

   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
      for (uint32_t j = 0; j < write->descriptorCount; j++) {
         write_image_view_desc(set, write->pImageInfo + j, write->dstBinding,
                               write->dstArrayElement + j,
                               write->descriptorType);
      }
      break;

   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      for (uint32_t j = 0; j < write->descriptorCount; j++) {
         write_buffer_view_desc(set, write->pTexelBufferView[j],
                                write->dstBinding, write->dstArrayElement + j,
                                write->descriptorType);
      }
      break;

   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
      for (uint32_t j = 0; j < write->descriptorCount; j++) {
         write_buffer_desc(set, write->pBufferInfo + j, write->dstBinding,
                           write->dstArrayElement + j, write->descriptorType);
      }
      break;

   case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK: {
      const VkWriteDescriptorSetInlineUniformBlock *inline_info =
         vk_find_struct_const(write->pNext,
                              WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK);
      write_iub(set, write->dstBinding, write->dstArrayElement,
                write->descriptorCount, inline_info->pData);
      break;
   }

   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      for (uint32_t j = 0; j < write->descriptorCount; j++) {
         write_dynamic_buffer_desc(set, write->pBufferInfo + j,
                                   write->dstBinding,
                                   write->dstArrayElement + j);
      }
      break;

   default:
      UNREACHABLE("Unsupported descriptor type");
   }
   return VK_SUCCESS;
}

static VkResult
panvk_descriptor_set_copy(const VkCopyDescriptorSet *copy)
{
   VK_FROM_HANDLE(panvk_descriptor_set, src_set, copy->srcSet);
   VK_FROM_HANDLE(panvk_descriptor_set, dst_set, copy->dstSet);

   const struct panvk_descriptor_set_binding_layout *dst_binding_layout =
      &dst_set->layout->bindings[copy->dstBinding];
   const struct panvk_descriptor_set_binding_layout *src_binding_layout =
      &src_set->layout->bindings[copy->srcBinding];

   ASSERTED const bool src_mutable =
      src_binding_layout->type == VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
   ASSERTED const bool dst_mutable =
      dst_binding_layout->type == VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
   assert(dst_binding_layout->type == src_binding_layout->type || src_mutable || dst_mutable);

   switch (src_binding_layout->type) {
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
      for (uint32_t i = 0; i < copy->descriptorCount; i++) {
         const void *src = get_desc_slot_ptr(
            src_set, copy->srcBinding, copy->srcArrayElement + i, NO_SUBDESC);
         /* we're not supposed to copy immutable samplers over. with those, we
          * just copy the texture descriptors. no immutable? no ycbcr, no
          * problem! just copy 2 descriptors. */
         uint32_t copy_size = 2 * PANVK_DESCRIPTOR_SIZE;
         if (dst_binding_layout->immutable_samplers) {
            struct panvk_sampler *sampler =
               dst_binding_layout->immutable_samplers[copy->dstArrayElement + i];
            copy_size =
               panvk_image_get_tex_count(PAN_ARCH, sampler->vk.format) *
               PANVK_DESCRIPTOR_SIZE;
         }
         write_desc_data(dst_set, copy->dstBinding, copy->dstArrayElement + i,
                         NO_SUBDESC, 0, src, copy_size);
      }
      break;
   /* these are all single-descriptor descriptors. */
   case VK_DESCRIPTOR_TYPE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
   case VK_DESCRIPTOR_TYPE_MUTABLE_EXT:
      for (uint32_t i = 0; i < copy->descriptorCount; i++) {
         const void *src = get_desc_slot_ptr(
            src_set, copy->srcBinding, copy->srcArrayElement + i, NO_SUBDESC);
         write_desc_data(dst_set, copy->dstBinding, copy->dstArrayElement + i,
                         NO_SUBDESC, 0, src, PANVK_DESCRIPTOR_SIZE);
      }
      break;

   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: {
      uint32_t dst_dyn_buf_idx =
         dst_binding_layout->desc_idx + copy->dstArrayElement;
      uint32_t src_dyn_buf_idx =
         src_binding_layout->desc_idx + copy->srcArrayElement;

      memcpy(
         &dst_set->dyn_bufs[dst_dyn_buf_idx],
         &src_set->dyn_bufs[src_dyn_buf_idx],
         copy->descriptorCount * sizeof(dst_set->dyn_bufs[dst_dyn_buf_idx]));
      break;
   }

   case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK: {
      const void *src =
         get_desc_slot_ptr(src_set, copy->srcBinding, 0, NO_SUBDESC);
      src += PANVK_DESCRIPTOR_SIZE + copy->srcArrayElement;
      write_iub(dst_set, copy->dstBinding, copy->dstArrayElement,
                copy->descriptorCount, src);
      break;
   }

   default:
      UNREACHABLE("Unsupported descriptor type");
   }

   return VK_SUCCESS;
}

void
panvk_per_arch(UpdateDescriptorSets)(
   VkDevice _device, uint32_t descriptorWriteCount,
   const VkWriteDescriptorSet *pDescriptorWrites, uint32_t descriptorCopyCount,
   const VkCopyDescriptorSet *pDescriptorCopies)
{
#if defined(__GNUC__)
   /* The image views and buffers are all over the heap: ask for them together instead of one after
    * the other. */
   for (uint32_t i = 0; i < descriptorWriteCount; i++) {
      const VkWriteDescriptorSet *w = &pDescriptorWrites[i];

      switch (w->descriptorType) {
      case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
      case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
      case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
         for (uint32_t j = 0; j < w->descriptorCount; j++) {
            VK_FROM_HANDLE(panvk_image_view, view, w->pImageInfo[j].imageView);
            if (!view)
               continue;
#if PAN_ARCH >= 9
            if (w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
               __builtin_prefetch(&view->vk.image);
               __builtin_prefetch(&view->descs.storage_tex[0]);
            } else
#endif
               __builtin_prefetch(&view->descs.tex[0]);
#if PAN_ARCH == 15
            __builtin_prefetch(&view->has_g2_plain);
#endif
         }
         break;
      case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
      case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
         for (uint32_t j = 0; j < w->descriptorCount; j++) {
            VK_FROM_HANDLE(panvk_buffer, buffer, w->pBufferInfo[j].buffer);
            if (buffer)
               __builtin_prefetch(&buffer->vk.device_address);
         }
         break;
      default:
         break;
      }
   }
#endif

   for (uint32_t i = 0; i < descriptorWriteCount; i++) {
      VK_FROM_HANDLE(panvk_descriptor_set, set, pDescriptorWrites[i].dstSet);

      panvk_per_arch(descriptor_set_write)(set, &pDescriptorWrites[i], false);
   }

   for (uint32_t i = 0; i < descriptorCopyCount; i++)
      panvk_descriptor_set_copy(&pDescriptorCopies[i]);

   /* Flush at the end so we call into the kernel as few times as possible.
    * Note that redundant flushes do nothing.
    */
   for (uint32_t i = 0; i < descriptorWriteCount; i++) {
      VK_FROM_HANDLE(panvk_descriptor_set, set, pDescriptorWrites[i].dstSet);

      panvk_per_arch(descriptor_set_flush)(set);
   }

   for (uint32_t i = 0; i < descriptorCopyCount; i++) {
      VK_FROM_HANDLE(panvk_descriptor_set, set, pDescriptorCopies[i].dstSet);

      panvk_per_arch(descriptor_set_flush)(set);
   }
}

void
panvk_per_arch(descriptor_set_write_template)(
   struct panvk_descriptor_set *set,
   const struct vk_descriptor_update_template *template, const void *data,
   bool write_immutable_samplers)
{
   for (uint32_t i = 0; i < template->entry_count; i++) {
      const struct vk_descriptor_template_entry *entry = &template->entries[i];

      switch (entry->type) {
      case VK_DESCRIPTOR_TYPE_SAMPLER:
         for (uint32_t j = 0; j < entry->array_count; j++) {
            const VkDescriptorImageInfo *info =
               data + entry->offset + j * entry->stride;

            write_sampler_desc(set, info, entry->binding,
                               entry->array_element + j,
                               write_immutable_samplers);
         }
         break;

      case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
         for (uint32_t j = 0; j < entry->array_count; j++) {
            const VkDescriptorImageInfo *info =
               data + entry->offset + j * entry->stride;
            write_image_view_desc(set, info, entry->binding,
                                  entry->array_element + j, entry->type);
            write_sampler_desc(set, info, entry->binding,
                               entry->array_element + j,
                               write_immutable_samplers);
         }
         break;

      case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
      case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
      case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
         for (uint32_t j = 0; j < entry->array_count; j++) {
            const VkDescriptorImageInfo *info =
               data + entry->offset + j * entry->stride;

            write_image_view_desc(set, info, entry->binding,
                                  entry->array_element + j, entry->type);
         }
         break;

      case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
      case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
         for (uint32_t j = 0; j < entry->array_count; j++) {
            const VkBufferView *bview =
               data + entry->offset + j * entry->stride;

            write_buffer_view_desc(set, *bview, entry->binding,
                                   entry->array_element + j, entry->type);
         }
         break;

      case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
      case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
         for (uint32_t j = 0; j < entry->array_count; j++) {
            const VkDescriptorBufferInfo *info =
               data + entry->offset + j * entry->stride;

            write_buffer_desc(set, info, entry->binding,
                              entry->array_element + j, entry->type);
         }
         break;

      case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
      case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
         for (uint32_t j = 0; j < entry->array_count; j++) {
            const VkDescriptorBufferInfo *info =
               data + entry->offset + j * entry->stride;

            write_dynamic_buffer_desc(set, info, entry->binding,
                                      entry->array_element + j);
         }
         break;

      case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK:
         write_iub(set, entry->binding, entry->array_element,
                   entry->array_count, data + entry->offset);
         break;

      default:
         UNREACHABLE("Unsupported descriptor type");
      }
   }
}

void
panvk_per_arch(UpdateDescriptorSetWithTemplate)(
   VkDevice _device, VkDescriptorSet descriptorSet,
   VkDescriptorUpdateTemplate descriptorUpdateTemplate, const void *pData)
{
   VK_FROM_HANDLE(panvk_descriptor_set, set, descriptorSet);
   VK_FROM_HANDLE(vk_descriptor_update_template, template,
                  descriptorUpdateTemplate);

   panvk_per_arch(descriptor_set_write_template)(set, template, pData, false);
   panvk_per_arch(descriptor_set_flush)(set);
}

void panvk_per_arch(descriptor_set_flush)(struct panvk_descriptor_set *set)
{
   if (set->descs.dirty_max <= set->descs.dirty_min) {
      assert(set->descs.dirty_max == 0);
      assert(set->descs.dirty_min == SIZE_MAX);
      return;
   }

   const struct panvk_descriptor_pool *pool = set->pool;
   if (pool->mem.bo) {
      assert(set->descs.dev >= pool->mem.dev);
      uint64_t set_offset = set->descs.dev - pool->mem.dev;
      assert(set_offset < pool->desc_heap_size);

      assert(set_offset + set->descs.dirty_max <= pool->desc_heap_size);
      size_t offset = set_offset + set->descs.dirty_min;
      size_t range = set->descs.dirty_max - set->descs.dirty_min;

      /* Not panvk_priv_bo_flush(): it would fetch desc_bo, which nothing else here needs. */
      pan_kmod_queue_bo_map_sync(pool->mem.bo, offset,
                                 (char *)pool->mem.host + offset, range,
                                 PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);
   }

   set->descs.dirty_min = SIZE_MAX;
   set->descs.dirty_max = 0;
}
