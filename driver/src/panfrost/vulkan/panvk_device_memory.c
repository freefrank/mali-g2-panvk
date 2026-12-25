/*
 * Copyright © 2021 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "genxml/decode.h"

#include "vulkan/util/vk_util.h"

#include "panvk_android.h"
#include "panvk_device.h"
#include "panvk_device_memory.h"
#include "panvk_entrypoints.h"
#include "panvk_g2_trace.h"

#include "pan_props.h"
#include "kmod/kbase_kmod.h"

#include "util/cache_ops.h"
#include "util/u_atomic.h"
#include "util/u_debug.h"
#include "util/log.h"
#include <inttypes.h>
#include <unistd.h>
#include "vk_debug_utils.h"
#include "vk_log.h"

#if DETECT_OS_LINUX && !DETECT_OS_ANDROID
#include "drm-uapi/drm_fourcc.h"
#include "panvk_image.h"
#include "vulkan/util/vk_internal_exts.h"

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>

DEBUG_GET_ONCE_BOOL_OPTION(g2_display_buffers, "PANVK_G2_DISPLAY_BUFFERS", false)

static int
display_buffer_request(int socket_fd, const struct panvk_image *image,
                       uint64_t size)
{
   const uint32_t magic = 0x42444444;
   const struct {
      uint32_t magic, version, op, width, height, format, stride, offset;
      uint64_t size, id, modifier;
   } req = {
      .magic = magic, .version = 1, .op = 1,
      .width = image->vk.extent.width, .height = image->vk.extent.height,
      .format = DRM_FORMAT_ABGR8888,
      .stride = image->planes[0].plane.layout.slices[0].tiled_or_linear.row_stride_B,
      .size = size, .modifier = DRM_FORMAT_MOD_LINEAR,
   };
   if (send(socket_fd, &req, sizeof(req), MSG_NOSIGNAL) != sizeof(req))
      return -1;

   struct pollfd pfd = {.fd = socket_fd, .events = POLLIN};
   if (poll(&pfd, 1, 250) != 1 || !(pfd.revents & POLLIN))
      return -1;

   struct {
      uint32_t magic, status;
      uint64_t id, size;
   } reply;
   union {
      struct cmsghdr align;
      char data[CMSG_SPACE(sizeof(int))];
   } control;
   struct iovec io = {.iov_base = &reply, .iov_len = sizeof(reply)};
   struct msghdr msg = {
      .msg_iov = &io, .msg_iovlen = 1,
      .msg_control = control.data, .msg_controllen = sizeof(control.data),
   };
   ssize_t n = recvmsg(socket_fd, &msg, MSG_CMSG_CLOEXEC);
   if (n < 0)
      return -1;

   int fd = -1;
   bool extra = false;
   for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
      if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
         continue;
      size_t len = c->cmsg_len - CMSG_LEN(0);
      for (size_t i = 0; i + sizeof(int) <= len; i += sizeof(int)) {
         if (fd >= 0) {
            close(fd);
            extra = true;
         }
         memcpy(&fd, CMSG_DATA(c) + i, sizeof(fd));
      }
   }

   if (fd < 0)
      return -1;
   if (extra || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
       n != sizeof(reply) || reply.magic != magic || reply.status ||
       !reply.id || reply.size < size || reply.size > INT64_MAX ||
       lseek(fd, 0, SEEK_END) != (off_t)reply.size) {
      close(fd);
      return -1;
   }

   return fd;
}

static struct pan_kmod_bo *
try_display_buffer(struct panvk_device *device, struct panvk_device_memory *mem,
                   const VkMemoryAllocateInfo *info)
{
   if (!debug_get_option_g2_display_buffers() ||
       !pan_kmod_dev_is_kbase(device->kmod.dev) ||
       pan_arch(device->kmod.dev->props.gpu_id) != 15 ||
       mem->vk.export_handle_types != VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT ||
       (mem->vk.alloc_flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT))
      return NULL;

   const VkMemoryDedicatedAllocateInfo *ded =
      vk_find_struct_const(info->pNext, MEMORY_DEDICATED_ALLOCATE_INFO);
   if (!ded || !ded->image)
      return NULL;
   const struct panvk_image *image = panvk_image_from_handle(ded->image);
   const struct vk_image *vk = &image->vk;
   if ((vk->format != VK_FORMAT_R8G8B8A8_UNORM &&
        vk->format != VK_FORMAT_R8G8B8A8_SRGB) ||
       vk->image_type != VK_IMAGE_TYPE_2D || vk->mip_levels != 1 ||
       vk->array_layers != 1 || vk->samples != VK_SAMPLE_COUNT_1_BIT ||
       vk->drm_format_mod != DRM_FORMAT_MOD_LINEAR || image->plane_count != 1 ||
       image->planes[0].plane.layout.slices[0].offset_B)
      return NULL;

   const struct wsi_memory_allocate_info *wsi =
      vk_find_struct_const(info->pNext, WSI_MEMORY_ALLOCATE_INFO_MESA);
   if (wsi && wsi->implicit_sync)
      return NULL;
   if (!(vk->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                      VK_IMAGE_USAGE_STORAGE_BIT)) &&
       !(wsi && (vk->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)))
      return NULL;

   const char *dir = getenv("XDG_RUNTIME_DIR");
   struct sockaddr_un addr = {.sun_family = AF_UNIX};
   if (!dir || !*dir)
      return NULL;
   int len = snprintf(addr.sun_path, sizeof(addr.sun_path),
                      "%s/droiddeck-display-buffers", dir);
   if (len < 0 || (size_t)len >= sizeof(addr.sun_path))
      return NULL;

   int sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
   if (sock < 0)
      return NULL;
   struct ucred peer;
   socklen_t peer_size = sizeof(peer);
   if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
       getsockopt(sock, SOL_SOCKET, SO_PEERCRED, &peer, &peer_size) == 0 &&
       peer.uid == geteuid() && peer.pid != getpid()) {
      int fd = display_buffer_request(sock, image, info->allocationSize);
      if (fd >= 0) {
         struct pan_kmod_bo *bo = pan_kmod_bo_import(device->kmod.dev, fd);
         close(fd);
         if (bo) {
            mem->display_socket_plus_one = (unsigned)sock + 1;
            if (panvk_g2_diagnostics)
               panvk_g2_trace("display buffer wsi=%u width=%u height=%u fmt=%u",
                              wsi != NULL, vk->extent.width, vk->extent.height,
                              vk->format);
            return bo;
         }
      }
   }
   close(sock);
   return NULL;
}
#endif

static void
release_display_buffer(struct panvk_device_memory *mem)
{
#if DETECT_OS_LINUX && !DETECT_OS_ANDROID
   if (mem->display_socket_plus_one)
      close(mem->display_socket_plus_one - 1);
#endif
}

static void
panvk_memory_emit_report(struct panvk_device *device,
                         const struct panvk_device_memory *mem,
                         const VkMemoryAllocateInfo *alloc_info,
                         VkResult result)
{
   struct panvk_physical_device *pdev =
      to_panvk_physical_device(device->vk.physical);

   const bool is_alloc = alloc_info != NULL;

   if (result != VK_SUCCESS) {
      const uint32_t heap_index =
         pdev->memory.types[alloc_info->memoryTypeIndex].heapIndex;
      vk_device_memory_report_emit(&device->vk, result, is_alloc,
                                   /* is_import */ false,
                                   /* mem_obj_id */ 0,
                                   alloc_info->allocationSize,
                                   VK_OBJECT_TYPE_DEVICE_MEMORY,
                                   /* obj_handle */ 0, heap_index);
      return;
   }

   const uint32_t heap_index =
      pdev->memory.types[mem->vk.memory_type_index].heapIndex;
   vk_device_memory_report_emit(
      &device->vk, result, is_alloc, mem->vk.import_handle_type != 0,
      mem->bo->handle, mem->bo->size, VK_OBJECT_TYPE_DEVICE_MEMORY,
      (uintptr_t)(mem), heap_index);
}

/* PANVK_G2_IMPORT_CLEAN (default 3): write the CPU cache back for uniform buffers read in place in imported host memory,
 * bit 0 the dynamic ones when a descriptor set is bound, bit 1 the others when the descriptor is written. Imported memory
 * is not coherent and the GPU does not look into the CPU's caches: cleaning is the application's job. TOTKDroid does it
 * for what it knows the GPU reads, but not for a uniform buffer it binds in the guest heap because a buffer copy into it
 * is still pending. The rows its CPU wrote then reached the GPU whenever the cache happened to be written back, up to
 * three frames late: the characters were lit with the previous shot's light for a frame after a cut. */
DEBUG_GET_ONCE_NUM_OPTION(g2_import_clean, "PANVK_G2_IMPORT_CLEAN", 3)

static void
import_map_add(struct panvk_device *device, const struct panvk_device_memory *mem)
{
   for (unsigned i = 0; i < ARRAY_SIZE(device->g2_import_map); i++) {
      if (p_atomic_cmpxchg(&device->g2_import_map[i].used, 0, 1))
         continue;

      device->g2_import_map[i].host = mem->vk.host_ptr;
      device->g2_import_map[i].dev = mem->addr.dev;
      p_atomic_set(&device->g2_import_map[i].size, pan_kmod_bo_size(mem->bo));
      return;
   }
}

static void
import_map_remove(struct panvk_device *device, const struct panvk_device_memory *mem)
{
   for (unsigned i = 0; i < ARRAY_SIZE(device->g2_import_map); i++) {
      if (!p_atomic_read(&device->g2_import_map[i].size) ||
          device->g2_import_map[i].dev != mem->addr.dev)
         continue;

      p_atomic_set(&device->g2_import_map[i].size, 0);
      p_atomic_set(&device->g2_import_map[i].used, 0);
      return;
   }
}

bool
panvk_g2_import_clean(struct panvk_device *device, uint64_t addr, uint64_t size, unsigned how)
{
   if (!size || !(debug_get_option_g2_import_clean() & how) || !util_has_cache_ops())
      return false;

   for (unsigned i = 0; i < ARRAY_SIZE(device->g2_import_map); i++) {
      uint64_t map_size = p_atomic_read(&device->g2_import_map[i].size);
      uint64_t offset = addr - device->g2_import_map[i].dev;

      if (!map_size || addr < device->g2_import_map[i].dev || offset >= map_size)
         continue;

      static uint32_t logged[2];
      if (!p_atomic_xchg(&logged[how == PANVK_G2_IMPORT_CLEAN_STATIC], 1))
         mesa_logi("panvk g2: %s uniform buffers in imported memory are cleaned for the GPU (first %" PRIu64 " bytes)",
                   how == PANVK_G2_IMPORT_CLEAN_DYNAMIC ? "dynamic" : "static", size);

      util_flush_range(device->g2_import_map[i].host + offset, MIN2(size, map_size - offset));
      return true;
   }

   return false;
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_AllocateMemory(VkDevice _device,
                     const VkMemoryAllocateInfo *pAllocateInfo,
                     const VkAllocationCallbacks *pAllocator,
                     VkDeviceMemory *pMem)
{
   if (panvk_android_is_ahb_memory(pAllocateInfo)) {
      return panvk_android_allocate_ahb_memory(_device, pAllocateInfo,
                                               pAllocator, pMem);
   }

   VK_FROM_HANDLE(panvk_device, device, _device);
   struct panvk_physical_device *physical_device =
      to_panvk_physical_device(device->vk.physical);
   struct panvk_device_memory *mem;
   bool can_be_exported = false;
   VkResult result;

   assert(pAllocateInfo->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);

   const VkMemoryType *type =
      &physical_device->memory.types[pAllocateInfo->memoryTypeIndex];

   const VkExportMemoryAllocateInfo *export_info =
      vk_find_struct_const(pAllocateInfo->pNext, EXPORT_MEMORY_ALLOCATE_INFO);

   if (export_info) {
      if (export_info->handleTypes &
          ~(VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT |
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT))
         return panvk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);
      else if (export_info->handleTypes)
         can_be_exported = true;
   }

   mem = vk_device_memory_create(&device->vk, pAllocateInfo, pAllocator,
                                 sizeof(*mem));
   if (mem == NULL)
      return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   const VkImportMemoryFdInfoKHR *fd_info =
      vk_find_struct_const(pAllocateInfo->pNext, IMPORT_MEMORY_FD_INFO_KHR);

   if (fd_info && !fd_info->handleType)
      fd_info = NULL;

   if (fd_info) {
      assert(
         fd_info->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT ||
         fd_info->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);

      mem->bo = pan_kmod_bo_import(device->kmod.dev, fd_info->fd);
      if (!mem->bo) {
         result = panvk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);
         goto err_destroy_mem;
      }
   } else if (mem->vk.host_ptr) {
      mem->bo = pan_kmod_bo_import_host_ptr(device->kmod.dev, mem->vk.host_ptr,
                                            pAllocateInfo->allocationSize);
      if (!mem->bo) {
         result = panvk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);
         goto err_destroy_mem;
      }

      p_atomic_inc(&device->g2_host_imports);
      mesa_logi("panvk g2: host memory %p, %" PRIu64 " MiB imported", mem->vk.host_ptr,
                (uint64_t)pAllocateInfo->allocationSize >> 20);
   } else {
      uint32_t bo_flags = 0;

      /* We don't do cached on exported buffers to keep the pre-WB_MMAP
       * behavior.
       */
      if (!can_be_exported &&
          (type->propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
         bo_flags |= PAN_KMOD_BO_FLAG_WB_MMAP;

      bo_flags = panvk_device_adjust_bo_flags(device, bo_flags);
#if DETECT_OS_LINUX && !DETECT_OS_ANDROID
      if (can_be_exported &&
          !(type->propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT))
         mem->bo = try_display_buffer(device, mem, pAllocateInfo);
      if (!mem->bo)
#endif
         mem->bo = pan_kmod_bo_alloc(device->kmod.dev,
                                     can_be_exported ? NULL : device->kmod.vm,
                                     pAllocateInfo->allocationSize, bo_flags);
      if (!mem->bo) {
         result = panvk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);
         goto err_destroy_mem;
      }
   }

   /* Always GPU-map at creation time. */
   struct pan_kmod_vm_op op = {
      .type = PAN_KMOD_VM_OP_TYPE_MAP,
      .va = {
         .start = PAN_KMOD_VM_MAP_AUTO_VA,
         .size = pan_kmod_bo_size(mem->bo),
      },
      .map = {
         .bo = mem->bo,
         .bo_offset = 0,
      },
   };

   if (!(device->kmod.vm->flags & PAN_KMOD_VM_FLAG_AUTO_VA)) {
      uint64_t alignment =
         pan_choose_gpu_va_alignment(device->kmod.vm, op.va.size);
      unsigned arch = pan_arch(device->kmod.dev->props.gpu_id);
      /* For sizes larger than or equal to 64k, align the VA on 64k to meet the
       * requirement for interleaved_64k images (added in v10). */
      if (arch >= 10 && op.va.size >= 64 * 1024)
         alignment = MAX2(alignment, 64 * 1024);

      if (unlikely(mem->vk.alloc_flags &
                   VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT)) {
         const VkMemoryOpaqueCaptureAddressAllocateInfo *capture_alloc_info =
            vk_find_struct_const(pAllocateInfo->pNext,
                                 MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO);
         if (capture_alloc_info == NULL ||
             capture_alloc_info->opaqueCaptureAddress == 0) {
            op.va.start = panvk_as_alloc(device, PANVK_FIXED_VA_HEAP,
                                         op.va.size, alignment);
         } else {
            op.va.start = panvk_as_alloc_fixed_address(
               device, capture_alloc_info->opaqueCaptureAddress, op.va.size);
         }
      } else {
         op.va.start = panvk_as_alloc(device, PANVK_NO_EXEC_VA_HEAP, op.va.size,
                                      alignment);
      }

      if (!op.va.start) {
         result = panvk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);
         goto err_put_bo;
      }
   }

   int ret =
      pan_kmod_vm_bind(device->kmod.vm, PAN_KMOD_VM_OP_MODE_IMMEDIATE, &op, 1);
   if (ret) {
      result = panvk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      goto err_return_va;
   }

   mem->addr.dev = op.va.start;

   panvk_address_binding_report(device, &mem->vk.base, mem->addr.dev,
                                pan_kmod_bo_size(mem->bo),
                                VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT);

   if (mem->vk.host_ptr)
      import_map_add(device, mem);

   if (fd_info) {
      /* From the Vulkan spec:
       *
       *    "Importing memory from a file descriptor transfers ownership of
       *    the file descriptor from the application to the Vulkan
       *    implementation. The application must not perform any operations on
       *    the file descriptor after a successful import."
       *
       * If the import fails, we leave the file descriptor open.
       */
      close(fd_info->fd);
   }

   if (device->debug.decode_ctx) {
      if (!mem->vk.host_ptr && (PANVK_DEBUG(DUMP) || PANVK_DEBUG(TRACE))) {
         void *cpu =
            pan_kmod_bo_mmap(mem->bo, PROT_READ | PROT_WRITE, MAP_SHARED, NULL);
         if (cpu != MAP_FAILED)
            mem->debug.host_mapping = cpu;
         else
            vk_logw(VK_LOG_OBJS(_device),
                    "failed to map VkMemory for dump or trace.\n");
      }

      pandecode_inject_mmap(device->debug.decode_ctx, mem->addr.dev,
                            mem->vk.host_ptr ?: mem->debug.host_mapping,
                            pan_kmod_bo_size(mem->bo), NULL);
   }

   panvk_memory_emit_report(device, mem, pAllocateInfo, VK_SUCCESS);

   p_atomic_add(&physical_device->memory.heap_used,
                (uint64_t)pan_kmod_bo_size(mem->bo));

   if (pan_kmod_bo_size(mem->bo) >= (1 << 20) && panvk_g2_log_alloc())
      mesa_logi("panvk-alloc: mem +%" PRIu64 " type %u%s, app total %" PRIu64
                " MiB, priv total %" PRIu64 " MiB",
                (uint64_t)pan_kmod_bo_size(mem->bo),
                pAllocateInfo->memoryTypeIndex, fd_info ? " import" : "",
                p_atomic_read(&physical_device->memory.heap_used) >> 20,
                p_atomic_read(&panvk_g2_priv_bytes) >> 20);

   *pMem = panvk_device_memory_to_handle(mem);

   /* Diagnostics: which memory types the application maps and reads back (2.69 §90). */
   if (panvk_g2_diagnostics)
      panvk_g2_trace("recstat memalloc type=%u size=%" PRIu64 " export=%d import=%d",
                     pAllocateInfo->memoryTypeIndex, (uint64_t)pAllocateInfo->allocationSize,
                     can_be_exported, fd_info != NULL);

   return VK_SUCCESS;

err_return_va:
   if (!(device->kmod.vm->flags & PAN_KMOD_VM_FLAG_AUTO_VA)) {
      panvk_as_free(device, op.va.start, op.va.size);
   }

err_put_bo:
   if (mem->vk.host_ptr)
      p_atomic_dec(&device->g2_host_imports);
   pan_kmod_bo_put(mem->bo);

err_destroy_mem:
   release_display_buffer(mem);
   vk_device_memory_destroy(&device->vk, pAllocator, &mem->vk);
   panvk_memory_emit_report(device, /* mem */ NULL, pAllocateInfo, result);

   return result;
}

VKAPI_ATTR void VKAPI_CALL
panvk_FreeMemory(VkDevice _device, VkDeviceMemory _mem,
                 const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   VK_FROM_HANDLE(panvk_device_memory, mem, _mem);

   if (mem == NULL)
      return;

   /* No refresh of a linear BC image may reach this memory any more (panvk_bc_emu.h). */
   panvk_bc_emu_untrack_memory(device, mem);

   struct panvk_physical_device *physical_device =
      to_panvk_physical_device(device->vk.physical);

   p_atomic_add(&physical_device->memory.heap_used,
                -((int64_t)pan_kmod_bo_size(mem->bo)));

   if (pan_kmod_bo_size(mem->bo) >= (1 << 20) && panvk_g2_log_alloc())
      mesa_logi("panvk-alloc: mem -%" PRIu64 ", app total %" PRIu64 " MiB",
                (uint64_t)pan_kmod_bo_size(mem->bo),
                p_atomic_read(&physical_device->memory.heap_used) >> 20);

   if (device->debug.decode_ctx) {
      pandecode_inject_free(device->debug.decode_ctx, mem->addr.dev,
                            pan_kmod_bo_size(mem->bo));

      if (mem->debug.host_mapping)
         os_munmap(mem->debug.host_mapping, pan_kmod_bo_size(mem->bo));
   }

   if (mem->vk.host_ptr) {
      import_map_remove(device, mem);
      p_atomic_dec(&device->g2_host_imports);
   } else if (mem->addr.host) {
      ASSERTED int ret = os_munmap(mem->addr.host, pan_kmod_bo_size(mem->bo));
      assert(!ret);
   }

   panvk_address_binding_report(device, &mem->vk.base, mem->addr.dev,
                                pan_kmod_bo_size(mem->bo),
                                VK_DEVICE_ADDRESS_BINDING_TYPE_UNBIND_EXT);

   struct pan_kmod_vm_op op = {
      .type = PAN_KMOD_VM_OP_TYPE_UNMAP,
      .va = {
         .start = mem->addr.dev,
         .size = pan_kmod_bo_size(mem->bo),
      },
   };

   ASSERTED int ret =
      pan_kmod_vm_bind(device->kmod.vm, PAN_KMOD_VM_OP_MODE_IMMEDIATE, &op, 1);
   assert(!ret);

   if (!(device->kmod.vm->flags & PAN_KMOD_VM_FLAG_AUTO_VA))
      panvk_as_free(device, op.va.start, op.va.size);

   panvk_memory_emit_report(device, mem, /* alloc_info */ NULL, VK_SUCCESS);

   pan_kmod_bo_put(mem->bo);
   release_display_buffer(mem);
   vk_device_memory_destroy(&device->vk, pAllocator, &mem->vk);
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_MapMemory2KHR(VkDevice _device, const VkMemoryMapInfoKHR *pMemoryMapInfo,
                    void **ppData)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   VK_FROM_HANDLE(panvk_device_memory, mem, pMemoryMapInfo->memory);

   if (mem == NULL) {
      *ppData = NULL;
      return VK_SUCCESS;
   }

   const VkDeviceSize offset = pMemoryMapInfo->offset;
   const VkDeviceSize size = vk_device_memory_range(
      &mem->vk, pMemoryMapInfo->offset, pMemoryMapInfo->size);

   /* From the Vulkan spec version 1.0.32 docs for MapMemory:
    *
    *  * If size is not equal to VK_WHOLE_SIZE, size must be greater than 0
    *    assert(size != 0);
    *  * If size is not equal to VK_WHOLE_SIZE, size must be less than or
    *    equal to the size of the memory minus offset
    */
   assert(size > 0);
   assert(offset + size <= mem->bo->size);

   if (size != (size_t)size) {
      return panvk_errorf(device, VK_ERROR_MEMORY_MAP_FAILED,
                          "requested size 0x%" PRIx64
                          " does not fit in %u bits",
                          size, (unsigned)(sizeof(size_t) * 8));
   }

   /* From the Vulkan 1.2.194 spec:
    *
    *    "memory must not be currently host mapped"
    */
   if (mem->addr.host)
      return panvk_errorf(device, VK_ERROR_MEMORY_MAP_FAILED,
                          "Memory object already mapped.");

   /* Imported host memory is mapped where the application has it. */
   if (mem->vk.host_ptr) {
      mem->addr.host = mem->vk.host_ptr;
      *ppData = (char *)mem->addr.host + offset;
      return VK_SUCCESS;
   }

   void *host_addr = NULL;
   int map_flags = MAP_SHARED;

   if (pMemoryMapInfo->flags & VK_MEMORY_MAP_PLACED_BIT_EXT) {
      const VkMemoryMapPlacedInfoEXT *placed_info = vk_find_struct_const(
         pMemoryMapInfo->pNext, MEMORY_MAP_PLACED_INFO_EXT);
      assert(placed_info != NULL);
      assert(offset == 0 && size == mem->bo->size);
      host_addr = placed_info->pPlacedAddress;
      map_flags |= MAP_FIXED;
   }

   void *addr =
      pan_kmod_bo_mmap(mem->bo, PROT_READ | PROT_WRITE, map_flags, host_addr);
   if (addr == MAP_FAILED)
      return panvk_errorf(device, VK_ERROR_MEMORY_MAP_FAILED,
                          "Memory object couldn't be mapped.");

   assert(!host_addr || addr == host_addr);
   mem->addr.host = addr;
   *ppData = (char *)addr + offset;

   if (panvk_g2_diagnostics)
      panvk_g2_trace("recstat memmap type=%u bo=%" PRIu64 " off=%" PRIu64 " len=%" PRIu64,
                     mem->vk.memory_type_index, (uint64_t)mem->bo->size, (uint64_t)offset,
                     (uint64_t)size);

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_UnmapMemory2KHR(VkDevice _device,
                      const VkMemoryUnmapInfoKHR *pMemoryUnmapInfo)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   VK_FROM_HANDLE(panvk_device_memory, mem, pMemoryUnmapInfo->memory);

   if (mem->vk.host_ptr) {
      mem->addr.host = NULL;
      return VK_SUCCESS;
   }

   if (pMemoryUnmapInfo->flags & VK_MEMORY_UNMAP_RESERVE_BIT_EXT) {
      void *reserved =
         os_mmap(mem->addr.host, pan_kmod_bo_size(mem->bo), PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
      if (reserved == MAP_FAILED)
         return panvk_errorf(device, VK_ERROR_MEMORY_MAP_FAILED,
                             "Failed to reserve VA on unmap.");
   } else {
      ASSERTED int ret = os_munmap(mem->addr.host, pan_kmod_bo_size(mem->bo));
      assert(!ret);
   }

   mem->addr.host = NULL;

   return VK_SUCCESS;
}

static VkResult
sync_memory_ranges(struct panvk_device *device, uint32_t memoryRangeCount,
                   const VkMappedMemoryRange *pMemoryRanges,
                   enum pan_kmod_bo_sync_type type)
{
   for (uint32_t i = 0; i < memoryRangeCount; i++) {
      const VkMappedMemoryRange *r = &pMemoryRanges[i];
      if (r->size == 0)
         continue;

      VK_FROM_HANDLE(panvk_device_memory, memory, r->memory);

      if (panvk_g2_diagnostics)
         panvk_g2_trace("recstat memsync %s type=%u bo=%" PRIu64 " len=%" PRIu64,
                        type == PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH ? "flush" : "inval",
                        memory->vk.memory_type_index, (uint64_t)memory->bo->size,
                        (uint64_t)vk_device_memory_range(&memory->vk, r->offset, r->size));

      pan_kmod_queue_bo_map_sync(
         memory->bo, r->offset, (char *)memory->addr.host + r->offset,
         vk_device_memory_range(&memory->vk, r->offset, r->size), type);
   }

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_FlushMappedMemoryRanges(VkDevice _device, uint32_t memoryRangeCount,
                              const VkMappedMemoryRange *pMemoryRanges)
{
   VK_FROM_HANDLE(panvk_device, device, _device);

   return sync_memory_ranges(device, memoryRangeCount, pMemoryRanges,
                             PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH);
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_InvalidateMappedMemoryRanges(VkDevice _device, uint32_t memoryRangeCount,
                                   const VkMappedMemoryRange *pMemoryRanges)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   VkResult result =
      sync_memory_ranges(device, memoryRangeCount, pMemoryRanges,
                         PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE);

   if (result == VK_SUCCESS)
      pan_kmod_flush_bo_map_syncs(device->kmod.dev);

   return result;
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_GetMemoryFdKHR(VkDevice _device, const VkMemoryGetFdInfoKHR *pGetFdInfo,
                     int *pFd)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   VK_FROM_HANDLE(panvk_device_memory, memory, pGetFdInfo->memory);

   assert(pGetFdInfo->sType == VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR);

   /* At the moment, we support only the below handle types. */
   assert(
      pGetFdInfo->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT ||
      pGetFdInfo->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);

   int prime_fd = pan_kmod_bo_export(memory->bo);
   if (prime_fd < 0)
      return panvk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);

   *pFd = prime_fd;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_GetMemoryFdPropertiesKHR(VkDevice _device,
                               VkExternalMemoryHandleTypeFlagBits handleType,
                               int fd,
                               VkMemoryFdPropertiesKHR *pMemoryFdProperties)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   const struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(device->vk.physical);

   assert(handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);

#if !DETECT_OS_ANDROID
   /* Importing and freeing the buffer just to ask is reported to break the real import that follows on kbase
    * (gamescope asks for every buffer). What an import gives there does not depend on the buffer: mappable, uncached. */
   if (pan_kmod_dev_is_kbase(device->kmod.dev)) {
      if (lseek(fd, 0, SEEK_END) <= 0)
         return VK_ERROR_INVALID_EXTERNAL_HANDLE;
      lseek(fd, 0, SEEK_SET);

      pMemoryFdProperties->memoryTypeBits = 0;
      for (uint32_t i = 0; i < phys_dev->memory.type_count; i++) {
         if (!(phys_dev->memory.types[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
            pMemoryFdProperties->memoryTypeBits |= BITFIELD_BIT(i);
      }
      return VK_SUCCESS;
   }
#endif

   struct pan_kmod_bo *bo = pan_kmod_bo_import(device->kmod.dev, fd);
   if (!bo)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   pMemoryFdProperties->memoryTypeBits = 0;

   /* Keep things simple by only allowing host-visible if the BO doesn't require
    * kernel-side synchronization going through the dma-buf exporter, which is
    * reflected through the PAN_KMOD_BO_FLAG_FORCE_FULL_KERNEL_SYNC flag.
    */
   const bool can_do_host_visible = !(bo->flags & PAN_KMOD_BO_FLAG_NO_MMAP);
   const bool can_do_host_coherent = !(bo->flags & PAN_KMOD_BO_FLAG_WB_MMAP) ||
                                     (bo->flags & PAN_KMOD_BO_FLAG_IO_COHERENT);
   const bool can_do_host_cached = (bo->flags & PAN_KMOD_BO_FLAG_WB_MMAP);

   pMemoryFdProperties->memoryTypeBits = 0;
   for (uint32_t i = 0; i < phys_dev->memory.type_count; i++) {
      if (!can_do_host_visible && (phys_dev->memory.types[i].propertyFlags &
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
         continue;
      if (!can_do_host_coherent && (phys_dev->memory.types[i].propertyFlags &
                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
         continue;
      if (!can_do_host_cached && (phys_dev->memory.types[i].propertyFlags &
                                  VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
         continue;

      pMemoryFdProperties->memoryTypeBits |= BITFIELD_BIT(i);
   }

   pan_kmod_bo_put(bo);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
panvk_GetMemoryHostPointerPropertiesEXT(
   VkDevice _device, VkExternalMemoryHandleTypeFlagBits handleType,
   const void *pHostPointer,
   VkMemoryHostPointerPropertiesEXT *pMemoryHostPointerProperties)
{
   VK_FROM_HANDLE(panvk_device, device, _device);
   const struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(device->vk.physical);

   pMemoryHostPointerProperties->memoryTypeBits = 0;
   if (handleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   /* The process has the pages mapped cacheable: only the cached types tell the truth about
    * them. Without IO coherency that type is not HOST_COHERENT. */
   for (uint32_t i = 0; i < phys_dev->memory.type_count; i++) {
      if (phys_dev->memory.types[i].propertyFlags &
          VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
         pMemoryHostPointerProperties->memoryTypeBits |= BITFIELD_BIT(i);
   }

   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
panvk_GetDeviceMemoryCommitment(VkDevice device, VkDeviceMemory memory,
                                VkDeviceSize *pCommittedMemoryInBytes)
{
   *pCommittedMemoryInBytes = 0;
}

VKAPI_ATTR uint64_t VKAPI_CALL
panvk_GetDeviceMemoryOpaqueCaptureAddress(
   VkDevice _device, const VkDeviceMemoryOpaqueCaptureAddressInfo *pInfo)
{
   VK_FROM_HANDLE(panvk_device_memory, memory, pInfo->memory);

   return memory->addr.dev;
}
