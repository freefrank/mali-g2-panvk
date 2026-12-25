/*
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2025 Arm Ltd.
 *
 * Derived from tu_wsi.c:
 * Copyright © 2016 Red Hat
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include <sys/stat.h>

#include "panvk_wsi.h"
#include "panvk_instance.h"
#include "panvk_physical_device.h"
#include "panvk_entrypoints.h"
#include "panvk_g2_trace.h"

#include "kmod/kbase_kmod.h"

#include "util/detect_os.h"
#include "util/u_debug.h"
#include "vk_util.h"
#include "wsi_common.h"
#include "wsi_common_entrypoints.h"

static VKAPI_PTR PFN_vkVoidFunction
panvk_wsi_proc_addr(VkPhysicalDevice physicalDevice, const char *pName)
{
   VK_FROM_HANDLE(panvk_physical_device, pdevice, physicalDevice);
   struct panvk_instance *instance = to_panvk_instance(pdevice->vk.instance);

   return vk_instance_get_proc_addr_unchecked(&instance->vk, pName);
}

static bool
panvk_can_present_on_device(VkPhysicalDevice pdevice, int fd)
{
   /* kbase's node is no DRM device: the window system runs on our GPU when it hands out that very node. */
   VK_FROM_HANDLE(panvk_physical_device, physical_device, pdevice);
   struct stat st;
   if (pan_kmod_dev_is_kbase(physical_device->kmod.dev) && !fstat(fd, &st) &&
       st.st_rdev == physical_device->drm.render_rdev)
      return true;

   drmDevicePtr device;
   if (drmGetDevice2(fd, 0, &device) != 0)
      return false;
   /* Allow on-device presentation for all devices with bus type PLATFORM.
    * Other device types such as PCI or USB should use the PRIME blit path. */
   bool match = device->bustype == DRM_BUS_PLATFORM;

   drmFreeDevice(&device);

   return match;
}

VkResult
panvk_wsi_init(struct panvk_physical_device *physical_device)
{
   struct panvk_instance *instance =
      to_panvk_instance(physical_device->vk.instance);
   VkResult result;

   result = wsi_device_init(&physical_device->wsi_device,
                            panvk_physical_device_to_handle(physical_device),
                            panvk_wsi_proc_addr, &instance->vk.alloc, -1,
                            &instance->drirc.options,
                            &(struct wsi_device_options){.sw_device = false});
   if (result != VK_SUCCESS)
      return result;

   physical_device->wsi_device.supports_modifiers = true;
   physical_device->wsi_device.wl_droiddeck_linear =
      pan_kmod_dev_is_kbase(physical_device->kmod.dev) &&
      pan_arch(physical_device->kmod.dev->props.gpu_id) == 15 &&
      debug_get_bool_option("PANVK_G2_WL_LINEAR", false);
   physical_device->wsi_device.no_bo_implicit_sync =
      pan_kmod_dev_is_kbase(physical_device->kmod.dev);
   physical_device->wsi_device.can_present_on_device =
      panvk_can_present_on_device;

   physical_device->vk.wsi_device = &physical_device->wsi_device;

   return VK_SUCCESS;
}

void
panvk_wsi_finish(struct panvk_physical_device *physical_device)
{
   struct panvk_instance *instance =
      to_panvk_instance(physical_device->vk.instance);

   physical_device->vk.wsi_device = NULL;
   wsi_device_finish(&physical_device->wsi_device, &instance->vk.alloc);
}

#if !DETECT_OS_ANDROID
/* The end of a frame, for PANVK_KBASE_INFLIGHT_FRAMES. Android counts it in
 * QueueSignalReleaseImageANDROID. Without the count an application that submits three times a
 * frame was held to two submissions in flight: it waited for its previous frame before it could
 * send the next, and CPU and GPU took turns. */
VKAPI_ATTR VkResult VKAPI_CALL
panvk_QueuePresentKHR(VkQueue _queue, const VkPresentInfoKHR *pPresentInfo)
{
   const VkResult result = wsi_QueuePresentKHR(_queue, pPresentInfo);

   panvk_g2_present_tick();
   return result;
}
#endif
