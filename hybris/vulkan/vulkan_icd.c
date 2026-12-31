/*
 * Copyright (c) 2022 Jolla Ltd.
 * Copyright (c) 2026 Droidian Contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define _GNU_SOURCE
#define VK_USE_PLATFORM_ANDROID_KHR 1
#define VK_USE_PLATFORM_WAYLAND_KHR 1

#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <hybris/common/binding.h>
#include "config.h"
#include "logging.h"
#include "ws.h"

#define HYBRIS_ICD_EXPORT __attribute__((visibility("default")))

#define HYBRIS_VK_SECTION_ENUM
#include "vulkan_icd_generated.h"
#undef HYBRIS_VK_SECTION_ENUM

typedef enum HybrisVkCmdScope {
    HYBRIS_VK_SCOPE_GLOBAL,
    HYBRIS_VK_SCOPE_INST,
    HYBRIS_VK_SCOPE_PHYS,
    HYBRIS_VK_SCOPE_DEV,
} HybrisVkCmdScope;

typedef struct HybrisVkCmdEntry {
    const char *name;
    enum HybrisVkCmdId id;
    HybrisVkCmdScope scope;
    int is_special;
    int is_wsi;
    PFN_vkVoidFunction wrapper;
} HybrisVkCmdEntry;

typedef struct HybrisVkSurfaceEntry {
    VkSurfaceKHR icd_surface;
    VkSurfaceKHR android_surface;
    bool is_wayland;
    struct HybrisVkSurfaceEntry *next;
} HybrisVkSurfaceEntry;

typedef struct HybrisVkPhysicalDevice HybrisVkPhysicalDevice;
typedef struct HybrisVkDevice HybrisVkDevice;
typedef struct HybrisVkQueue HybrisVkQueue;
typedef struct HybrisVkCommandBuffer HybrisVkCommandBuffer;

typedef struct HybrisVkInstance {
    VK_LOADER_DATA loader_data;
    VkInstance android;
    pthread_mutex_t lock;
    HybrisVkPhysicalDevice **phys_devs;
    size_t phys_dev_count;
    HybrisVkSurfaceEntry *surfaces;
    PFN_vkVoidFunction fns[HYBRIS_VK_CMD_COUNT];
} HybrisVkInstance;

struct HybrisVkPhysicalDevice {
    VK_LOADER_DATA loader_data;
    VkPhysicalDevice android;
    HybrisVkInstance *instance;
};

struct HybrisVkDevice {
    VK_LOADER_DATA loader_data;
    VkDevice android;
    HybrisVkInstance *instance;
    PFN_vkGetDeviceProcAddr android_vkGetDeviceProcAddr;
    pthread_mutex_t lock;
    HybrisVkQueue *queues;
    HybrisVkCommandBuffer *cmdbufs;
    PFN_vkVoidFunction fns[HYBRIS_VK_CMD_COUNT];
};

struct HybrisVkQueue {
    VK_LOADER_DATA loader_data;
    VkQueue android;
    HybrisVkDevice *device;
    struct HybrisVkQueue *next;
};

struct HybrisVkCommandBuffer {
    VK_LOADER_DATA loader_data;
    VkCommandBuffer android;
    HybrisVkDevice *device;
    VkCommandPool pool;
    struct HybrisVkCommandBuffer *prev;
    struct HybrisVkCommandBuffer *next;
};

static pthread_mutex_t g_vulkan_init_lock = PTHREAD_MUTEX_INITIALIZER;
static void *vulkan_handle = NULL;
static PFN_vkGetInstanceProcAddr g_android_vkGetInstanceProcAddr = NULL;

static void hybris_ensure_android_vulkan(void)
{
    pthread_mutex_lock(&g_vulkan_init_lock);
    if (vulkan_handle == NULL) {
        const char *libname = getenv("LIBVULKAN");
        vulkan_handle = android_dlopen(libname ? libname : "libvulkan.so", RTLD_LAZY);
    }
    if (vulkan_handle != NULL && g_android_vkGetInstanceProcAddr == NULL) {
        g_android_vkGetInstanceProcAddr =
            (PFN_vkGetInstanceProcAddr)android_dlsym(vulkan_handle, "vkGetInstanceProcAddr");
    }
    pthread_mutex_unlock(&g_vulkan_init_lock);
}

static void *_android_vulkan_dlsym(const char *symbol)
{
    hybris_ensure_android_vulkan();
    return vulkan_handle ? android_dlsym(vulkan_handle, symbol) : NULL;
}

struct ws_vulkan_interface hybris_vulkan_interface = {
    _android_vulkan_dlsym,
};

static inline PFN_vkVoidFunction hybris_vk_resolve_inst(HybrisVkInstance *inst, enum HybrisVkCmdId id, const char *name)
{
    hybris_ensure_android_vulkan();
    if (!g_android_vkGetInstanceProcAddr || !inst) {
        return NULL;
    }
    PFN_vkVoidFunction fn = g_android_vkGetInstanceProcAddr(inst->android, name);
    if (fn) {
        __atomic_store_n(&inst->fns[id], fn, __ATOMIC_RELAXED);
    }
    return fn;
}

static inline PFN_vkVoidFunction hybris_vk_resolve_dev(HybrisVkDevice *dev, enum HybrisVkCmdId id, const char *name)
{
    if (!dev) {
        return NULL;
    }
    PFN_vkVoidFunction fn = NULL;
    if (dev->android_vkGetDeviceProcAddr) {
        fn = dev->android_vkGetDeviceProcAddr(dev->android, name);
    }
    if (!fn && g_android_vkGetInstanceProcAddr && dev->instance) {
        fn = g_android_vkGetInstanceProcAddr(dev->instance->android, name);
    }
    if (fn) {
        __atomic_store_n(&dev->fns[id], fn, __ATOMIC_RELAXED);
    }
    return fn;
}

static HybrisVkPhysicalDevice *hybris_vk_wrap_physdev(HybrisVkInstance *inst, VkPhysicalDevice android_pd)
{
    if (!inst || android_pd == VK_NULL_HANDLE) {
        return NULL;
    }
    pthread_mutex_lock(&inst->lock);
    for (size_t i = 0; i < inst->phys_dev_count; i++) {
        if (inst->phys_devs[i]->android == android_pd) {
            HybrisVkPhysicalDevice *found = inst->phys_devs[i];
            pthread_mutex_unlock(&inst->lock);
            return found;
        }
    }
    HybrisVkPhysicalDevice *pd = (HybrisVkPhysicalDevice *)calloc(1, sizeof(*pd));
    if (pd) {
        set_loader_magic_value(pd);
        pd->android = android_pd;
        pd->instance = inst;
        HybrisVkPhysicalDevice **arr = (HybrisVkPhysicalDevice **)realloc(
            inst->phys_devs, (inst->phys_dev_count + 1) * sizeof(*arr));
        if (arr) {
            inst->phys_devs = arr;
            inst->phys_devs[inst->phys_dev_count++] = pd;
        }
    }
    pthread_mutex_unlock(&inst->lock);
    return pd;
}

static VkSurfaceKHR hybris_vk_resolve_surface(HybrisVkInstance *inst, VkSurfaceKHR surface, bool *out_is_wayland)
{
    if (out_is_wayland) {
        *out_is_wayland = false;
    }
    if (!inst || surface == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }

#ifdef WANT_WAYLAND
    if (ws_vkHasSurface(surface)) {
        if (out_is_wayland) {
            *out_is_wayland = true;
        }
        return surface;
    }
#endif

    pthread_mutex_lock(&inst->lock);
    for (HybrisVkSurfaceEntry *e = inst->surfaces; e != NULL; e = e->next) {
        if (e->icd_surface == surface) {
            VkSurfaceKHR android_surf = e->android_surface;
            if (out_is_wayland) {
                *out_is_wayland = e->is_wayland;
            }
            pthread_mutex_unlock(&inst->lock);
            return android_surf;
        }
    }
    pthread_mutex_unlock(&inst->lock);

#ifdef WANT_WAYLAND
    VkIcdSurfaceBase *base = (VkIcdSurfaceBase *)(uintptr_t)surface;
    if (base && base->platform == VK_ICD_WSI_PLATFORM_WAYLAND) {
        VkIcdSurfaceWayland *wl = (VkIcdSurfaceWayland *)base;
        VkWaylandSurfaceCreateInfoKHR ci;
        memset(&ci, 0, sizeof(ci));
        ci.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
        ci.display = wl->display;
        ci.surface = wl->surface;

        VkSurfaceKHR android_surf = VK_NULL_HANDLE;
        hybris_ensure_android_vulkan();
        ws_vkSetInstanceProcAddrFunc((PFN_vkVoidFunction)g_android_vkGetInstanceProcAddr);
        VkResult res = ws_vkCreateWaylandSurfaceKHR(inst->android, &ci, NULL, &android_surf);
        if (res != VK_SUCCESS || android_surf == VK_NULL_HANDLE) {
            return VK_NULL_HANDLE;
        }

        pthread_mutex_lock(&inst->lock);
        for (HybrisVkSurfaceEntry *e = inst->surfaces; e != NULL; e = e->next) {
            if (e->icd_surface == surface) {
                VkSurfaceKHR existing = e->android_surface;
                if (out_is_wayland) {
                    *out_is_wayland = e->is_wayland;
                }
                pthread_mutex_unlock(&inst->lock);
                ws_vkDestroySurfaceKHR(inst->android, android_surf, NULL);
                return existing;
            }
        }
        HybrisVkSurfaceEntry *entry = (HybrisVkSurfaceEntry *)calloc(1, sizeof(*entry));
        if (entry) {
            entry->icd_surface = surface;
            entry->android_surface = android_surf;
            entry->is_wayland = true;
            entry->next = inst->surfaces;
            inst->surfaces = entry;
        }
        pthread_mutex_unlock(&inst->lock);
        if (out_is_wayland) {
            *out_is_wayland = true;
        }
        return android_surf;
    }
#endif

    return surface;
}

static void hybris_apply_wayland_caps_fix(VkSurfaceCapabilitiesKHR *caps)
{
    if (!caps) {
        return;
    }
    caps->currentExtent.width = UINT32_MAX;
    caps->currentExtent.height = UINT32_MAX;
    caps->minImageExtent.width = 1;
    caps->minImageExtent.height = 1;
    if (caps->maxImageExtent.width < 16384) {
        caps->maxImageExtent.width = 16384;
    }
    if (caps->maxImageExtent.height < 16384) {
        caps->maxImageExtent.height = 16384;
    }
}

/* Forward declarations needed by special wrappers */
HYBRIS_ICD_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName);

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
hybris_special_vkGetDeviceProcAddr(VkDevice device, const char *pName);

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkCreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance)
{
    hybris_ensure_android_vulkan();
    if (!g_android_vkGetInstanceProcAddr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    ws_vkSetInstanceProcAddrFunc((PFN_vkVoidFunction)g_android_vkGetInstanceProcAddr);

    VkInstance android_inst = VK_NULL_HANDLE;
    VkResult res = ws_vkCreateInstance(pCreateInfo, pAllocator, &android_inst);
    if (res != VK_SUCCESS) {
        return res;
    }

    HybrisVkInstance *wrap = (HybrisVkInstance *)calloc(1, sizeof(*wrap));
    if (!wrap) {
        PFN_vkDestroyInstance fn_destroy =
            (PFN_vkDestroyInstance)g_android_vkGetInstanceProcAddr(android_inst, "vkDestroyInstance");
        if (fn_destroy) {
            fn_destroy(android_inst, pAllocator);
        }
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    set_loader_magic_value(wrap);
    wrap->android = android_inst;
    pthread_mutex_init(&wrap->lock, NULL);
    *pInstance = (VkInstance)wrap;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hybris_special_vkDestroyInstance(
    VkInstance instance,
    const VkAllocationCallbacks *pAllocator)
{
    if (instance == VK_NULL_HANDLE) {
        return;
    }
    HybrisVkInstance *wrap = (HybrisVkInstance *)instance;

    pthread_mutex_lock(&wrap->lock);
    HybrisVkSurfaceEntry *s = wrap->surfaces;
    wrap->surfaces = NULL;
    pthread_mutex_unlock(&wrap->lock);

    while (s) {
        HybrisVkSurfaceEntry *next = s->next;
#ifdef WANT_WAYLAND
        ws_vkDestroySurfaceKHR(wrap->android, s->android_surface, NULL);
#endif
        free(s);
        s = next;
    }

    PFN_vkDestroyInstance fn = (PFN_vkDestroyInstance)hybris_vk_resolve_inst(
        wrap, HYBRIS_VK_CMD_vkDestroyInstance, "vkDestroyInstance");
    if (fn) {
        fn(wrap->android, pAllocator);
    }

    for (size_t i = 0; i < wrap->phys_dev_count; i++) {
        free(wrap->phys_devs[i]);
    }
    free(wrap->phys_devs);
    pthread_mutex_destroy(&wrap->lock);
    free(wrap);
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkEnumerateInstanceVersion(uint32_t *pApiVersion)
{
    hybris_ensure_android_vulkan();
    if (!g_android_vkGetInstanceProcAddr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    PFN_vkEnumerateInstanceVersion fn =
        (PFN_vkEnumerateInstanceVersion)g_android_vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    if (fn) {
        return fn(pApiVersion);
    }
    if (pApiVersion) {
        *pApiVersion = VK_API_VERSION_1_0;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkEnumerateInstanceLayerProperties(
    uint32_t *pPropertyCount,
    VkLayerProperties *pProperties)
{
    hybris_ensure_android_vulkan();
    if (!g_android_vkGetInstanceProcAddr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    PFN_vkEnumerateInstanceLayerProperties fn =
        (PFN_vkEnumerateInstanceLayerProperties)g_android_vkGetInstanceProcAddr(
            VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties");
    if (fn) {
        return fn(pPropertyCount, pProperties);
    }
    if (pPropertyCount) {
        *pPropertyCount = 0;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkEnumerateInstanceExtensionProperties(
    const char *pLayerName,
    uint32_t *pPropertyCount,
    VkExtensionProperties *pProperties)
{
    hybris_ensure_android_vulkan();
    if (!g_android_vkGetInstanceProcAddr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    ws_vkSetInstanceProcAddrFunc((PFN_vkVoidFunction)g_android_vkGetInstanceProcAddr);
    return ws_vkEnumerateInstanceExtensionProperties(pLayerName, pPropertyCount, pProperties);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL hybris_special_vkGetInstanceProcAddr(
    VkInstance instance,
    const char *pName)
{
    return vk_icdGetInstanceProcAddr(instance, pName);
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkEnumeratePhysicalDevices(
    VkInstance instance,
    uint32_t *pPhysicalDeviceCount,
    VkPhysicalDevice *pPhysicalDevices)
{
    HybrisVkInstance *wrap = (HybrisVkInstance *)instance;
    PFN_vkEnumeratePhysicalDevices fn = (PFN_vkEnumeratePhysicalDevices)hybris_vk_resolve_inst(
        wrap, HYBRIS_VK_CMD_vkEnumeratePhysicalDevices, "vkEnumeratePhysicalDevices");
    if (!fn) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!pPhysicalDevices) {
        return fn(wrap->android, pPhysicalDeviceCount, NULL);
    }

    uint32_t count = *pPhysicalDeviceCount;
    VkPhysicalDevice stack_pds[16];
    VkPhysicalDevice *tmp = (count <= 16) ? stack_pds : (VkPhysicalDevice *)malloc(count * sizeof(*tmp));
    if (!tmp) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    VkResult res = fn(wrap->android, pPhysicalDeviceCount, tmp);
    if (res == VK_SUCCESS || res == VK_INCOMPLETE) {
        uint32_t out_n = *pPhysicalDeviceCount;
        for (uint32_t i = 0; i < out_n; i++) {
            pPhysicalDevices[i] = (VkPhysicalDevice)hybris_vk_wrap_physdev(wrap, tmp[i]);
        }
    }

    if (tmp != stack_pds) {
        free(tmp);
    }
    return res;
}

#if defined(VK_VERSION_1_1) || defined(VK_KHR_device_group_creation)
static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkEnumeratePhysicalDeviceGroups(
    VkInstance instance,
    uint32_t *pPhysicalDeviceGroupCount,
    VkPhysicalDeviceGroupProperties *pPhysicalDeviceGroupProperties)
{
    HybrisVkInstance *wrap = (HybrisVkInstance *)instance;
    PFN_vkEnumeratePhysicalDeviceGroups fn = (PFN_vkEnumeratePhysicalDeviceGroups)hybris_vk_resolve_inst(
        wrap, HYBRIS_VK_CMD_vkEnumeratePhysicalDeviceGroups, "vkEnumeratePhysicalDeviceGroups");
    if (!fn) {
        fn = (PFN_vkEnumeratePhysicalDeviceGroups)hybris_vk_resolve_inst(
            wrap, HYBRIS_VK_CMD_vkEnumeratePhysicalDeviceGroupsKHR, "vkEnumeratePhysicalDeviceGroupsKHR");
    }
    if (!fn) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkResult res = fn(wrap->android, pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);
    if ((res == VK_SUCCESS || res == VK_INCOMPLETE) && pPhysicalDeviceGroupProperties && pPhysicalDeviceGroupCount) {
        for (uint32_t i = 0; i < *pPhysicalDeviceGroupCount; i++) {
            for (uint32_t j = 0; j < pPhysicalDeviceGroupProperties[i].physicalDeviceCount; j++) {
                pPhysicalDeviceGroupProperties[i].physicalDevices[j] =
                    (VkPhysicalDevice)hybris_vk_wrap_physdev(wrap, pPhysicalDeviceGroupProperties[i].physicalDevices[j]);
            }
        }
    }
    return res;
}
#endif

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDevice *pDevice)
{
    HybrisVkPhysicalDevice *pd = (HybrisVkPhysicalDevice *)physicalDevice;
    HybrisVkInstance *inst = pd->instance;
    PFN_vkCreateDevice fn = (PFN_vkCreateDevice)hybris_vk_resolve_inst(
        inst, HYBRIS_VK_CMD_vkCreateDevice, "vkCreateDevice");
    if (!fn) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkDeviceCreateInfo local_ci = *pCreateInfo;
    VkDeviceGroupDeviceCreateInfo local_dg;
    VkPhysicalDevice unwrapped_dg_pds[16];
    VkPhysicalDevice *heap_dg_pds = NULL;
    const VkBaseInStructure *pnext = (const VkBaseInStructure *)pCreateInfo->pNext;

    /* Check for VkDeviceGroupDeviceCreateInfo in pNext chain */
    if (pnext) {
        size_t node_count = 0;
        const VkBaseInStructure *cur = pnext;
        while (cur) {
            if (cur->sType == VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO) {
                const VkDeviceGroupDeviceCreateInfo *dg = (const VkDeviceGroupDeviceCreateInfo *)cur;
                if (dg->physicalDeviceCount > 0 && dg->pPhysicalDevices) {
                    /* Rebuild thin prefix or mutate copy if it's the first node */
                    if (node_count == 0) {
                        local_dg = *dg;
                        if (dg->physicalDeviceCount <= 16) {
                            heap_dg_pds = unwrapped_dg_pds;
                        } else {
                            heap_dg_pds = (VkPhysicalDevice *)malloc(dg->physicalDeviceCount * sizeof(VkPhysicalDevice));
                        }
                        if (heap_dg_pds) {
                            for (uint32_t i = 0; i < dg->physicalDeviceCount; i++) {
                                HybrisVkPhysicalDevice *elem = (HybrisVkPhysicalDevice *)dg->pPhysicalDevices[i];
                                heap_dg_pds[i] = elem ? elem->android : VK_NULL_HANDLE;
                            }
                            local_dg.pPhysicalDevices = heap_dg_pds;
                            local_ci.pNext = &local_dg;
                        }
                    }
                }
                break;
            }
            cur = cur->pNext;
            node_count++;
        }
    }

    VkDevice android_dev = VK_NULL_HANDLE;
    VkResult res = fn(pd->android, &local_ci, pAllocator, &android_dev);
    if (heap_dg_pds && heap_dg_pds != unwrapped_dg_pds) {
        free(heap_dg_pds);
    }
    if (res != VK_SUCCESS) {
        return res;
    }

    HybrisVkDevice *wrap_dev = (HybrisVkDevice *)calloc(1, sizeof(*wrap_dev));
    if (!wrap_dev) {
        PFN_vkDestroyDevice fn_destroy = (PFN_vkDestroyDevice)g_android_vkGetInstanceProcAddr(
            inst->android, "vkDestroyDevice");
        if (fn_destroy) {
            fn_destroy(android_dev, pAllocator);
        }
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    set_loader_magic_value(wrap_dev);
    wrap_dev->android = android_dev;
    wrap_dev->instance = inst;
    wrap_dev->android_vkGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)g_android_vkGetInstanceProcAddr(
        inst->android, "vkGetDeviceProcAddr");
    pthread_mutex_init(&wrap_dev->lock, NULL);

    *pDevice = (VkDevice)wrap_dev;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hybris_special_vkDestroyDevice(
    VkDevice device,
    const VkAllocationCallbacks *pAllocator)
{
    if (device == VK_NULL_HANDLE) {
        return;
    }
    HybrisVkDevice *wrap = (HybrisVkDevice *)device;
    PFN_vkDestroyDevice fn = (PFN_vkDestroyDevice)hybris_vk_resolve_dev(
        wrap, HYBRIS_VK_CMD_vkDestroyDevice, "vkDestroyDevice");
    if (fn) {
        fn(wrap->android, pAllocator);
    }

    pthread_mutex_lock(&wrap->lock);
    HybrisVkQueue *q = wrap->queues;
    wrap->queues = NULL;
    HybrisVkCommandBuffer *cb = wrap->cmdbufs;
    wrap->cmdbufs = NULL;
    pthread_mutex_unlock(&wrap->lock);

    while (q) {
        HybrisVkQueue *next = q->next;
        free(q);
        q = next;
    }
    while (cb) {
        HybrisVkCommandBuffer *next = cb->next;
        free(cb);
        cb = next;
    }

    pthread_mutex_destroy(&wrap->lock);
    free(wrap);
}

static VkQueue hybris_vk_wrap_queue(HybrisVkDevice *dev, VkQueue android_q)
{
    if (!dev || android_q == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }
    pthread_mutex_lock(&dev->lock);
    for (HybrisVkQueue *q = dev->queues; q != NULL; q = q->next) {
        if (q->android == android_q) {
            pthread_mutex_unlock(&dev->lock);
            return (VkQueue)q;
        }
    }
    HybrisVkQueue *wrap_q = (HybrisVkQueue *)calloc(1, sizeof(*wrap_q));
    if (wrap_q) {
        set_loader_magic_value(wrap_q);
        wrap_q->android = android_q;
        wrap_q->device = dev;
        wrap_q->next = dev->queues;
        dev->queues = wrap_q;
    }
    pthread_mutex_unlock(&dev->lock);
    return (VkQueue)wrap_q;
}

static VKAPI_ATTR void VKAPI_CALL hybris_special_vkGetDeviceQueue(
    VkDevice device,
    uint32_t queueFamilyIndex,
    uint32_t queueIndex,
    VkQueue *pQueue)
{
    HybrisVkDevice *dev = (HybrisVkDevice *)device;
    PFN_vkGetDeviceQueue fn = (PFN_vkGetDeviceQueue)hybris_vk_resolve_dev(
        dev, HYBRIS_VK_CMD_vkGetDeviceQueue, "vkGetDeviceQueue");
    if (!fn) {
        *pQueue = VK_NULL_HANDLE;
        return;
    }
    VkQueue android_q = VK_NULL_HANDLE;
    fn(dev->android, queueFamilyIndex, queueIndex, &android_q);
    *pQueue = hybris_vk_wrap_queue(dev, android_q);
}

static VKAPI_ATTR void VKAPI_CALL hybris_special_vkGetDeviceQueue2(
    VkDevice device,
    const VkDeviceQueueInfo2 *pQueueInfo,
    VkQueue *pQueue)
{
    HybrisVkDevice *dev = (HybrisVkDevice *)device;
    PFN_vkGetDeviceQueue2 fn = (PFN_vkGetDeviceQueue2)hybris_vk_resolve_dev(
        dev, HYBRIS_VK_CMD_vkGetDeviceQueue2, "vkGetDeviceQueue2");
    if (!fn) {
        *pQueue = VK_NULL_HANDLE;
        return;
    }
    VkQueue android_q = VK_NULL_HANDLE;
    fn(dev->android, pQueueInfo, &android_q);
    *pQueue = hybris_vk_wrap_queue(dev, android_q);
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkAllocateCommandBuffers(
    VkDevice device,
    const VkCommandBufferAllocateInfo *pAllocateInfo,
    VkCommandBuffer *pCommandBuffers)
{
    HybrisVkDevice *dev = (HybrisVkDevice *)device;
    PFN_vkAllocateCommandBuffers fn = (PFN_vkAllocateCommandBuffers)hybris_vk_resolve_dev(
        dev, HYBRIS_VK_CMD_vkAllocateCommandBuffers, "vkAllocateCommandBuffers");
    if (!fn) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    uint32_t count = pAllocateInfo->commandBufferCount;
    VkCommandBuffer stack_cbs[32];
    VkCommandBuffer *tmp = (count <= 32) ? stack_cbs : (VkCommandBuffer *)malloc(count * sizeof(*tmp));
    if (!tmp) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    VkResult res = fn(dev->android, pAllocateInfo, tmp);
    if (res == VK_SUCCESS) {
        pthread_mutex_lock(&dev->lock);
        for (uint32_t i = 0; i < count; i++) {
            HybrisVkCommandBuffer *cb = (HybrisVkCommandBuffer *)calloc(1, sizeof(*cb));
            if (!cb) {
                pthread_mutex_unlock(&dev->lock);
                if (tmp != stack_cbs) {
                    free(tmp);
                }
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            set_loader_magic_value(cb);
            cb->android = tmp[i];
            cb->device = dev;
            cb->pool = pAllocateInfo->commandPool;
            cb->next = dev->cmdbufs;
            if (dev->cmdbufs) {
                dev->cmdbufs->prev = cb;
            }
            dev->cmdbufs = cb;
            pCommandBuffers[i] = (VkCommandBuffer)cb;
        }
        pthread_mutex_unlock(&dev->lock);
    }

    if (tmp != stack_cbs) {
        free(tmp);
    }
    return res;
}

static void hybris_unlink_cmdbuf_locked(HybrisVkDevice *dev, HybrisVkCommandBuffer *cb)
{
    if (cb->prev) {
        cb->prev->next = cb->next;
    } else if (dev->cmdbufs == cb) {
        dev->cmdbufs = cb->next;
    }
    if (cb->next) {
        cb->next->prev = cb->prev;
    }
    free(cb);
}

static VKAPI_ATTR void VKAPI_CALL hybris_special_vkFreeCommandBuffers(
    VkDevice device,
    VkCommandPool commandPool,
    uint32_t commandBufferCount,
    const VkCommandBuffer *pCommandBuffers)
{
    HybrisVkDevice *dev = (HybrisVkDevice *)device;
    PFN_vkFreeCommandBuffers fn = (PFN_vkFreeCommandBuffers)hybris_vk_resolve_dev(
        dev, HYBRIS_VK_CMD_vkFreeCommandBuffers, "vkFreeCommandBuffers");
    if (!fn || commandBufferCount == 0) {
        return;
    }

    VkCommandBuffer stack_cbs[32];
    VkCommandBuffer *tmp = (commandBufferCount <= 32) ? stack_cbs :
        (VkCommandBuffer *)malloc(commandBufferCount * sizeof(*tmp));
    if (!tmp) {
        return;
    }

    for (uint32_t i = 0; i < commandBufferCount; i++) {
        HybrisVkCommandBuffer *cb = (HybrisVkCommandBuffer *)pCommandBuffers[i];
        tmp[i] = cb ? cb->android : VK_NULL_HANDLE;
    }

    fn(dev->android, commandPool, commandBufferCount, tmp);

    pthread_mutex_lock(&dev->lock);
    for (uint32_t i = 0; i < commandBufferCount; i++) {
        HybrisVkCommandBuffer *cb = (HybrisVkCommandBuffer *)pCommandBuffers[i];
        if (cb) {
            hybris_unlink_cmdbuf_locked(dev, cb);
        }
    }
    pthread_mutex_unlock(&dev->lock);

    if (tmp != stack_cbs) {
        free(tmp);
    }
}

static VKAPI_ATTR void VKAPI_CALL hybris_special_vkDestroyCommandPool(
    VkDevice device,
    VkCommandPool commandPool,
    const VkAllocationCallbacks *pAllocator)
{
    HybrisVkDevice *dev = (HybrisVkDevice *)device;
    PFN_vkDestroyCommandPool fn = (PFN_vkDestroyCommandPool)hybris_vk_resolve_dev(
        dev, HYBRIS_VK_CMD_vkDestroyCommandPool, "vkDestroyCommandPool");
    if (fn) {
        fn(dev->android, commandPool, pAllocator);
    }

    pthread_mutex_lock(&dev->lock);
    HybrisVkCommandBuffer *cb = dev->cmdbufs;
    while (cb) {
        HybrisVkCommandBuffer *next = cb->next;
        if (cb->pool == commandPool) {
            hybris_unlink_cmdbuf_locked(dev, cb);
        }
        cb = next;
    }
    pthread_mutex_unlock(&dev->lock);
}

static VKAPI_ATTR void VKAPI_CALL hybris_special_vkCmdExecuteCommands(
    VkCommandBuffer commandBuffer,
    uint32_t commandBufferCount,
    const VkCommandBuffer *pCommandBuffers)
{
    HybrisVkCommandBuffer *primary = (HybrisVkCommandBuffer *)commandBuffer;
    PFN_vkCmdExecuteCommands fn = (PFN_vkCmdExecuteCommands)hybris_vk_resolve_dev(
        primary->device, HYBRIS_VK_CMD_vkCmdExecuteCommands, "vkCmdExecuteCommands");
    if (!fn) {
        return;
    }

    VkCommandBuffer stack_cbs[32];
    VkCommandBuffer *tmp = (commandBufferCount <= 32) ? stack_cbs :
        (VkCommandBuffer *)malloc(commandBufferCount * sizeof(*tmp));
    if (!tmp) {
        return;
    }
    for (uint32_t i = 0; i < commandBufferCount; i++) {
        HybrisVkCommandBuffer *sec = (HybrisVkCommandBuffer *)pCommandBuffers[i];
        tmp[i] = sec ? sec->android : VK_NULL_HANDLE;
    }
    fn(primary->android, commandBufferCount, tmp);
    if (tmp != stack_cbs) {
        free(tmp);
    }
}

#if defined(VK_EXT_device_generated_commands)
static VKAPI_ATTR void VKAPI_CALL hybris_special_vkCmdPreprocessGeneratedCommandsEXT(
    VkCommandBuffer commandBuffer,
    const VkGeneratedCommandsInfoEXT *pGeneratedCommandsInfo,
    VkCommandBuffer stateCommandBuffer)
{
    HybrisVkCommandBuffer *wrap = (HybrisVkCommandBuffer *)commandBuffer;
    HybrisVkCommandBuffer *state_wrap = (HybrisVkCommandBuffer *)stateCommandBuffer;
    PFN_vkCmdPreprocessGeneratedCommandsEXT fn = (PFN_vkCmdPreprocessGeneratedCommandsEXT)hybris_vk_resolve_dev(
        wrap->device, HYBRIS_VK_CMD_vkCmdPreprocessGeneratedCommandsEXT, "vkCmdPreprocessGeneratedCommandsEXT");
    if (fn) {
        fn(wrap->android, pGeneratedCommandsInfo, state_wrap ? state_wrap->android : VK_NULL_HANDLE);
    }
}
#endif

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkQueueSubmit(
    VkQueue queue,
    uint32_t submitCount,
    const VkSubmitInfo *pSubmits,
    VkFence fence)
{
    HybrisVkQueue *q = (HybrisVkQueue *)queue;
    PFN_vkQueueSubmit fn = (PFN_vkQueueSubmit)hybris_vk_resolve_dev(
        q->device, HYBRIS_VK_CMD_vkQueueSubmit, "vkQueueSubmit");
    if (!fn) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (submitCount == 0 || !pSubmits) {
        return fn(q->android, submitCount, pSubmits, fence);
    }

    size_t total_cbs = 0;
    for (uint32_t i = 0; i < submitCount; i++) {
        total_cbs += pSubmits[i].commandBufferCount;
    }

    VkSubmitInfo stack_subs[8];
    VkCommandBuffer stack_cbs[64];
    VkSubmitInfo *subs = (submitCount <= 8) ? stack_subs : (VkSubmitInfo *)malloc(submitCount * sizeof(*subs));
    VkCommandBuffer *cbs = (total_cbs <= 64) ? stack_cbs :
        (VkCommandBuffer *)malloc((total_cbs ? total_cbs : 1) * sizeof(*cbs));
    if (!subs || !cbs) {
        if (subs && subs != stack_subs) free(subs);
        if (cbs && cbs != stack_cbs) free(cbs);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    size_t off = 0;
    for (uint32_t i = 0; i < submitCount; i++) {
        subs[i] = pSubmits[i];
        if (pSubmits[i].commandBufferCount > 0 && pSubmits[i].pCommandBuffers) {
            VkCommandBuffer *dst = &cbs[off];
            for (uint32_t j = 0; j < pSubmits[i].commandBufferCount; j++) {
                HybrisVkCommandBuffer *cb = (HybrisVkCommandBuffer *)pSubmits[i].pCommandBuffers[j];
                dst[j] = cb ? cb->android : VK_NULL_HANDLE;
            }
            subs[i].pCommandBuffers = dst;
            off += pSubmits[i].commandBufferCount;
        }
    }

    VkResult res = fn(q->android, submitCount, subs, fence);
    if (subs != stack_subs) free(subs);
    if (cbs != stack_cbs) free(cbs);
    return res;
}

#if defined(VK_VERSION_1_3) || defined(VK_KHR_synchronization2)
static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkQueueSubmit2(
    VkQueue queue,
    uint32_t submitCount,
    const VkSubmitInfo2 *pSubmits,
    VkFence fence)
{
    HybrisVkQueue *q = (HybrisVkQueue *)queue;
    PFN_vkQueueSubmit2 fn = (PFN_vkQueueSubmit2)hybris_vk_resolve_dev(
        q->device, HYBRIS_VK_CMD_vkQueueSubmit2, "vkQueueSubmit2");
    if (!fn) {
        fn = (PFN_vkQueueSubmit2)hybris_vk_resolve_dev(
            q->device, HYBRIS_VK_CMD_vkQueueSubmit2KHR, "vkQueueSubmit2KHR");
    }
    if (!fn) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (submitCount == 0 || !pSubmits) {
        return fn(q->android, submitCount, pSubmits, fence);
    }

    size_t total_cbs = 0;
    for (uint32_t i = 0; i < submitCount; i++) {
        total_cbs += pSubmits[i].commandBufferInfoCount;
    }

    VkSubmitInfo2 stack_subs[8];
    VkCommandBufferSubmitInfo stack_cbs[64];
    VkSubmitInfo2 *subs = (submitCount <= 8) ? stack_subs : (VkSubmitInfo2 *)malloc(submitCount * sizeof(*subs));
    VkCommandBufferSubmitInfo *cbs = (total_cbs <= 64) ? stack_cbs :
        (VkCommandBufferSubmitInfo *)malloc((total_cbs ? total_cbs : 1) * sizeof(*cbs));
    if (!subs || !cbs) {
        if (subs && subs != stack_subs) free(subs);
        if (cbs && cbs != stack_cbs) free(cbs);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    size_t off = 0;
    for (uint32_t i = 0; i < submitCount; i++) {
        subs[i] = pSubmits[i];
        if (pSubmits[i].commandBufferInfoCount > 0 && pSubmits[i].pCommandBufferInfos) {
            VkCommandBufferSubmitInfo *dst = &cbs[off];
            for (uint32_t j = 0; j < pSubmits[i].commandBufferInfoCount; j++) {
                dst[j] = pSubmits[i].pCommandBufferInfos[j];
                HybrisVkCommandBuffer *cb = (HybrisVkCommandBuffer *)dst[j].commandBuffer;
                dst[j].commandBuffer = cb ? cb->android : VK_NULL_HANDLE;
            }
            subs[i].pCommandBufferInfos = dst;
            off += pSubmits[i].commandBufferInfoCount;
        }
    }

    VkResult res = fn(q->android, submitCount, subs, fence);
    if (subs != stack_subs) free(subs);
    if (cbs != stack_cbs) free(cbs);
    return res;
}
#endif

#ifdef WANT_WAYLAND
static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkCreateWaylandSurfaceKHR(
    VkInstance instance,
    const VkWaylandSurfaceCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSurfaceKHR *pSurface)
{
    HybrisVkInstance *wrap = (HybrisVkInstance *)instance;
    hybris_ensure_android_vulkan();
    ws_vkSetInstanceProcAddrFunc((PFN_vkVoidFunction)g_android_vkGetInstanceProcAddr);
    return ws_vkCreateWaylandSurfaceKHR(wrap->android, pCreateInfo, pAllocator, pSurface);
}

static VKAPI_ATTR VkBool32 VKAPI_CALL hybris_special_vkGetPhysicalDeviceWaylandPresentationSupportKHR(
    VkPhysicalDevice physicalDevice,
    uint32_t queueFamilyIndex,
    struct wl_display *display)
{
    HybrisVkPhysicalDevice *pd = (HybrisVkPhysicalDevice *)physicalDevice;
    return ws_vkGetPhysicalDeviceWaylandPresentationSupportKHR(pd->android, queueFamilyIndex, display);
}
#endif

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkCreateAndroidSurfaceKHR(
    VkInstance instance,
    const VkAndroidSurfaceCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSurfaceKHR *pSurface)
{
    HybrisVkInstance *wrap = (HybrisVkInstance *)instance;
    PFN_vkCreateAndroidSurfaceKHR fn = (PFN_vkCreateAndroidSurfaceKHR)hybris_vk_resolve_inst(
        wrap, HYBRIS_VK_CMD_vkCreateAndroidSurfaceKHR, "vkCreateAndroidSurfaceKHR");
    if (!fn) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    return fn(wrap->android, pCreateInfo, pAllocator, pSurface);
}

static VKAPI_ATTR void VKAPI_CALL hybris_special_vkDestroySurfaceKHR(
    VkInstance instance,
    VkSurfaceKHR surface,
    const VkAllocationCallbacks *pAllocator)
{
    if (instance == VK_NULL_HANDLE || surface == VK_NULL_HANDLE) {
        return;
    }
    HybrisVkInstance *wrap = (HybrisVkInstance *)instance;

    VkSurfaceKHR android_surf = VK_NULL_HANDLE;
    pthread_mutex_lock(&wrap->lock);
    HybrisVkSurfaceEntry **pp = &wrap->surfaces;
    while (*pp) {
        if ((*pp)->icd_surface == surface) {
            HybrisVkSurfaceEntry *found = *pp;
            *pp = found->next;
            android_surf = found->android_surface;
            free(found);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&wrap->lock);

    if (android_surf != VK_NULL_HANDLE) {
#ifdef WANT_WAYLAND
        ws_vkDestroySurfaceKHR(wrap->android, android_surf, pAllocator);
#endif
        return;
    }

#ifdef WANT_WAYLAND
    if (ws_vkHasSurface(surface)) {
        ws_vkDestroySurfaceKHR(wrap->android, surface, pAllocator);
        return;
    }
#endif

    PFN_vkDestroySurfaceKHR fn = (PFN_vkDestroySurfaceKHR)hybris_vk_resolve_inst(
        wrap, HYBRIS_VK_CMD_vkDestroySurfaceKHR, "vkDestroySurfaceKHR");
    if (fn) {
        VkIcdSurfaceBase *base = (VkIcdSurfaceBase *)(uintptr_t)surface;
        /* Only forward non-ICD handles directly; ICD handles with no mapped Android surface are owned by loader */
        if (!base) {
            return;
        }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkGetPhysicalDeviceSurfaceSupportKHR(
    VkPhysicalDevice physicalDevice,
    uint32_t queueFamilyIndex,
    VkSurfaceKHR surface,
    VkBool32 *pSupported)
{
    HybrisVkPhysicalDevice *pd = (HybrisVkPhysicalDevice *)physicalDevice;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR fn = (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)hybris_vk_resolve_inst(
        pd->instance, HYBRIS_VK_CMD_vkGetPhysicalDeviceSurfaceSupportKHR, "vkGetPhysicalDeviceSurfaceSupportKHR");
    if (!fn) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkSurfaceKHR android_surf = hybris_vk_resolve_surface(pd->instance, surface, NULL);
    if (android_surf == VK_NULL_HANDLE) {
        if (pSupported) *pSupported = VK_FALSE;
        return VK_SUCCESS;
    }
    return fn(pd->android, queueFamilyIndex, android_surf, pSupported);
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice physicalDevice,
    VkSurfaceKHR surface,
    VkSurfaceCapabilitiesKHR *pSurfaceCapabilities)
{
    HybrisVkPhysicalDevice *pd = (HybrisVkPhysicalDevice *)physicalDevice;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR fn = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)hybris_vk_resolve_inst(
        pd->instance, HYBRIS_VK_CMD_vkGetPhysicalDeviceSurfaceCapabilitiesKHR, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    if (!fn) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    bool is_wayland = false;
    VkSurfaceKHR android_surf = hybris_vk_resolve_surface(pd->instance, surface, &is_wayland);
    if (android_surf == VK_NULL_HANDLE) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    VkResult res = fn(pd->android, android_surf, pSurfaceCapabilities);
    if (res == VK_SUCCESS && is_wayland) {
        hybris_apply_wayland_caps_fix(pSurfaceCapabilities);
    }
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkGetPhysicalDeviceSurfaceCapabilities2KHR(
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceSurfaceInfo2KHR *pSurfaceInfo,
    VkSurfaceCapabilities2KHR *pSurfaceCapabilities)
{
    HybrisVkPhysicalDevice *pd = (HybrisVkPhysicalDevice *)physicalDevice;
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR fn = (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)hybris_vk_resolve_inst(
        pd->instance, HYBRIS_VK_CMD_vkGetPhysicalDeviceSurfaceCapabilities2KHR, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
    if (!fn) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    bool is_wayland = false;
    VkPhysicalDeviceSurfaceInfo2KHR local_info = *pSurfaceInfo;
    local_info.surface = hybris_vk_resolve_surface(pd->instance, pSurfaceInfo->surface, &is_wayland);
    if (local_info.surface == VK_NULL_HANDLE) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    VkResult res = fn(pd->android, &local_info, pSurfaceCapabilities);
    if (res == VK_SUCCESS && is_wayland && pSurfaceCapabilities) {
        hybris_apply_wayland_caps_fix(&pSurfaceCapabilities->surfaceCapabilities);
    }
    return res;
}

#if defined(VK_EXT_display_surface_counter)
static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkGetPhysicalDeviceSurfaceCapabilities2EXT(
    VkPhysicalDevice physicalDevice,
    VkSurfaceKHR surface,
    VkSurfaceCapabilities2EXT *pSurfaceCapabilities)
{
    HybrisVkPhysicalDevice *pd = (HybrisVkPhysicalDevice *)physicalDevice;
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2EXT fn = (PFN_vkGetPhysicalDeviceSurfaceCapabilities2EXT)hybris_vk_resolve_inst(
        pd->instance, HYBRIS_VK_CMD_vkGetPhysicalDeviceSurfaceCapabilities2EXT, "vkGetPhysicalDeviceSurfaceCapabilities2EXT");
    if (!fn) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    bool is_wayland = false;
    VkSurfaceKHR android_surf = hybris_vk_resolve_surface(pd->instance, surface, &is_wayland);
    if (android_surf == VK_NULL_HANDLE) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    VkResult res = fn(pd->android, android_surf, pSurfaceCapabilities);
    if (res == VK_SUCCESS && is_wayland && pSurfaceCapabilities) {
        pSurfaceCapabilities->currentExtent.width = UINT32_MAX;
        pSurfaceCapabilities->currentExtent.height = UINT32_MAX;
        pSurfaceCapabilities->minImageExtent.width = 1;
        pSurfaceCapabilities->minImageExtent.height = 1;
        if (pSurfaceCapabilities->maxImageExtent.width < 16384) {
            pSurfaceCapabilities->maxImageExtent.width = 16384;
        }
        if (pSurfaceCapabilities->maxImageExtent.height < 16384) {
            pSurfaceCapabilities->maxImageExtent.height = 16384;
        }
    }
    return res;
}
#endif

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkGetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice physicalDevice,
    VkSurfaceKHR surface,
    uint32_t *pSurfaceFormatCount,
    VkSurfaceFormatKHR *pSurfaceFormats)
{
    HybrisVkPhysicalDevice *pd = (HybrisVkPhysicalDevice *)physicalDevice;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR fn = (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)hybris_vk_resolve_inst(
        pd->instance, HYBRIS_VK_CMD_vkGetPhysicalDeviceSurfaceFormatsKHR, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    if (!fn) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkSurfaceKHR android_surf = hybris_vk_resolve_surface(pd->instance, surface, NULL);
    if (android_surf == VK_NULL_HANDLE) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    return fn(pd->android, android_surf, pSurfaceFormatCount, pSurfaceFormats);
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkGetPhysicalDeviceSurfaceFormats2KHR(
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceSurfaceInfo2KHR *pSurfaceInfo,
    uint32_t *pSurfaceFormatCount,
    VkSurfaceFormat2KHR *pSurfaceFormats)
{
    HybrisVkPhysicalDevice *pd = (HybrisVkPhysicalDevice *)physicalDevice;
    PFN_vkGetPhysicalDeviceSurfaceFormats2KHR fn = (PFN_vkGetPhysicalDeviceSurfaceFormats2KHR)hybris_vk_resolve_inst(
        pd->instance, HYBRIS_VK_CMD_vkGetPhysicalDeviceSurfaceFormats2KHR, "vkGetPhysicalDeviceSurfaceFormats2KHR");
    if (!fn) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    VkPhysicalDeviceSurfaceInfo2KHR local_info = *pSurfaceInfo;
    local_info.surface = hybris_vk_resolve_surface(pd->instance, pSurfaceInfo->surface, NULL);
    if (local_info.surface == VK_NULL_HANDLE) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    return fn(pd->android, &local_info, pSurfaceFormatCount, pSurfaceFormats);
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkGetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice physicalDevice,
    VkSurfaceKHR surface,
    uint32_t *pPresentModeCount,
    VkPresentModeKHR *pPresentModes)
{
    HybrisVkPhysicalDevice *pd = (HybrisVkPhysicalDevice *)physicalDevice;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR fn = (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)hybris_vk_resolve_inst(
        pd->instance, HYBRIS_VK_CMD_vkGetPhysicalDeviceSurfacePresentModesKHR, "vkGetPhysicalDeviceSurfacePresentModesKHR");
    if (!fn) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkSurfaceKHR android_surf = hybris_vk_resolve_surface(pd->instance, surface, NULL);
    if (android_surf == VK_NULL_HANDLE) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    return fn(pd->android, android_surf, pPresentModeCount, pPresentModes);
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkGetPhysicalDevicePresentRectanglesKHR(
    VkPhysicalDevice physicalDevice,
    VkSurfaceKHR surface,
    uint32_t *pRectCount,
    VkRect2D *pRects)
{
    HybrisVkPhysicalDevice *pd = (HybrisVkPhysicalDevice *)physicalDevice;
    PFN_vkGetPhysicalDevicePresentRectanglesKHR fn = (PFN_vkGetPhysicalDevicePresentRectanglesKHR)hybris_vk_resolve_inst(
        pd->instance, HYBRIS_VK_CMD_vkGetPhysicalDevicePresentRectanglesKHR, "vkGetPhysicalDevicePresentRectanglesKHR");
    if (!fn) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    VkSurfaceKHR android_surf = hybris_vk_resolve_surface(pd->instance, surface, NULL);
    if (android_surf == VK_NULL_HANDLE) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    return fn(pd->android, android_surf, pRectCount, pRects);
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkGetDeviceGroupSurfacePresentModesKHR(
    VkDevice device,
    VkSurfaceKHR surface,
    VkDeviceGroupPresentModeFlagsKHR *pModes)
{
    HybrisVkDevice *dev = (HybrisVkDevice *)device;
    PFN_vkGetDeviceGroupSurfacePresentModesKHR fn = (PFN_vkGetDeviceGroupSurfacePresentModesKHR)hybris_vk_resolve_dev(
        dev, HYBRIS_VK_CMD_vkGetDeviceGroupSurfacePresentModesKHR, "vkGetDeviceGroupSurfacePresentModesKHR");
    if (!fn) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    VkSurfaceKHR android_surf = hybris_vk_resolve_surface(dev->instance, surface, NULL);
    if (android_surf == VK_NULL_HANDLE) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    return fn(dev->android, android_surf, pModes);
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkCreateSwapchainKHR(
    VkDevice device,
    const VkSwapchainCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSwapchainKHR *pSwapchain)
{
    HybrisVkDevice *dev = (HybrisVkDevice *)device;
    PFN_vkCreateSwapchainKHR fn = (PFN_vkCreateSwapchainKHR)hybris_vk_resolve_dev(
        dev, HYBRIS_VK_CMD_vkCreateSwapchainKHR, "vkCreateSwapchainKHR");
    if (!fn) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    bool is_wayland = false;
    VkSwapchainCreateInfoKHR local_ci = *pCreateInfo;
    local_ci.surface = hybris_vk_resolve_surface(dev->instance, pCreateInfo->surface, &is_wayland);
    if (local_ci.surface == VK_NULL_HANDLE) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
#ifdef WANT_WAYLAND
    if (is_wayland) {
        ws_vkResizeSurface(local_ci.surface, local_ci.imageExtent.width, local_ci.imageExtent.height);
    }
#endif
    return fn(dev->android, &local_ci, pAllocator, pSwapchain);
}

static VKAPI_ATTR VkResult VKAPI_CALL hybris_special_vkCreateSharedSwapchainsKHR(
    VkDevice device,
    uint32_t swapchainCount,
    const VkSwapchainCreateInfoKHR *pCreateInfos,
    const VkAllocationCallbacks *pAllocator,
    VkSwapchainKHR *pSwapchains)
{
    HybrisVkDevice *dev = (HybrisVkDevice *)device;
    PFN_vkCreateSharedSwapchainsKHR fn = (PFN_vkCreateSharedSwapchainsKHR)hybris_vk_resolve_dev(
        dev, HYBRIS_VK_CMD_vkCreateSharedSwapchainsKHR, "vkCreateSharedSwapchainsKHR");
    if (!fn) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    VkSwapchainCreateInfoKHR stack_cis[8];
    VkSwapchainCreateInfoKHR *cis = (swapchainCount <= 8) ? stack_cis :
        (VkSwapchainCreateInfoKHR *)malloc(swapchainCount * sizeof(*cis));
    if (!cis) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    for (uint32_t i = 0; i < swapchainCount; i++) {
        bool is_wayland = false;
        cis[i] = pCreateInfos[i];
        cis[i].surface = hybris_vk_resolve_surface(dev->instance, pCreateInfos[i].surface, &is_wayland);
#ifdef WANT_WAYLAND
        if (is_wayland && cis[i].surface != VK_NULL_HANDLE) {
            ws_vkResizeSurface(cis[i].surface, cis[i].imageExtent.width, cis[i].imageExtent.height);
        }
#endif
    }
    VkResult res = fn(dev->android, swapchainCount, cis, pAllocator, pSwapchains);
    if (cis != stack_cis) {
        free(cis);
    }
    return res;
}

#define HYBRIS_VK_SECTION_IMPL
#include "vulkan_icd_generated.h"
#undef HYBRIS_VK_SECTION_IMPL

static int hybris_vk_cmd_cmp(const void *key, const void *elem)
{
    const char *name = (const char *)key;
    const HybrisVkCmdEntry *entry = (const HybrisVkCmdEntry *)elem;
    return strcmp(name, entry->name);
}

static const HybrisVkCmdEntry *hybris_vk_find_cmd(const char *pName)
{
    if (!pName) {
        return NULL;
    }
    return (const HybrisVkCmdEntry *)bsearch(
        pName,
        hybris_vk_cmd_table,
        sizeof(hybris_vk_cmd_table) / sizeof(hybris_vk_cmd_table[0]),
        sizeof(hybris_vk_cmd_table[0]),
        hybris_vk_cmd_cmp);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL hybris_special_vkGetDeviceProcAddr(
    VkDevice device,
    const char *pName)
{
    if (device == VK_NULL_HANDLE || !pName) {
        return NULL;
    }
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return (PFN_vkVoidFunction)hybris_special_vkGetDeviceProcAddr;
    }
    const HybrisVkCmdEntry *entry = hybris_vk_find_cmd(pName);
    if (!entry || entry->scope != HYBRIS_VK_SCOPE_DEV) {
        return NULL;
    }
    HybrisVkDevice *dev = (HybrisVkDevice *)device;
    if (!dev->android_vkGetDeviceProcAddr) {
        return NULL;
    }
    PFN_vkVoidFunction fn = dev->android_vkGetDeviceProcAddr(dev->android, pName);
    if (!fn) {
        return NULL;
    }
    __atomic_store_n(&dev->fns[entry->id], fn, __ATOMIC_RELAXED);
    return entry->wrapper;
}

HYBRIS_ICD_EXPORT VKAPI_ATTR VkResult VKAPI_CALL
vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion)
{
    if (!pSupportedVersion) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (*pSupportedVersion > 7) {
        *pSupportedVersion = 7;
    }
    return VK_SUCCESS;
}

HYBRIS_ICD_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName)
{
    if (instance == VK_NULL_HANDLE || !pName) {
        return NULL;
    }
    const HybrisVkCmdEntry *entry = hybris_vk_find_cmd(pName);
    if (!entry || entry->scope != HYBRIS_VK_SCOPE_PHYS) {
        return NULL;
    }
    HybrisVkInstance *wrap = (HybrisVkInstance *)instance;
#ifdef WANT_WAYLAND
    if (strcmp(pName, "vkGetPhysicalDeviceWaylandPresentationSupportKHR") == 0) {
        if (hybris_vk_resolve_inst(wrap, HYBRIS_VK_CMD_vkCreateAndroidSurfaceKHR, "vkCreateAndroidSurfaceKHR")) {
            return entry->wrapper;
        }
        return NULL;
    }
#endif
    PFN_vkVoidFunction fn = hybris_vk_resolve_inst(wrap, entry->id, pName);
    return fn ? entry->wrapper : NULL;
}

HYBRIS_ICD_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName)
{
    if (!pName) {
        return NULL;
    }
    if (strcmp(pName, "vk_icdNegotiateLoaderICDInterfaceVersion") == 0) {
        return (PFN_vkVoidFunction)vk_icdNegotiateLoaderICDInterfaceVersion;
    }
    if (strcmp(pName, "vk_icdGetInstanceProcAddr") == 0 || strcmp(pName, "vkGetInstanceProcAddr") == 0) {
        return (PFN_vkVoidFunction)vk_icdGetInstanceProcAddr;
    }
    if (strcmp(pName, "vk_icdGetPhysicalDeviceProcAddr") == 0) {
        return (PFN_vkVoidFunction)vk_icdGetPhysicalDeviceProcAddr;
    }

    if (instance == VK_NULL_HANDLE) {
        if (strcmp(pName, "vkCreateInstance") == 0) {
            return (PFN_vkVoidFunction)hybris_special_vkCreateInstance;
        }
        if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) {
            return (PFN_vkVoidFunction)hybris_special_vkEnumerateInstanceExtensionProperties;
        }
        if (strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0) {
            return (PFN_vkVoidFunction)hybris_special_vkEnumerateInstanceLayerProperties;
        }
        if (strcmp(pName, "vkEnumerateInstanceVersion") == 0) {
            hybris_ensure_android_vulkan();
            if (g_android_vkGetInstanceProcAddr &&
                g_android_vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion")) {
                return (PFN_vkVoidFunction)hybris_special_vkEnumerateInstanceVersion;
            }
            return NULL;
        }
        return NULL;
    }

    const HybrisVkCmdEntry *entry = hybris_vk_find_cmd(pName);
    if (!entry) {
        return NULL;
    }
    if (entry->scope == HYBRIS_VK_SCOPE_GLOBAL) {
        return entry->wrapper;
    }
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return (PFN_vkVoidFunction)hybris_special_vkGetDeviceProcAddr;
    }

    HybrisVkInstance *wrap = (HybrisVkInstance *)instance;
#ifdef WANT_WAYLAND
    if (strcmp(pName, "vkCreateWaylandSurfaceKHR") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceWaylandPresentationSupportKHR") == 0) {
        if (hybris_vk_resolve_inst(wrap, HYBRIS_VK_CMD_vkCreateAndroidSurfaceKHR, "vkCreateAndroidSurfaceKHR")) {
            return entry->wrapper;
        }
        return NULL;
    }
#endif

    PFN_vkVoidFunction fn = hybris_vk_resolve_inst(wrap, entry->id, pName);
    return fn ? entry->wrapper : NULL;
}
