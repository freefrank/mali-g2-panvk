/*
 * Copyright © 2021 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#ifndef PANVK_DEVICE_MEMORY_H
#define PANVK_DEVICE_MEMORY_H

#include <stdint.h>

#include "util/detect_os.h"
#include "vk_device_memory.h"

struct panvk_device;
struct panvk_priv_bo;

struct panvk_device_memory {
   struct vk_device_memory vk;
   struct pan_kmod_bo *bo;
   struct {
      uint64_t dev;
      void *host;
   } addr;

   struct {
      /* Don't use this pointer, it's only to have user memory dumped when
       * PANVK_DEBUG=dump. */
      void *host_mapping;
   } debug;
#if DETECT_OS_LINUX && !DETECT_OS_ANDROID
   unsigned display_socket_plus_one;
#endif
};

VK_DEFINE_NONDISP_HANDLE_CASTS(panvk_device_memory, vk.base, VkDeviceMemory,
                               VK_OBJECT_TYPE_DEVICE_MEMORY)

/* PANVK_G2_IMPORT_CLEAN bits */
#define PANVK_G2_IMPORT_CLEAN_DYNAMIC (1 << 0)
#define PANVK_G2_IMPORT_CLEAN_STATIC  (1 << 1)

/* Write the CPU cache lines of [addr, addr + size) back to memory if the GPU range lies in memory imported from a host
 * pointer, for a uniform buffer about to be read there. how: one of the bits above. Returns whether it did. */
bool panvk_g2_import_clean(struct panvk_device *device, uint64_t addr,
                           uint64_t size, unsigned how);

#endif
