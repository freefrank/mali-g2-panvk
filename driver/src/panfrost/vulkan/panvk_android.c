/*
 * Copyright 2025 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "panvk_android.h"

#include "panvk_device.h"
#include "panvk_image.h"
#include "panvk_entrypoints.h"
#include "panvk_g2_trace.h"
#include "panvk_physical_device.h"

#include "kmod/kbase_kmod.h"
#include "pan_afbc.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "drm-uapi/drm_fourcc.h"
#include "util/format/u_format.h"
#include "util/log.h"
#include "util/os_time.h"
#include "util/u_drm.h"
#include "util/u_debug.h"
#include "vndk/hardware_buffer.h"
#include "vulkan/vk_android_native_buffer.h"

#include "vk_alloc.h"
#include "vk_android.h"
#include "vk_common_entrypoints.h"
#include "vk_device_memory.h"
#include "vk_drm_syncobj.h"
#include "vk_semaphore.h"
#include "vk_util.h"

bool
panvk_android_is_gralloc_image(const VkImageCreateInfo *pCreateInfo)
{
   vk_foreach_struct_const(sType, ext, pCreateInfo->pNext) {
      switch ((uint32_t)sType) {
      case VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID:
         return true;
      case VK_STRUCTURE_TYPE_IMAGE_SWAPCHAIN_CREATE_INFO_KHR: {
         const VkImageSwapchainCreateInfoKHR *swapchain_info = ext;
         if (swapchain_info->swapchain != VK_NULL_HANDLE)
            return true;
         break;
      }
      case VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO: {
         const VkExternalMemoryImageCreateInfo *external_info = ext;
         if (external_info->handleTypes &
             VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID)
            return true;
         break;
      }
      default:
         break;
      }
   }
   return false;
}

static inline uint32_t
panvk_android_get_fd_mem_type_bits(VkDevice dev_handle, int dma_buf_fd)
{
   VK_FROM_HANDLE(vk_device, dev, dev_handle);

   VkMemoryFdPropertiesKHR fd_props = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,
   };
   VkResult result = dev->dispatch_table.GetMemoryFdPropertiesKHR(
      dev_handle, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dma_buf_fd,
      &fd_props);
   return result == VK_SUCCESS ? fd_props.memoryTypeBits : 0;
}

static VkResult
panvk_android_get_image_mem_reqs(VkDevice dev_handle, VkImage img_handle,
                                 int dma_buf_fd,
                                 VkMemoryRequirements *out_mem_reqs)
{
   VK_FROM_HANDLE(vk_device, dev, dev_handle);
   VkMemoryRequirements mem_reqs;

   dev->dispatch_table.GetImageMemoryRequirements(dev_handle, img_handle,
                                                  &mem_reqs);

   const uint32_t fd_mem_type_bits =
      panvk_android_get_fd_mem_type_bits(dev_handle, dma_buf_fd);

   if (!(mem_reqs.memoryTypeBits & fd_mem_type_bits)) {
      return panvk_errorf(dev_handle, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                          "No compatible mem type: img req (%u), fd req (%u)",
                          mem_reqs.memoryTypeBits, fd_mem_type_bits);
   }

   mem_reqs.memoryTypeBits &= fd_mem_type_bits;
   *out_mem_reqs = mem_reqs;

   return VK_SUCCESS;
}

static VkResult
panvk_android_get_buffer_mem_reqs(VkDevice dev_handle, VkBuffer buf_handle,
                                  int dma_buf_fd,
                                  VkMemoryRequirements *out_mem_reqs)
{
   VK_FROM_HANDLE(vk_device, dev, dev_handle);
   VkMemoryRequirements mem_reqs;

   dev->dispatch_table.GetBufferMemoryRequirements(dev_handle, buf_handle,
                                                   &mem_reqs);

   const uint32_t fd_mem_type_bits =
      panvk_android_get_fd_mem_type_bits(dev_handle, dma_buf_fd);

   if (!(mem_reqs.memoryTypeBits & fd_mem_type_bits)) {
      return panvk_errorf(dev_handle, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                          "No compatible mem type: buf req (%u), fd req (%u)",
                          mem_reqs.memoryTypeBits, fd_mem_type_bits);
   }

   mem_reqs.memoryTypeBits &= fd_mem_type_bits;
   *out_mem_reqs = mem_reqs;

   return VK_SUCCESS;
}

/* PANVK_G2_WSI_AFBC=1 (default 0): do not ask gralloc for linear swapchain buffers on kbase.
 * The buffer is then imported in whatever layout gralloc reports, and refused when that is
 * not one this driver can render to (see panvk_image_get_explicit_mod), when the layout we
 * compute does not fit in the buffer, or when the handle is one u_gralloc can only guess at.
 * Refusing fails swapchain creation: there is no way to get a linear buffer after the fact. */

static VkResult
panvk_android_anb_init(struct panvk_device *dev,
                       const VkImageCreateInfo *create_info,
                       struct panvk_image *img)
{
   VkResult result;

   VkImageDrmFormatModifierExplicitCreateInfoEXT mod_info;
   VkSubresourceLayout layouts[PANVK_MAX_PLANES];
   assert(vk_find_struct_const(create_info->pNext, NATIVE_BUFFER_ANDROID));
   result = vk_android_get_anb_layout(create_info, &mod_info, layouts,
                                      PANVK_MAX_PLANES);
   if (result != VK_SUCCESS)
      return result;

   mod_info.pNext = create_info->pNext;
   const VkExternalMemoryImageCreateInfo external_info = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .pNext = &mod_info,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
   };

   VkImageCreateInfo local_create = *create_info;
   local_create.pNext = &external_info;
   result = panvk_image_init(img, &local_create);
   if (result != VK_SUCCESS || !panvk_g2_wsi_afbc())
      return result;

   /* Say what gralloc gave us, and make sure the layout we derived from it fits. */
   const VkNativeBufferANDROID *anb =
      vk_find_struct_const(create_info->pNext, NATIVE_BUFFER_ANDROID);
   const struct pan_image_layout *layout = &img->planes[0].plane.layout;
   const uint64_t need = layout->slices[0].offset_B + layout->data_size_B;
   /* The buffer's dma-buf is not always the handle's first fd; take the largest. */
   off_t have = -1;
   for (int i = 0; anb->handle && i < anb->handle->numFds; i++) {
      const off_t sz = lseek(anb->handle->data[i], 0, SEEK_END);
      lseek(anb->handle->data[i], 0, SEEK_SET);
      have = MAX2(have, sz);
   }
   mesa_logi("panvk: swapchain buffer %ux%u format %d modifier 0x%" PRIx64
             " row pitch %" PRIu64 " offset %" PRIu64 " layout %" PRIu64
             " bytes, buffer %lld bytes",
             img->vk.extent.width, img->vk.extent.height, img->vk.format,
             img->vk.drm_format_mod, (uint64_t)layouts[0].rowPitch,
             (uint64_t)layouts[0].offset, need, (long long)have);
   if (drm_is_afbc(img->vk.drm_format_mod)) {
      /* The import does not take the header row stride from gralloc's pitch but from the
       * image width. When the two disagree the picture comes out sheared. */
      const enum pipe_format pfmt = img->planes[0].image.props.format;
      const unsigned gralloc_width_px =
         layouts[0].rowPitch / util_format_get_blocksize(pfmt);
      const unsigned gralloc_hdr_stride = pan_afbc_row_stride(
         pfmt, img->vk.drm_format_mod, gralloc_width_px);
      const unsigned our_hdr_stride = layout->slices[0].afbc.header.row_stride_B;
      if (gralloc_hdr_stride != our_hdr_stride)
         mesa_logw("panvk: AFBC header row stride: gralloc's pitch gives %u bytes, the "
                   "import uses %u",
                   gralloc_hdr_stride, our_hdr_stride);
   }

   if (have > 0 && need > (uint64_t)have) {
      mesa_loge("panvk: swapchain buffer is smaller than its layout, refusing it");
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;
   }

   return VK_SUCCESS;
}

VkResult
panvk_android_create_gralloc_image(VkDevice device,
                                   const VkImageCreateInfo *pCreateInfo,
                                   const VkAllocationCallbacks *pAllocator,
                                   VkImage *pImage)
{
   VK_FROM_HANDLE(panvk_device, dev, device);
   VkResult result;

   struct panvk_image *img =
      vk_image_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*img));
   if (!img)
      return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   if (!vk_image_is_android_native_buffer(&img->vk)) {
      result = vk_android_init_deferred_image(&dev->vk, &img->vk, pCreateInfo,
                                              pAllocator);
      if (result != VK_SUCCESS) {
         vk_image_destroy(&dev->vk, pAllocator, &img->vk);
         return panvk_error(device, result);
      }

      *pImage = panvk_image_to_handle(img);
      return VK_SUCCESS;
   }

   VkImageCreateInfo create_info = *pCreateInfo;
   create_info.tiling = img->vk.tiling =
      VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;

   result = panvk_android_anb_init(dev, &create_info, img);
   if (result != VK_SUCCESS) {
      vk_image_destroy(&dev->vk, pAllocator, &img->vk);
      return panvk_error(device, result);
   }

   VkImage img_handle = panvk_image_to_handle(img);
   result = vk_android_import_anb(&dev->vk, &create_info, pAllocator, &img->vk);
   if (result != VK_SUCCESS) {
      dev->vk.dispatch_table.DestroyImage(device, img_handle, pAllocator);
      return panvk_error(device, result);
   }

   *pImage = img_handle;

   return VK_SUCCESS;
}

VkResult
panvk_android_get_wsi_memory(struct panvk_device *dev,
                             const VkBindImageMemoryInfo *bind_info,
                             VkDeviceMemory *out_mem_handle)
{
   VK_FROM_HANDLE(panvk_image, img, bind_info->image);
   VkImageCreateInfo *create_info = img->vk.android_deferred_create_info;
   VkResult result;

   assert(create_info);

   const VkNativeBufferANDROID *anb =
      vk_find_struct_const(bind_info->pNext, NATIVE_BUFFER_ANDROID);

   /* Inject ANB into the deferred pNext chain to leverage the existing common
    * Android helper vk_android_get_anb_layout, which could be refactored to
    * take ANB directly instead.
    */
   VkNativeBufferANDROID local_anb = *anb;
   local_anb.pNext = create_info->pNext;
   create_info->pNext = &local_anb;
   result = panvk_android_anb_init(dev, create_info, img);
   if (result != VK_SUCCESS)
      return result;

   result =
      vk_android_import_anb_memory(&dev->vk, &img->vk, anb, &dev->vk.alloc);
   if (result != VK_SUCCESS)
      return result;

   *out_mem_handle = img->vk.anb_memory;

   return VK_SUCCESS;
}

static VkResult
panvk_android_ahb_image_init(struct AHardwareBuffer *ahb,
                             struct panvk_image *img)
{
   VkResult result;

   assert(img->vk.android_deferred_create_info);

   VkImageDrmFormatModifierExplicitCreateInfoEXT mod_info;
   VkSubresourceLayout layouts[PANVK_MAX_PLANES];
   result =
      vk_android_get_ahb_layout(ahb, &mod_info, layouts, PANVK_MAX_PLANES);
   if (result != VK_SUCCESS)
      return result;
   __vk_append_struct(img->vk.android_deferred_create_info, &mod_info);

   VkExternalMemoryImageCreateInfo external_info = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
   };
   __vk_append_struct(img->vk.android_deferred_create_info, &external_info);

   result = panvk_image_init(img, img->vk.android_deferred_create_info);
   if (result != VK_SUCCESS)
      return result;

   return VK_SUCCESS;
}

static VkResult
panvk_android_import_ahb_memory(VkDevice device,
                                const VkMemoryAllocateInfo *pAllocateInfo,
                                struct AHardwareBuffer *ahb,
                                const VkAllocationCallbacks *pAllocator,
                                VkDeviceMemory *pMemory)
{
   VK_FROM_HANDLE(vk_device, dev, device);
   int dma_buf_fd = vk_android_ahb_dma_buf_fd(ahb);
   VkResult result;

   VkImage img_handle = VK_NULL_HANDLE;
   VkBuffer buf_handle = VK_NULL_HANDLE;
   VkMemoryRequirements mem_reqs;

   /* Fix allocationSize and memoryTypeIndex. */
   const VkMemoryDedicatedAllocateInfo *dedicated_info = vk_find_struct_const(
      pAllocateInfo->pNext, MEMORY_DEDICATED_ALLOCATE_INFO);
   if (dedicated_info && dedicated_info->image != VK_NULL_HANDLE) {
      img_handle = dedicated_info->image;
      VK_FROM_HANDLE(panvk_image, img, img_handle);
      result = panvk_android_ahb_image_init(ahb, img);
      if (result == VK_SUCCESS) {
         result = panvk_android_get_image_mem_reqs(device, img_handle,
                                                   dma_buf_fd, &mem_reqs);
      }
   } else if (dedicated_info && dedicated_info->buffer != VK_NULL_HANDLE) {
      buf_handle = dedicated_info->buffer;
      result = panvk_android_get_buffer_mem_reqs(device, buf_handle, dma_buf_fd,
                                                 &mem_reqs);
      if (result == VK_SUCCESS &&
          pAllocateInfo->allocationSize > mem_reqs.size) {
         /* For AHB VkBuffer import, the allocationSize comes from the raw
          * external AHB props query and it can be larger than the underlying
          * buffer memory requirement. So we must respect the allocationSize
          * for the actual mem import to support mapping the whole AHB size,
          * and the dedicated buffer info has to be stripped to obey the spec.
          */
         mem_reqs.size = pAllocateInfo->allocationSize;
         buf_handle = VK_NULL_HANDLE;
      }
   } else {
      mem_reqs.size = pAllocateInfo->allocationSize;
      mem_reqs.memoryTypeBits =
         panvk_android_get_fd_mem_type_bits(device, dma_buf_fd);
      result = mem_reqs.memoryTypeBits ? VK_SUCCESS
                                       : VK_ERROR_INVALID_EXTERNAL_HANDLE;
   }
   if (result != VK_SUCCESS)
      return result;

   /* Override to a compatible memory type if needed. */
   uint32_t mem_type_index = pAllocateInfo->memoryTypeIndex;
   if (!((1 << mem_type_index) & mem_reqs.memoryTypeBits))
      mem_type_index = ffs(mem_reqs.memoryTypeBits) - 1;

   int dup_fd = os_dupfd_cloexec(dma_buf_fd);
   if (dup_fd < 0) {
      return (errno == EMFILE) ? VK_ERROR_TOO_MANY_OBJECTS
                               : VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   /* Always chain dedicated info for simplicity, since the spec allows both
    * image and buffer to be VK_NULL_HANDLE.
    */
   const VkMemoryDedicatedAllocateInfo local_dedicated_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .image = img_handle,
      .buffer = buf_handle,
   };
   const VkImportMemoryFdInfoKHR fd_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .pNext = &local_dedicated_info,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
      .fd = dup_fd,
   };
   const VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &fd_info,
      .allocationSize = mem_reqs.size,
      .memoryTypeIndex = mem_type_index,
   };
   result = dev->dispatch_table.AllocateMemory(device, &alloc_info, pAllocator,
                                               pMemory);
   if (result != VK_SUCCESS)
      close(dup_fd);

   return result;
}

bool
panvk_android_is_ahb_memory(const VkMemoryAllocateInfo *pAllocateInfo)
{
   vk_foreach_struct_const(sType, ext, pAllocateInfo->pNext) {
      switch (sType) {
      case VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID:
         return true;
      case VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO:
         return ((const VkExportMemoryAllocateInfo *)ext)->handleTypes ==
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
      default:
         break;
      }
   }
   return false;
}

VkResult
panvk_android_allocate_ahb_memory(VkDevice device,
                                  const VkMemoryAllocateInfo *pAllocateInfo,
                                  const VkAllocationCallbacks *pAllocator,
                                  VkDeviceMemory *pMemory)
{
   struct AHardwareBuffer *ahb;
   VkResult result;

   const VkImportAndroidHardwareBufferInfoANDROID *ahb_info =
      vk_find_struct_const(pAllocateInfo->pNext,
                           IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID);
   if (ahb_info) {
      ahb = ahb_info->buffer;
      AHardwareBuffer_acquire(ahb);
   } else {
      ahb = vk_alloc_ahardware_buffer(pAllocateInfo);
      if (!ahb)
         return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   result = panvk_android_import_ahb_memory(device, pAllocateInfo, ahb,
                                            pAllocator, pMemory);
   if (result != VK_SUCCESS) {
      AHardwareBuffer_release(ahb);
      return panvk_error(device, result);
   }

   VK_FROM_HANDLE(vk_device_memory, mem, *pMemory);
   assert(!mem->ahardware_buffer);
   mem->ahardware_buffer = ahb;

   return VK_SUCCESS;
}

/*
 * On ARM's own gralloc (the kbase stack: Exynos Mali phones), a GPU render + composer buffer
 * of screen size comes back AFBC-compressed, in a layout the allocator does not describe
 * anywhere a driver can read it. MALI_GRALLOC_USAGE_NO_AFBC, gralloc's first private usage bit,
 * makes it linear instead -- measured with probe/mali/ahbdump.c, as is CPU read usage, which
 * would cost more. A DRM-backed device has a different allocator and gets the common usage.
 *
 * MediaTek's allocator (Galaxy A31) ignores NO_AFBC: a render + texture buffer, which is what a
 * TextureView consumer asks for, still comes back AFBC. Asking for composer usage as well makes
 * it linear there, and Exynos stays linear with it. The same holds for the AHardwareBuffers we
 * allocate for image memory (android_ahb_image_usage): a GPU-only one comes back AFBC on
 * MediaTek, and importing it again, as Winlator-style wrappers do for swapchain images, failed.
 */
static bool
panvk_android_is_kbase(VkDevice device)
{
   VK_FROM_HANDLE(panvk_device, dev, device);
   struct panvk_physical_device *phys_dev = to_panvk_physical_device(dev->vk.physical);
   return pan_kmod_dev_is_kbase(phys_dev->kmod.dev);
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_GetSwapchainGrallocUsageANDROID(VkDevice device, VkFormat format,
                                      VkImageUsageFlags imageUsage, int *grallocUsage)
{
   VkResult result =
      vk_common_GetSwapchainGrallocUsageANDROID(device, format, imageUsage, grallocUsage);
   if (result == VK_SUCCESS && panvk_android_is_kbase(device) &&
       !panvk_g2_wsi_afbc())
      *grallocUsage |= MALI_GRALLOC_USAGE_NO_AFBC | GRALLOC_USAGE_HW_COMPOSER;
   return result;
}

#if ANDROID_API_LEVEL >= 26
VKAPI_ATTR VkResult VKAPI_CALL
panvk_GetSwapchainGrallocUsage2ANDROID(VkDevice device, VkFormat format,
                                       VkImageUsageFlags imageUsage,
                                       VkSwapchainImageUsageFlagsANDROID swapchainImageUsage,
                                       uint64_t *grallocConsumerUsage,
                                       uint64_t *grallocProducerUsage)
{
   VkResult result = vk_common_GetSwapchainGrallocUsage2ANDROID(
      device, format, imageUsage, swapchainImageUsage, grallocConsumerUsage,
      grallocProducerUsage);
   if (result == VK_SUCCESS && panvk_android_is_kbase(device) &&
       !panvk_g2_wsi_afbc()) {
      *grallocProducerUsage |= MALI_GRALLOC_USAGE_NO_AFBC;
      *grallocConsumerUsage |= GRALLOC_USAGE_HW_COMPOSER;
   }
   return result;
}
#endif

/* Diagnostics only. When the loader hands over a dequeued buffer: was its fence still pending,
 * and how long after our last release did it arrive (the loader's queueBuffer plus dequeueBuffer,
 * which blocks while the compositor holds every other buffer). */
static int64_t g2_release_ns;

static void
g2_acquire_stats(int fence_fd)
{
   static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
   static uint64_t n, pending, gap_ns, max_gap_ns, gaps;
   static int64_t last_report;
   const int64_t now = os_time_get_nano();
   struct pollfd pfd = {.fd = fence_fd, .events = POLLIN};
   const bool is_pending = fence_fd >= 0 && poll(&pfd, 1, 0) == 0;

   pthread_mutex_lock(&lock);
   n++;
   pending += is_pending;
   if (g2_release_ns && now > g2_release_ns) {
      const uint64_t gap = now - g2_release_ns;
      gap_ns += gap;
      max_gap_ns = MAX2(max_gap_ns, gap);
      gaps++;
   }
   if (!last_report)
      last_report = now;
   if (now - last_report >= 5000000000ll) {
      const double secs = (now - last_report) / 1e9;
      panvk_g2_trace("acqstat per_s=%.1f pending_per_s=%.1f release_to_acquire_ms=%.2f max_ms=%.1f",
                     n / secs, pending / secs, gaps ? gap_ns / 1e6 / gaps : 0.0, max_gap_ns / 1e6);
      n = pending = gap_ns = max_gap_ns = gaps = 0;
      last_report = now;
   }
   pthread_mutex_unlock(&lock);
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_AcquireImageANDROID(VkDevice device, VkImage image, int nativeFenceFd,
                          VkSemaphore semaphore, VkFence fence)
{
   if (panvk_g2_diagnostics)
      g2_acquire_stats(nativeFenceFd);

   if (nativeFenceFd >= 0 && panvk_android_is_kbase(device) &&
       semaphore == VK_NULL_HANDLE && fence == VK_NULL_HANDLE) {
      struct pollfd pfd = {.fd = nativeFenceFd, .events = POLLIN};
      int ret;
      do {
         ret = poll(&pfd, 1, 5000);
      } while (ret < 0 && (errno == EINTR || errno == EAGAIN));
      if (ret <= 0)
         mesa_logw("panvk: the acquire fence did not signal (poll %d), drawing anyway", ret);
      close(nativeFenceFd);
      nativeFenceFd = -1;
   }

   return vk_common_AcquireImageANDROID(device, image, nativeFenceFd, semaphore, fence);
}

/* PANVK_G2_ADPF=<fps> (default 0, off): an Android performance hint session (ADPF) for the
 * threads that submit and present. With in-flight 1 the CPU side mostly waits for the GPU, so
 * the governor keeps the cluster these threads run on at its floor, which lengthens the CPU
 * part of every frame. Each present reports the time since the previous one against a target
 * of 1/fps, so a frame slower than the target asks for more CPU. The NDK functions are looked
 * up at run time (API 33; setThreads API 34), and nothing is loaded while the switch is off.
 * PANVK_G2_ADPF_THREADS=<k> (default 0) also puts the k threads of this process that used the
 * most CPU over the last ~4 s into the session, since the threads that run the game itself
 * (rather than the ones calling Vulkan) share the same cluster.
 * The application knows its own threads and frame budget better; this is a measurement aid.
 */
typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;

static struct {
   pthread_mutex_t lock;
   int state; /* 0 not tried, 1 ready, -1 unavailable */
   int64_t target_ns;
   APerformanceHintManager *(*get_manager)(void);
   APerformanceHintSession *(*create_session)(APerformanceHintManager *, const int32_t *,
                                              size_t, int64_t);
   int (*report)(APerformanceHintSession *, int64_t);
   int (*set_threads)(APerformanceHintSession *, const pid_t *, size_t);
   APerformanceHintManager *manager;
   APerformanceHintSession *session;
   int32_t tids[8];
   unsigned tid_count;
   int64_t last_present_ns;
   int64_t last_scan_ns;
   struct {
      int32_t tid;
      uint64_t ticks;
   } prev[1024];
   unsigned prev_count;
} g2_adpf = {.lock = PTHREAD_MUTEX_INITIALIZER};

static int
panvk_g2_adpf_fps(void)
{
   static int fps = -1;
   if (fps < 0)
      fps = MAX2(debug_get_num_option("PANVK_G2_ADPF", 0), 0);
   return fps;
}

static bool
g2_adpf_init_locked(void)
{
   if (g2_adpf.state)
      return g2_adpf.state > 0;
   g2_adpf.state = -1;
   void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
   if (!lib) {
      mesa_logw("panvk: ADPF: %s", dlerror());
      return false;
   }
   g2_adpf.get_manager = dlsym(lib, "APerformanceHint_getManager");
   g2_adpf.create_session = dlsym(lib, "APerformanceHint_createSession");
   g2_adpf.report = dlsym(lib, "APerformanceHint_reportActualWorkDuration");
   g2_adpf.set_threads = dlsym(lib, "APerformanceHint_setThreads");
   if (!g2_adpf.get_manager || !g2_adpf.create_session || !g2_adpf.report) {
      mesa_logw("panvk: ADPF: APerformanceHint functions missing");
      return false;
   }
   g2_adpf.manager = g2_adpf.get_manager();
   if (!g2_adpf.manager) {
      mesa_logw("panvk: ADPF: no hint manager");
      return false;
   }
   g2_adpf.target_ns = 1000000000ll / panvk_g2_adpf_fps();
   g2_adpf.state = 1;
   return true;
}

void
panvk_g2_adpf_note_thread(void)
{
   static __thread bool noted;
   if (noted || !panvk_g2_adpf_fps())
      return;
   noted = true;

   pthread_mutex_lock(&g2_adpf.lock);
   if (g2_adpf_init_locked() && g2_adpf.tid_count < ARRAY_SIZE(g2_adpf.tids)) {
      g2_adpf.tids[g2_adpf.tid_count++] = gettid();
      int ret = -1;
      if (g2_adpf.session && g2_adpf.set_threads)
         ret = g2_adpf.set_threads(g2_adpf.session, g2_adpf.tids, g2_adpf.tid_count);
      if (ret && !g2_adpf.session) {
         g2_adpf.session = g2_adpf.create_session(g2_adpf.manager, g2_adpf.tids,
                                                  g2_adpf.tid_count, g2_adpf.target_ns);
         ret = g2_adpf.session ? 0 : -1;
      }
      mesa_logi("panvk: ADPF: thread %d added (%u threads, target %" PRId64 " ns): %s",
                gettid(), g2_adpf.tid_count, g2_adpf.target_ns, ret ? "failed" : "ok");
   }
   pthread_mutex_unlock(&g2_adpf.lock);
}

/* The CPU ticks (utime + stime) of each thread of this process. */
static unsigned
g2_adpf_read_threads(int32_t *tids, uint64_t *ticks, unsigned max)
{
   DIR *dir = opendir("/proc/self/task");
   if (!dir)
      return 0;
   unsigned n = 0;
   struct dirent *e;
   while (n < max && (e = readdir(dir))) {
      if (e->d_name[0] < '0' || e->d_name[0] > '9')
         continue;
      char path[64], buf[512];
      snprintf(path, sizeof(path), "/proc/self/task/%s/stat", e->d_name);
      FILE *f = fopen(path, "re");
      if (!f)
         continue;
      size_t len = fread(buf, 1, sizeof(buf) - 1, f);
      fclose(f);
      buf[len] = 0;
      /* Fields after the ")" that ends the name: state is 3, utime 14, stime 15. */
      const char *q = strrchr(buf, ')');
      unsigned long long ut, st;
      if (!q || sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu",
                       &ut, &st) != 2)
         continue;
      tids[n] = atoi(e->d_name);
      ticks[n] = ut + st;
      n++;
   }
   closedir(dir);
   return n;
}

/* Every ~4 s: the session's threads become the noted ones plus the k busiest of the process. */
static void
g2_adpf_rescan_locked(int64_t now)
{
   const int k = MIN2(debug_get_num_option("PANVK_G2_ADPF_THREADS", 0), 6);
   if (k <= 0 || !g2_adpf.set_threads || now - g2_adpf.last_scan_ns < 4000000000ll)
      return;
   g2_adpf.last_scan_ns = now;

   static int32_t tids[ARRAY_SIZE(g2_adpf.prev)];
   static uint64_t ticks[ARRAY_SIZE(g2_adpf.prev)], delta[ARRAY_SIZE(g2_adpf.prev)];
   const unsigned n = g2_adpf_read_threads(tids, ticks, ARRAY_SIZE(tids));
   for (unsigned i = 0; i < n; i++) {
      delta[i] = 0;
      for (unsigned j = 0; j < g2_adpf.prev_count; j++) {
         if (g2_adpf.prev[j].tid == tids[i]) {
            delta[i] = ticks[i] - g2_adpf.prev[j].ticks;
            break;
         }
      }
   }
   const bool have_prev = g2_adpf.prev_count > 0;
   g2_adpf.prev_count = n;
   for (unsigned i = 0; i < n; i++) {
      g2_adpf.prev[i].tid = tids[i];
      g2_adpf.prev[i].ticks = ticks[i];
   }
   if (!have_prev)
      return;

   /* Noted threads that have exited are left out: setThreads fails as a whole otherwise. */
   pid_t set[ARRAY_SIZE(g2_adpf.tids) + 6];
   unsigned count = 0;
   for (unsigned i = 0; i < g2_adpf.tid_count; i++) {
      for (unsigned j = 0; j < n; j++) {
         if (tids[j] == g2_adpf.tids[i]) {
            set[count++] = g2_adpf.tids[i];
            break;
         }
      }
   }
   for (int pick = 0; pick < k; pick++) {
      int best = -1;
      for (unsigned i = 0; i < n; i++) {
         if (delta[i] > 0 && (best < 0 || delta[i] > delta[best]))
            best = i;
      }
      if (best < 0)
         break;
      bool dup = false;
      for (unsigned i = 0; i < count; i++)
         dup |= set[i] == tids[best];
      if (!dup)
         set[count++] = tids[best];
      delta[best] = 0;
   }
   if (!count)
      return;
   const int ret = g2_adpf.set_threads(g2_adpf.session, set, count);
   static unsigned logged;
   if (logged++ < 4)
      mesa_logi("panvk: ADPF: %u threads in the session: %s", count, ret ? "failed" : "ok");
}

static void
panvk_g2_adpf_frame(void)
{
   if (!panvk_g2_adpf_fps())
      return;
   panvk_g2_adpf_note_thread();

   const int64_t now = os_time_get_nano();
   pthread_mutex_lock(&g2_adpf.lock);
   const int64_t dt = now - g2_adpf.last_present_ns;
   if (g2_adpf.session && g2_adpf.last_present_ns && dt > 0 && dt < 1000000000ll)
      g2_adpf.report(g2_adpf.session, dt);
   if (g2_adpf.session)
      g2_adpf_rescan_locked(now);
   g2_adpf.last_present_ns = now;
   pthread_mutex_unlock(&g2_adpf.lock);
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_QueueSignalReleaseImageANDROID(VkQueue queue, uint32_t waitSemaphoreCount,
                                     const VkSemaphore *pWaitSemaphores, VkImage image,
                                     int *pNativeFenceFd)
{
   panvk_g2_adpf_frame();

   /* The frame's own fence for the system frame governor, taken before the common code
    * consumes the semaphores. It signals with the same GPU work as the one it replaces. */
   int frame_fd = -1;
   if (waitSemaphoreCount && waitSemaphoreCount <= 8) {
      uint32_t handles[8];
      unsigned nr_handles = 0;
      for (uint32_t i = 0; i < waitSemaphoreCount; i++) {
         VK_FROM_HANDLE(vk_semaphore, sem, pWaitSemaphores[i]);
         struct vk_drm_syncobj *so = vk_sync_as_drm_syncobj(vk_semaphore_get_active_sync(sem));
         if (!so)
            break;
         handles[nr_handles++] = so->syncobj;
      }
      /* Every wait must be one the fence can stand for, or the frame keeps its own. */
      if (nr_handles == waitSemaphoreCount)
         frame_fd = pan_kmod_kbase_sync_frame_fence_fd(handles, nr_handles);
   }

   const VkResult result = vk_common_QueueSignalReleaseImageANDROID(
      queue, waitSemaphoreCount, pWaitSemaphores, image, pNativeFenceFd);
   if (frame_fd >= 0) {
      if (result == VK_SUCCESS) {
         if (*pNativeFenceFd >= 0)
            close(*pNativeFenceFd);
         *pNativeFenceFd = frame_fd;
      } else {
         close(frame_fd);
      }
   }
   if (panvk_g2_diagnostics)
      g2_release_ns = os_time_get_nano();
   return result;
}
