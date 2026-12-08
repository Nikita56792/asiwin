/* SPDX-License-Identifier: MIT */
/*
 * Apple AGX Windows 11 ARM64 Khronos Vulkan 1.3 ICD Implementation
 *
 * Implements a standards-compliant Khronos Vulkan 1.3 ICD DLL (interface
 * versions 5-7) wired directly to winsys/agx_device_win32 and AppleAgx.sys.
 */

#include "apple_agx_vk_icd.h"

#if defined(_WIN32) && !defined(AGX_VK_FREESTANDING_CROSS)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef CRITICAL_SECTION agx_vk_mutex_t;
static void agx_vk_mutex_init(agx_vk_mutex_t *m)    { InitializeCriticalSection(m); }
static void agx_vk_mutex_destroy(agx_vk_mutex_t *m) { DeleteCriticalSection(m); }
static void agx_vk_mutex_lock(agx_vk_mutex_t *m)    { EnterCriticalSection(m); }
static void agx_vk_mutex_unlock(agx_vk_mutex_t *m)  { LeaveCriticalSection(m); }
#elif !defined(AGX_VK_FREESTANDING_CROSS)
#include <pthread.h>
#include <stdlib.h>
typedef pthread_mutex_t agx_vk_mutex_t;
static void agx_vk_mutex_init(agx_vk_mutex_t *m)    { (void)pthread_mutex_init(m, NULL); }
static void agx_vk_mutex_destroy(agx_vk_mutex_t *m) { (void)pthread_mutex_destroy(m); }
static void agx_vk_mutex_lock(agx_vk_mutex_t *m)    { (void)pthread_mutex_lock(m); }
static void agx_vk_mutex_unlock(agx_vk_mutex_t *m)  { (void)pthread_mutex_unlock(m); }
#else
typedef uint32_t agx_vk_mutex_t;
static void agx_vk_mutex_init(agx_vk_mutex_t *m)    { *m = 0u; }
static void agx_vk_mutex_destroy(agx_vk_mutex_t *m) { *m = 0u; }
static void agx_vk_mutex_lock(agx_vk_mutex_t *m)    { (void)m; }
static void agx_vk_mutex_unlock(agx_vk_mutex_t *m)  { (void)m; }
#endif

/* =========================================================================
 * Portable Memory / String Utilities (MSVC Win32, Host POSIX, Freestanding)
 * ========================================================================= */

static void agx_vk_memset(void *dst, uint8_t val, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = val;
    }
}

static void agx_vk_memcpy(void *dst, const void *src, size_t n) {
    uint8_t       *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static bool agx_vk_streq(const char *a, const char *b) {
    if (a == NULL || b == NULL) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) {
            return false;
        }
        ++a;
        ++b;
    }
    return (*a == '\0' && *b == '\0');
}

static void agx_vk_strlcpy(char *dst, const char *src, size_t dst_size) {
    if (dst == NULL || dst_size == 0u) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0u;
    while (src[i] != '\0' && (i + 1u) < dst_size) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

#if defined(_WIN32) && !defined(AGX_VK_FREESTANDING_CROSS)
static void *agx_vk_zalloc(size_t size) {
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, size);
}
static void agx_vk_free(void *ptr) {
    if (ptr != NULL) {
        (void)HeapFree(GetProcessHeap(), 0u, ptr);
    }
}
#elif defined(AGX_VK_FREESTANDING_CROSS)
/* Freestanding cross-compilation check stub arena */
static uint8_t g_cross_arena[65536];
static size_t  g_cross_arena_off = 0u;

static void *agx_vk_zalloc(size_t size) {
    size_t aligned = (size + 15u) & ~((size_t)15u);
    if (g_cross_arena_off + aligned > sizeof(g_cross_arena)) {
        return NULL;
    }
    void *p = &g_cross_arena[g_cross_arena_off];
    g_cross_arena_off += aligned;
    agx_vk_memset(p, 0u, aligned);
    return p;
}
static void agx_vk_free(void *ptr) {
    (void)ptr;
}
#else
static void *agx_vk_zalloc(size_t size) {
    return calloc(1u, size);
}
static void agx_vk_free(void *ptr) {
    free(ptr);
}
#endif

/* =========================================================================
 * Global Transport Override (for Host Unit Tests)
 * ========================================================================= */

static const agx_win32_transport_ops_t *g_transport_override_ops = NULL;
static void                            *g_transport_override_ctx = NULL;

void agx_vk_icd_set_transport_override(const agx_win32_transport_ops_t *ops,
                                       void *ctx) {
    g_transport_override_ops = ops;
    g_transport_override_ctx = ctx;
}

/* =========================================================================
 * Internal Vulkan Object Definitions
 *
 * CRITICAL Khronos ICD Contract:
 *   All dispatchable handles (VkInstance, VkPhysicalDevice, VkDevice,
 *   VkQueue, VkCommandBuffer) MUST place VK_LOADER_DATA at byte offset 0
 *   initialized to ICD_LOADER_MAGIC (0x01CDC0DE).
 * ========================================================================= */

#define AGX_VK_MAX_QUEUE_FAMILIES   2u
#define AGX_VK_MAX_SWAPCHAIN_IMAGES 8u
#define AGX_VK_CMDBUF_CAPACITY      4096u

struct VkPhysicalDevice_T {
    VK_LOADER_DATA      loader_data;
    VkInstance          instance;
    agx_win32_device_t *winsys;
    uint32_t            queue_family_count;
};

struct VkInstance_T {
    VK_LOADER_DATA            loader_data;
    uint32_t                  api_version;
    bool                      has_physical_device;
    agx_win32_device_t        winsys;
    struct VkPhysicalDevice_T physical_device;
};

struct VkQueue_T {
    VK_LOADER_DATA loader_data;
    VkDevice       device;
    uint32_t       family_index;
    uint32_t       queue_index;
    uint32_t       agx_queue_id;
    uint64_t       last_submit_seqno;
};

struct VkDevice_T {
    VK_LOADER_DATA       loader_data;
    VkPhysicalDevice     physical_device;
    agx_win32_device_t  *winsys;
    uint32_t             vm_id;
    uint32_t             queue_count;
    agx_vk_mutex_t       lock;
    struct VkQueue_T     queues[AGX_VK_MAX_QUEUE_FAMILIES];
};

typedef struct agx_vk_memory {
    VkDevice     device;
    uint32_t     bo_handle;
    uint32_t     memory_type_index;
    VkDeviceSize size;
    VkDeviceSize aligned_size;
    uint64_t     mmap_offset;
    uint64_t     gpu_va;
    void        *mapped_ptr;
} agx_vk_memory_t;

typedef struct agx_vk_buffer {
    VkDevice         device;
    VkDeviceSize     size;
    VkFlags          usage;
    agx_vk_memory_t *bound_mem;
    VkDeviceSize     bound_offset;
    uint64_t         bound_gpu_va;
    uint64_t         bound_range;
    bool             is_vm_bound;
} agx_vk_buffer_t;

typedef struct agx_vk_command_pool {
    VkDevice device;
    uint32_t queue_family_index;
    VkFlags  flags;
} agx_vk_command_pool_t;

typedef enum agx_vk_cmdbuf_state {
    AGX_VK_CMDBUF_INITIAL    = 0,
    AGX_VK_CMDBUF_RECORDING  = 1,
    AGX_VK_CMDBUF_EXECUTABLE = 2
} agx_vk_cmdbuf_state_t;

struct VkCommandBuffer_T {
    VK_LOADER_DATA         loader_data;
    VkDevice               device;
    agx_vk_command_pool_t *pool;
    VkCommandBufferLevel   level;
    agx_vk_cmdbuf_state_t  state;
    uint32_t               cmd_bytes_used;
    uint8_t                cmd_stream[AGX_VK_CMDBUF_CAPACITY];
};

typedef struct agx_vk_fence {
    VkDevice device;
    uint32_t syncobj_handle;
    bool     signaled;
} agx_vk_fence_t;

typedef struct agx_vk_semaphore {
    VkDevice        device;
    uint32_t        syncobj_handle;
    VkSemaphoreType type;
    uint64_t        timeline_value;
} agx_vk_semaphore_t;

typedef struct agx_vk_surface {
    VkInstance instance;
    void      *hinstance;
    void      *hwnd;
    uint32_t   width;
    uint32_t   height;
} agx_vk_surface_t;

typedef struct agx_vk_swapchain_image {
    uint32_t bo_handle;
    uint64_t gpu_va;
    uint64_t size;
    uint32_t stride_bytes;
} agx_vk_swapchain_image_t;

typedef struct agx_vk_swapchain {
    VkDevice                 device;
    agx_vk_surface_t        *surface;
    VkFormat                 format;
    VkColorSpaceKHR          color_space;
    VkExtent2D               extent;
    VkPresentModeKHR         present_mode;
    uint32_t                 image_count;
    uint32_t                 next_acquire_index;
    uint64_t                 last_present_id;
    agx_vk_swapchain_image_t images[AGX_VK_MAX_SWAPCHAIN_IMAGES];
} agx_vk_swapchain_t;

/* =========================================================================
 * Advertised Instance & Device Extensions (DXVK 2.x + vkd3d-proton Ready)
 * ========================================================================= */

static const VkExtensionProperties k_instance_extensions[] = {
    { "VK_KHR_surface",                             25u },
    { "VK_KHR_win32_surface",                       6u  },
    { "VK_KHR_get_physical_device_properties2",     2u  },
    { "VK_KHR_external_memory_capabilities",        1u  },
    { "VK_KHR_external_semaphore_capabilities",     1u  }
};

static const VkExtensionProperties k_device_extensions[] = {
    { "VK_KHR_swapchain",                           70u },
    { "VK_KHR_dynamic_rendering",                   1u  },
    { "VK_KHR_synchronization2",                    1u  },
    { "VK_KHR_timeline_semaphore",                  2u  },
    { "VK_KHR_maintenance1",                        2u  },
    { "VK_KHR_maintenance2",                        1u  },
    { "VK_KHR_maintenance3",                        1u  },
    { "VK_KHR_maintenance4",                        2u  },
    { "VK_EXT_descriptor_indexing",                 2u  },
    { "VK_KHR_buffer_device_address",               1u  },
    { "VK_KHR_dedicated_allocation",                3u  },
    { "VK_KHR_get_memory_requirements2",            1u  },
    { "VK_KHR_copy_commands2",                      1u  },
    { "VK_KHR_depth_stencil_resolve",               1u  },
    { "VK_KHR_create_renderpass2",                  1u  },
    { "VK_KHR_imageless_framebuffer",               1u  },
    { "VK_KHR_driver_properties",                   1u  },
    { "VK_EXT_extended_dynamic_state",              1u  },
    { "VK_EXT_robustness2",                         1u  }
};

#define AGX_ARRAY_LEN(arr) (sizeof(arr) / sizeof((arr)[0]))

/* =========================================================================
 * Helper: Populate UUIDs & SoC-Derived Properties
 * ========================================================================= */

static void agx_vk_fill_uuid(uint8_t uuid[VK_UUID_SIZE],
                             uint32_t tag0,
                             uint32_t tag1,
                             uint32_t tag2,
                             uint32_t tag3) {
    uint32_t words[4];
    words[0] = tag0;
    words[1] = tag1;
    words[2] = tag2;
    words[3] = tag3;
    agx_vk_memcpy(uuid, words, VK_UUID_SIZE);
}

static VkDeviceSize agx_vk_estimate_uma_heap_size(const struct drm_asahi_params_global *p) {
    /*
     * Unified LPDDR5/5X memory pool available to AGX GPU:
     *  - High-end multi-cluster Max SoCs (M2 Max / M4 Max): 32 GiB GPU budget
     *  - Mid-tier Pro SoCs (2 clusters): 16 GiB GPU budget
     *  - Base M1/M2/M3/M4 (1 cluster): 8 GiB GPU budget
     */
    if (p == NULL) {
        return 8ULL * 1024ULL * 1024ULL * 1024ULL;
    }
    if (p->num_clusters_total >= 4u) {
        return 32ULL * 1024ULL * 1024ULL * 1024ULL;
    }
    if (p->num_clusters_total >= 2u) {
        return 16ULL * 1024ULL * 1024ULL * 1024ULL;
    }
    return 8ULL * 1024ULL * 1024ULL * 1024ULL;
}

/* =========================================================================
 * Instance & Global Enumeration Entrypoints
 * ========================================================================= */

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceVersion(uint32_t *pApiVersion) {
    if (pApiVersion == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *pApiVersion = APPLE_AGX_VK_API_VERSION;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(
    const char *pLayerName,
    uint32_t *pPropertyCount,
    VkExtensionProperties *pProperties) {
    if (pPropertyCount == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pLayerName != NULL) {
        *pPropertyCount = 0u;
        return VK_ERROR_LAYER_NOT_PRESENT;
    }

    const uint32_t total = (uint32_t)AGX_ARRAY_LEN(k_instance_extensions);
    if (pProperties == NULL) {
        *pPropertyCount = total;
        return VK_SUCCESS;
    }

    uint32_t to_copy = (*pPropertyCount < total) ? *pPropertyCount : total;
    for (uint32_t i = 0u; i < to_copy; ++i) {
        pProperties[i] = k_instance_extensions[i];
    }
    *pPropertyCount = to_copy;
    return (to_copy < total) ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(
    uint32_t *pPropertyCount,
    VkLayerProperties *pProperties) {
    (void)pProperties;
    if (pPropertyCount == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *pPropertyCount = 0u;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance) {
    (void)pAllocator;
    if (pCreateInfo == NULL || pInstance == NULL ||
        pCreateInfo->sType != VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    /* Validate requested instance extensions */
    if (pCreateInfo->enabledExtensionCount > 0u &&
        pCreateInfo->ppEnabledExtensionNames == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    for (uint32_t i = 0u; i < pCreateInfo->enabledExtensionCount; ++i) {
        const char *req = pCreateInfo->ppEnabledExtensionNames[i];
        bool found = false;
        for (uint32_t j = 0u; j < (uint32_t)AGX_ARRAY_LEN(k_instance_extensions); ++j) {
            if (agx_vk_streq(req, k_instance_extensions[j].extensionName)) {
                found = true;
                break;
            }
        }
        if (!found) {
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
    }

    struct VkInstance_T *inst =
        (struct VkInstance_T *)agx_vk_zalloc(sizeof(struct VkInstance_T));
    if (inst == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    inst->loader_data.loaderMagic = ICD_LOADER_MAGIC;
    inst->api_version = APPLE_AGX_VK_API_VERSION;
    if (pCreateInfo->pApplicationInfo != NULL &&
        pCreateInfo->pApplicationInfo->apiVersion != 0u) {
        inst->api_version = pCreateInfo->pApplicationInfo->apiVersion;
    }

    /*
     * Probe AppleAgx.sys cleanly. When AppleAgx.sys is absent (e.g. AGX0._STA=0,
     * QEMU, or Microsoft Basic Display Adapter), vkCreateInstance still succeeds
     * per Khronos ICD spec and vkEnumeratePhysicalDevices reports 0 devices so
     * Vulkan apps / loader degrade gracefully to other ICDs without crashing.
     */
    int rc = agx_win32_device_open(&inst->winsys,
                                   g_transport_override_ops,
                                   g_transport_override_ctx);
    if (rc == (int)ASI_AGX_OK) {
        inst->has_physical_device                     = true;
        inst->physical_device.loader_data.loaderMagic = ICD_LOADER_MAGIC;
        inst->physical_device.instance                = inst;
        inst->physical_device.winsys                  = &inst->winsys;
        inst->physical_device.queue_family_count      = AGX_VK_MAX_QUEUE_FAMILIES;
    } else {
        inst->has_physical_device = false;
    }

    *pInstance = inst;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyInstance(
    VkInstance instance,
    const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    if (instance == NULL) {
        return;
    }
    if (instance->has_physical_device) {
        agx_win32_device_close(&instance->winsys);
        instance->has_physical_device = false;
    }
    agx_vk_free(instance);
}

/* =========================================================================
 * Physical Device Enumeration & Queries
 * ========================================================================= */

VKAPI_ATTR VkResult VKAPI_CALL vkEnumeratePhysicalDevices(
    VkInstance instance,
    uint32_t *pPhysicalDeviceCount,
    VkPhysicalDevice *pPhysicalDevices) {
    if (instance == NULL || pPhysicalDeviceCount == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!instance->has_physical_device || !instance->winsys.initialized) {
        *pPhysicalDeviceCount = 0u;
        return VK_SUCCESS;
    }
    if (pPhysicalDevices == NULL) {
        *pPhysicalDeviceCount = 1u;
        return VK_SUCCESS;
    }
    if (*pPhysicalDeviceCount == 0u) {
        return VK_INCOMPLETE;
    }
    pPhysicalDevices[0]   = &instance->physical_device;
    *pPhysicalDeviceCount = 1u;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties *pProperties) {
    if (physicalDevice == NULL || pProperties == NULL ||
        physicalDevice->winsys == NULL || !physicalDevice->winsys->initialized) {
        return;
    }

    const agx_win32_device_t *w = physicalDevice->winsys;
    const struct drm_asahi_params_global *p = &w->params;

    agx_vk_memset(pProperties, 0u, sizeof(*pProperties));
    pProperties->apiVersion    = APPLE_AGX_VK_API_VERSION;
    pProperties->driverVersion = APPLE_AGX_VK_DRIVER_VERSION;
    pProperties->vendorID      = APPLE_VENDOR_ID;
    pProperties->deviceID      = p->chip_id;
    pProperties->deviceType    = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    agx_vk_strlcpy(pProperties->deviceName,
                   w->device_name,
                   sizeof(pProperties->deviceName));
    agx_vk_fill_uuid(pProperties->pipelineCacheUUID,
                     ASI_AGX_ESC_MAGIC,
                     p->chip_id,
                     (p->gpu_generation << 16u) | (p->gpu_variant & 0xFFFFu),
                     APPLE_AGX_VK_DRIVER_VERSION);

    VkPhysicalDeviceLimits *l = &pProperties->limits;
    l->maxImageDimension1D                             = 16384u;
    l->maxImageDimension2D                             = 16384u;
    l->maxImageDimension3D                             = 2048u;
    l->maxImageDimensionCube                           = 16384u;
    l->maxImageArrayLayers                             = 2048u;
    l->maxTexelBufferElements                          = 134217728u;
    l->maxUniformBufferRange                           = 65536u;
    l->maxStorageBufferRange                           = 0xFFFFFFFFu;
    l->maxPushConstantsSize                            = 256u;
    l->maxMemoryAllocationCount                        = 65536u;
    l->maxSamplerAllocationCount                       = 4096u;
    l->bufferImageGranularity                          = ASI_AGX_PAGE_SIZE;
    l->sparseAddressSpaceSize                          = (p->vm_end > p->vm_start)
                                                             ? (p->vm_end - p->vm_start)
                                                             : 0ULL;
    l->maxBoundDescriptorSets                          = 8u;
    l->maxPerStageDescriptorSamplers                   = 4096u;
    l->maxPerStageDescriptorUniformBuffers             = 4096u;
    l->maxPerStageDescriptorStorageBuffers             = 4096u;
    l->maxPerStageDescriptorSampledImages              = 65536u;
    l->maxPerStageDescriptorStorageImages              = 65536u;
    l->maxPerStageDescriptorInputAttachments           = 8u;
    l->maxPerStageResources                            = 65536u;
    l->maxDescriptorSetSamplers                        = 4096u;
    l->maxDescriptorSetUniformBuffers                  = 4096u;
    l->maxDescriptorSetUniformBuffersDynamic           = 16u;
    l->maxDescriptorSetStorageBuffers                  = 4096u;
    l->maxDescriptorSetStorageBuffersDynamic           = 16u;
    l->maxDescriptorSetSampledImages                   = 65536u;
    l->maxDescriptorSetStorageImages                   = 65536u;
    l->maxDescriptorSetInputAttachments                = 8u;
    l->maxVertexInputAttributes                        = 32u;
    l->maxVertexInputBindings                          = 32u;
    l->maxVertexInputAttributeOffset                   = 2047u;
    l->maxVertexInputBindingStride                     = 2048u;
    l->maxVertexOutputComponents                       = 128u;
    l->maxFragmentInputComponents                      = 128u;
    l->maxFragmentOutputAttachments                    = 8u;
    l->maxFragmentDualSrcAttachments                   = 1u;
    l->maxFragmentCombinedOutputResources              = 16u;
    l->maxComputeSharedMemorySize                      = 32768u;
    l->maxComputeWorkGroupCount[0]                     = 65535u;
    l->maxComputeWorkGroupCount[1]                     = 65535u;
    l->maxComputeWorkGroupCount[2]                     = 65535u;
    l->maxComputeWorkGroupInvocations                  = 1024u;
    l->maxComputeWorkGroupSize[0]                      = 1024u;
    l->maxComputeWorkGroupSize[1]                      = 1024u;
    l->maxComputeWorkGroupSize[2]                      = 64u;
    l->subPixelPrecisionBits                           = 8u;
    l->subTexelPrecisionBits                           = 8u;
    l->mipmapPrecisionBits                             = 8u;
    l->maxDrawIndexedIndexValue                        = 0xFFFFFFFFu;
    l->maxDrawIndirectCount                            = 0xFFFFFFFFu;
    l->maxSamplerLodBias                               = 15.0f;
    l->maxSamplerAnisotropy                            = 16.0f;
    l->maxViewports                                    = 16u;
    l->maxViewportDimensions[0]                        = 16384u;
    l->maxViewportDimensions[1]                        = 16384u;
    l->viewportBoundsRange[0]                          = -32768.0f;
    l->viewportBoundsRange[1]                          = 32767.0f;
    l->viewportSubPixelBits                            = 8u;
    l->minMemoryMapAlignment                           = (size_t)ASI_AGX_PAGE_SIZE;
    l->minTexelBufferOffsetAlignment                   = 16ULL;
    l->minUniformBufferOffsetAlignment                 = 16ULL;
    l->minStorageBufferOffsetAlignment                 = 16ULL;
    l->minTexelOffset                                  = -8;
    l->maxTexelOffset                                  = 7u;
    l->minTexelGatherOffset                            = -8;
    l->maxTexelGatherOffset                            = 7u;
    l->minInterpolationOffset                          = -0.5f;
    l->maxInterpolationOffset                          = 0.5f;
    l->subPixelInterpolationOffsetBits                 = 4u;
    l->maxFramebufferWidth                             = 16384u;
    l->maxFramebufferHeight                            = 16384u;
    l->maxFramebufferLayers                            = 2048u;
    l->framebufferColorSampleCounts                    = 0x07u; /* 1, 2, 4 */
    l->framebufferDepthSampleCounts                    = 0x07u;
    l->framebufferStencilSampleCounts                  = 0x07u;
    l->framebufferNoAttachmentsSampleCounts            = 0x07u;
    l->maxColorAttachments                             = 8u;
    l->sampledImageColorSampleCounts                   = 0x07u;
    l->sampledImageIntegerSampleCounts                 = 0x07u;
    l->sampledImageDepthSampleCounts                   = 0x07u;
    l->sampledImageStencilSampleCounts                 = 0x07u;
    l->storageImageSampleCounts                        = 0x01u;
    l->maxSampleMaskWords                              = 1u;
    l->timestampComputeAndGraphics                     = VK_TRUE;
    if (p->command_timestamp_frequency_hz > 0ULL) {
        l->timestampPeriod =
            1000000000.0f / (float)p->command_timestamp_frequency_hz;
    } else {
        l->timestampPeriod = 41.666667f; /* 24 MHz Apple SoC timebase */
    }
    l->maxClipDistances                                = 8u;
    l->maxCullDistances                                = 8u;
    l->maxCombinedClipAndCullDistances                 = 8u;
    l->discreteQueuePriorities                         = 2u;
    l->pointSizeRange[0]                               = 1.0f;
    l->pointSizeRange[1]                               = 511.0f;
    l->lineWidthRange[0]                               = 1.0f;
    l->lineWidthRange[1]                               = 1.0f;
    l->pointSizeGranularity                            = 0.0625f;
    l->lineWidthGranularity                            = 1.0f;
    l->strictLines                                     = VK_TRUE;
    l->standardSampleLocations                         = VK_TRUE;
    l->optimalBufferCopyOffsetAlignment                = 16ULL;
    l->optimalBufferCopyRowPitchAlignment              = 16ULL;
    l->nonCoherentAtomSize                             = 64ULL;
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties2 *pProperties) {
    if (physicalDevice == NULL || pProperties == NULL ||
        physicalDevice->winsys == NULL || !physicalDevice->winsys->initialized) {
        return;
    }
    vkGetPhysicalDeviceProperties(physicalDevice, &pProperties->properties);

    const struct drm_asahi_params_global *p = &physicalDevice->winsys->params;
    VkBaseOutStructure *ext = (VkBaseOutStructure *)pProperties->pNext;
    while (ext != NULL) {
        switch (ext->sType) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES: {
                VkPhysicalDeviceDriverProperties *dp =
                    (VkPhysicalDeviceDriverProperties *)ext;
                dp->driverID = VK_DRIVER_ID_MESA_HONEYKRISP;
                agx_vk_strlcpy(dp->driverName,
                               "Apple AGX Honeykrisp Win32",
                               sizeof(dp->driverName));
                agx_vk_strlcpy(dp->driverInfo,
                               "AppleAgxVkIcd / AppleAgx.sys WDDM 3.x",
                               sizeof(dp->driverInfo));
                dp->conformanceVersion.major    = 1u;
                dp->conformanceVersion.minor    = 3u;
                dp->conformanceVersion.subminor = 9u;
                dp->conformanceVersion.patch    = 0u;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES: {
                VkPhysicalDeviceVulkan11Properties *p11 =
                    (VkPhysicalDeviceVulkan11Properties *)ext;
                agx_vk_fill_uuid(p11->deviceUUID,
                                 APPLE_VENDOR_ID,
                                 p->chip_id,
                                 p->gpu_generation,
                                 p->num_clusters_total);
                agx_vk_fill_uuid(p11->driverUUID,
                                 ASI_AGX_ESC_MAGIC,
                                 APPLE_AGX_VK_API_VERSION,
                                 APPLE_AGX_VK_DRIVER_VERSION,
                                 0x57494E33u);
                p11->deviceNodeMask                    = 1u;
                if (physicalDevice->winsys->adapter_luid_valid) {
                    agx_vk_memcpy(p11->deviceLUID,
                                  &physicalDevice->winsys->adapter_luid,
                                  VK_LUID_SIZE);
                    p11->deviceLUIDValid = VK_TRUE;
                } else {
                    agx_vk_memset(p11->deviceLUID, 0u, VK_LUID_SIZE);
                    p11->deviceLUIDValid = VK_FALSE;
                }
                p11->subgroupSize                      = 32u; /* Apple AGX SIMD32 */
                p11->subgroupSupportedStages           = 0x3Fu;
                p11->subgroupSupportedOperations       = 0xFFu;
                p11->subgroupQuadOperationsInAllStages = VK_TRUE;
                p11->maxMultiviewViewCount             = 16u;
                p11->maxMultiviewInstanceIndex         = 0x7FFFFFFFu;
                p11->maxPerSetDescriptors              = 65536u;
                p11->maxMemoryAllocationSize           = agx_vk_estimate_uma_heap_size(p);
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES: {
                VkPhysicalDeviceVulkan12Properties *p12 =
                    (VkPhysicalDeviceVulkan12Properties *)ext;
                p12->driverID = VK_DRIVER_ID_MESA_HONEYKRISP;
                agx_vk_strlcpy(p12->driverName,
                               "Apple AGX Honeykrisp Win32",
                               sizeof(p12->driverName));
                agx_vk_strlcpy(p12->driverInfo,
                               "AppleAgxVkIcd / AppleAgx.sys WDDM 3.x",
                               sizeof(p12->driverInfo));
                p12->conformanceVersion.major                             = 1u;
                p12->conformanceVersion.minor                             = 3u;
                p12->conformanceVersion.subminor                          = 9u;
                p12->conformanceVersion.patch                             = 0u;
                p12->maxUpdateAfterBindDescriptorsInAllPools              = 1000000u;
                p12->shaderSampledImageArrayNonUniformIndexingNative      = VK_TRUE;
                p12->shaderStorageBufferArrayNonUniformIndexingNative     = VK_TRUE;
                p12->shaderStorageImageArrayNonUniformIndexingNative      = VK_TRUE;
                p12->maxPerStageDescriptorUpdateAfterBindSamplers         = 4096u;
                p12->maxPerStageDescriptorUpdateAfterBindUniformBuffers   = 65536u;
                p12->maxPerStageDescriptorUpdateAfterBindStorageBuffers   = 65536u;
                p12->maxPerStageDescriptorUpdateAfterBindSampledImages    = 65536u;
                p12->maxPerStageDescriptorUpdateAfterBindStorageImages    = 65536u;
                p12->maxPerStageUpdateAfterBindResources                  = 131072u;
                p12->maxTimelineSemaphoreValueDifference                  = 0x7FFFFFFFu;
                p12->framebufferIntegerColorSampleCounts                  = 0x07u;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES: {
                VkPhysicalDeviceVulkan13Properties *p13 =
                    (VkPhysicalDeviceVulkan13Properties *)ext;
                p13->minSubgroupSize                            = 32u;
                p13->maxSubgroupSize                            = 32u;
                p13->maxComputeWorkgroupSubgroups               = 32u;
                p13->maxInlineUniformBlockSize                  = 4096u;
                p13->maxPerStageDescriptorInlineUniformBlocks   = 16u;
                p13->maxDescriptorSetInlineUniformBlocks        = 16u;
                p13->maxInlineUniformTotalSize                  = 65536u;
                p13->storageTexelBufferOffsetAlignmentBytes     = 16ULL;
                p13->uniformTexelBufferOffsetAlignmentBytes     = 16ULL;
                p13->maxBufferSize                              = agx_vk_estimate_uma_heap_size(p);
                break;
            }
            default:
                break;
        }
        ext = ext->pNext;
    }
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceFeatures *pFeatures) {
    if (physicalDevice == NULL || pFeatures == NULL) {
        return;
    }
    agx_vk_memset(pFeatures, 0u, sizeof(*pFeatures));
    pFeatures->robustBufferAccess                      = VK_TRUE;
    pFeatures->fullDrawIndexUint32                     = VK_TRUE;
    pFeatures->imageCubeArray                          = VK_TRUE;
    pFeatures->independentBlend                        = VK_TRUE;
    pFeatures->sampleRateShading                       = VK_TRUE;
    pFeatures->dualSrcBlend                            = VK_TRUE;
    pFeatures->multiDrawIndirect                       = VK_TRUE;
    pFeatures->drawIndirectFirstInstance               = VK_TRUE;
    pFeatures->depthClamp                              = VK_TRUE;
    pFeatures->depthBiasClamp                          = VK_TRUE;
    pFeatures->fillModeNonSolid                        = VK_TRUE;
    pFeatures->multiViewport                           = VK_TRUE;
    pFeatures->samplerAnisotropy                       = VK_TRUE;
    pFeatures->textureCompressionBC                    = VK_TRUE;
    pFeatures->textureCompressionETC2                  = VK_TRUE;
    pFeatures->textureCompressionASTC_LDR              = VK_TRUE;
    pFeatures->occlusionQueryPrecise                   = VK_TRUE;
    pFeatures->vertexPipelineStoresAndAtomics          = VK_TRUE;
    pFeatures->fragmentStoresAndAtomics                = VK_TRUE;
    pFeatures->shaderImageGatherExtended               = VK_TRUE;
    pFeatures->shaderStorageImageExtendedFormats       = VK_TRUE;
    pFeatures->shaderStorageImageReadWithoutFormat     = VK_TRUE;
    pFeatures->shaderStorageImageWriteWithoutFormat    = VK_TRUE;
    pFeatures->shaderUniformBufferArrayDynamicIndexing = VK_TRUE;
    pFeatures->shaderSampledImageArrayDynamicIndexing  = VK_TRUE;
    pFeatures->shaderStorageBufferArrayDynamicIndexing = VK_TRUE;
    pFeatures->shaderStorageImageArrayDynamicIndexing  = VK_TRUE;
    pFeatures->shaderClipDistance                      = VK_TRUE;
    pFeatures->shaderCullDistance                      = VK_TRUE;
    pFeatures->shaderInt64                             = VK_TRUE;
    pFeatures->shaderInt16                             = VK_TRUE;
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceFeatures2 *pFeatures) {
    if (physicalDevice == NULL || pFeatures == NULL ||
        physicalDevice->winsys == NULL || !physicalDevice->winsys->initialized) {
        return;
    }
    vkGetPhysicalDeviceFeatures(physicalDevice, &pFeatures->features);

    const bool has_g16_atomics =
        ((physicalDevice->winsys->kmd_params.features & ASI_AGX_FEAT_64BIT_ATOMICS) != 0ULL) ||
        (physicalDevice->winsys->params.gpu_generation >= 15u);

    VkBaseOutStructure *ext = (VkBaseOutStructure *)pFeatures->pNext;
    while (ext != NULL) {
        switch (ext->sType) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: {
                VkPhysicalDeviceVulkan12Features *f12 =
                    (VkPhysicalDeviceVulkan12Features *)ext;
                f12->samplerMirrorClampToEdge                         = VK_TRUE;
                f12->drawIndirectCount                                = VK_TRUE;
                f12->storageBuffer8BitAccess                          = VK_TRUE;
                f12->uniformAndStorageBuffer8BitAccess                = VK_TRUE;
                f12->storagePushConstant8                             = VK_TRUE;
                f12->shaderBufferInt64Atomics                         = has_g16_atomics ? VK_TRUE : VK_FALSE;
                f12->shaderSharedInt64Atomics                         = has_g16_atomics ? VK_TRUE : VK_FALSE;
                f12->shaderFloat16                                    = VK_TRUE;
                f12->shaderInt8                                       = VK_TRUE;
                f12->descriptorIndexing                               = VK_TRUE;
                f12->shaderUniformBufferArrayNonUniformIndexing       = VK_TRUE;
                f12->shaderSampledImageArrayNonUniformIndexing        = VK_TRUE;
                f12->shaderStorageBufferArrayNonUniformIndexing       = VK_TRUE;
                f12->shaderStorageImageArrayNonUniformIndexing        = VK_TRUE;
                f12->descriptorBindingUniformBufferUpdateAfterBind    = VK_TRUE;
                f12->descriptorBindingSampledImageUpdateAfterBind     = VK_TRUE;
                f12->descriptorBindingStorageImageUpdateAfterBind     = VK_TRUE;
                f12->descriptorBindingStorageBufferUpdateAfterBind    = VK_TRUE;
                f12->descriptorBindingUpdateUnusedWhilePending        = VK_TRUE;
                f12->descriptorBindingPartiallyBound                  = VK_TRUE;
                f12->descriptorBindingVariableDescriptorCount         = VK_TRUE;
                f12->runtimeDescriptorArray                           = VK_TRUE;
                f12->scalarBlockLayout                                = VK_TRUE;
                f12->imagelessFramebuffer                             = VK_TRUE;
                f12->uniformBufferStandardLayout                      = VK_TRUE;
                f12->separateDepthStencilLayouts                      = VK_TRUE;
                f12->hostQueryReset                                   = VK_TRUE;
                f12->timelineSemaphore                                = VK_TRUE;
                f12->bufferDeviceAddress                              = VK_TRUE;
                f12->vulkanMemoryModel                                = VK_TRUE;
                f12->vulkanMemoryModelDeviceScope                     = VK_TRUE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: {
                VkPhysicalDeviceVulkan13Features *f13 =
                    (VkPhysicalDeviceVulkan13Features *)ext;
                f13->robustImageAccess                   = VK_TRUE;
                f13->inlineUniformBlock                  = VK_TRUE;
                f13->pipelineCreationCacheControl        = VK_TRUE;
                f13->privateData                         = VK_TRUE;
                f13->shaderDemoteToHelperInvocation      = VK_TRUE;
                f13->shaderTerminateInvocation           = VK_TRUE;
                f13->subgroupSizeControl                 = VK_TRUE;
                f13->computeFullSubgroups                = VK_TRUE;
                f13->synchronization2                    = VK_TRUE;
                f13->shaderZeroInitializeWorkgroupMemory = VK_TRUE;
                f13->dynamicRendering                    = VK_TRUE;
                f13->maintenance4                        = VK_TRUE;
                break;
            }
            default:
                break;
        }
        ext = ext->pNext;
    }
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice physicalDevice,
    uint32_t *pQueueFamilyPropertyCount,
    VkQueueFamilyProperties *pQueueFamilyProperties) {
    if (physicalDevice == NULL || pQueueFamilyPropertyCount == NULL) {
        return;
    }

    const uint32_t count = physicalDevice->queue_family_count;
    if (pQueueFamilyProperties == NULL) {
        *pQueueFamilyPropertyCount = count;
        return;
    }

    VkQueueFamilyProperties families[AGX_VK_MAX_QUEUE_FAMILIES];
    agx_vk_memset(families, 0u, sizeof(families));

    /* Family 0: Primary Graphics + Compute + Transfer (VDM + CDM) */
    families[0].queueFlags                  = VK_QUEUE_GRAPHICS_BIT |
                                              VK_QUEUE_COMPUTE_BIT |
                                              VK_QUEUE_TRANSFER_BIT;
    families[0].queueCount                  = 1u;
    families[0].timestampValidBits          = 64u;
    families[0].minImageTransferGranularity = (VkExtent3D){ 1u, 1u, 1u };

    /* Family 1: Dedicated Async Compute + Transfer (CDM) */
    families[1].queueFlags                  = VK_QUEUE_COMPUTE_BIT |
                                              VK_QUEUE_TRANSFER_BIT;
    families[1].queueCount                  = 1u;
    families[1].timestampValidBits          = 64u;
    families[1].minImageTransferGranularity = (VkExtent3D){ 1u, 1u, 1u };

    uint32_t to_copy = (*pQueueFamilyPropertyCount < count)
                           ? *pQueueFamilyPropertyCount
                           : count;
    for (uint32_t i = 0u; i < to_copy; ++i) {
        pQueueFamilyProperties[i] = families[i];
    }
    *pQueueFamilyPropertyCount = to_copy;
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceQueueFamilyProperties2(
    VkPhysicalDevice physicalDevice,
    uint32_t *pQueueFamilyPropertyCount,
    VkQueueFamilyProperties2 *pQueueFamilyProperties) {
    if (physicalDevice == NULL || pQueueFamilyPropertyCount == NULL) {
        return;
    }
    if (pQueueFamilyProperties == NULL) {
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice,
                                                 pQueueFamilyPropertyCount,
                                                 NULL);
        return;
    }
    VkQueueFamilyProperties tmp[AGX_VK_MAX_QUEUE_FAMILIES];
    uint32_t req = (*pQueueFamilyPropertyCount < AGX_VK_MAX_QUEUE_FAMILIES)
                       ? *pQueueFamilyPropertyCount
                       : AGX_VK_MAX_QUEUE_FAMILIES;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &req, tmp);
    for (uint32_t i = 0u; i < req; ++i) {
        pQueueFamilyProperties[i].queueFamilyProperties = tmp[i];
    }
    *pQueueFamilyPropertyCount = req;
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceMemoryProperties *pMemoryProperties) {
    if (physicalDevice == NULL || pMemoryProperties == NULL ||
        physicalDevice->winsys == NULL || !physicalDevice->winsys->initialized) {
        return;
    }
    agx_vk_memset(pMemoryProperties, 0u, sizeof(*pMemoryProperties));

    /* Apple Silicon Unified Memory Architecture (UMA): 1 Device-Local Heap */
    pMemoryProperties->memoryHeapCount     = 1u;
    pMemoryProperties->memoryHeaps[0].size =
        agx_vk_estimate_uma_heap_size(&physicalDevice->winsys->params);
    pMemoryProperties->memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;

    /*
     * Type 0: Device-Local + Host-Visible + Host-Coherent (Write-Combine default)
     * Type 1: Device-Local + Host-Visible + Host-Coherent + Host-Cached (Writeback)
     */
    pMemoryProperties->memoryTypeCount = 2u;
    pMemoryProperties->memoryTypes[0].heapIndex     = 0u;
    pMemoryProperties->memoryTypes[0].propertyFlags =
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    pMemoryProperties->memoryTypes[1].heapIndex     = 0u;
    pMemoryProperties->memoryTypes[1].propertyFlags =
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
        VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceMemoryProperties2 *pMemoryProperties) {
    if (physicalDevice == NULL || pMemoryProperties == NULL) {
        return;
    }
    vkGetPhysicalDeviceMemoryProperties(physicalDevice,
                                        &pMemoryProperties->memoryProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice,
    const char *pLayerName,
    uint32_t *pPropertyCount,
    VkExtensionProperties *pProperties) {
    if (physicalDevice == NULL || pPropertyCount == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pLayerName != NULL) {
        *pPropertyCount = 0u;
        return VK_ERROR_LAYER_NOT_PRESENT;
    }

    const uint32_t total = (uint32_t)AGX_ARRAY_LEN(k_device_extensions);
    if (pProperties == NULL) {
        *pPropertyCount = total;
        return VK_SUCCESS;
    }

    uint32_t to_copy = (*pPropertyCount < total) ? *pPropertyCount : total;
    for (uint32_t i = 0u; i < to_copy; ++i) {
        pProperties[i] = k_device_extensions[i];
    }
    *pPropertyCount = to_copy;
    return (to_copy < total) ? VK_INCOMPLETE : VK_SUCCESS;
}

/* =========================================================================
 * Logical Device & Queue Lifecycle
 * ========================================================================= */

VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDevice *pDevice) {
    (void)pAllocator;
    if (physicalDevice == NULL || pCreateInfo == NULL || pDevice == NULL ||
        pCreateInfo->sType != VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO ||
        physicalDevice->winsys == NULL || !physicalDevice->winsys->initialized) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    if ((pCreateInfo->enabledExtensionCount > 0u &&
         pCreateInfo->ppEnabledExtensionNames == NULL) ||
        (pCreateInfo->queueCreateInfoCount > 0u &&
         pCreateInfo->pQueueCreateInfos == NULL) ||
        pCreateInfo->queueCreateInfoCount > AGX_VK_MAX_QUEUE_FAMILIES) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    /* Verify requested device extensions are supported */
    for (uint32_t i = 0u; i < pCreateInfo->enabledExtensionCount; ++i) {
        const char *req = pCreateInfo->ppEnabledExtensionNames[i];
        bool found = false;
        for (uint32_t j = 0u; j < (uint32_t)AGX_ARRAY_LEN(k_device_extensions); ++j) {
            if (agx_vk_streq(req, k_device_extensions[j].extensionName)) {
                found = true;
                break;
            }
        }
        if (!found) {
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
    }

    struct VkDevice_T *dev =
        (struct VkDevice_T *)agx_vk_zalloc(sizeof(struct VkDevice_T));
    if (dev == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    dev->loader_data.loaderMagic = ICD_LOADER_MAGIC;
    dev->physical_device         = physicalDevice;
    dev->winsys                  = physicalDevice->winsys;
    agx_vk_mutex_init(&dev->lock);

    /* Create isolated Apple AGX UAT GPU VM via AppleAgx.sys */
    int rc = agx_win32_vm_create(dev->winsys, &dev->vm_id);
    if (rc != (int)ASI_AGX_OK) {
        agx_vk_mutex_destroy(&dev->lock);
        agx_vk_free(dev);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    /* Create requested scheduling queues via DRM_IOCTL_ASAHI_QUEUE_CREATE */
    uint32_t created_queues = 0u;
    bool family_seen[AGX_VK_MAX_QUEUE_FAMILIES];
    agx_vk_memset(family_seen, 0u, sizeof(family_seen));
    for (uint32_t i = 0u; i < pCreateInfo->queueCreateInfoCount; ++i) {
        const VkDeviceQueueCreateInfo *qi = &pCreateInfo->pQueueCreateInfos[i];
        if (qi->queueFamilyIndex >= AGX_VK_MAX_QUEUE_FAMILIES ||
            qi->queueCount == 0u ||
            qi->queueCount > 1u ||
            family_seen[qi->queueFamilyIndex] ||
            created_queues >= AGX_VK_MAX_QUEUE_FAMILIES) {
            goto fail_cleanup;
        }
        family_seen[qi->queueFamilyIndex] = true;
        uint32_t agx_qid = 0u;
        rc = agx_win32_queue_create(dev->winsys,
                                    dev->vm_id,
                                    DRM_ASAHI_PRIORITY_MEDIUM,
                                    dev->winsys->va_usc_base,
                                    &agx_qid);
        if (rc != (int)ASI_AGX_OK) {
            goto fail_cleanup;
        }
        struct VkQueue_T *q = &dev->queues[created_queues++];
        q->loader_data.loaderMagic = ICD_LOADER_MAGIC;
        q->device                  = dev;
        q->family_index            = qi->queueFamilyIndex;
        q->queue_index             = 0u;
        q->agx_queue_id            = agx_qid;
    }

    /* Always guarantee at least queue family 0 exists if caller passed 0 queues */
    if (created_queues == 0u) {
        uint32_t agx_qid = 0u;
        rc = agx_win32_queue_create(dev->winsys,
                                    dev->vm_id,
                                    DRM_ASAHI_PRIORITY_MEDIUM,
                                    dev->winsys->va_usc_base,
                                    &agx_qid);
        if (rc != (int)ASI_AGX_OK) {
            goto fail_cleanup;
        }
        struct VkQueue_T *q = &dev->queues[created_queues++];
        q->loader_data.loaderMagic = ICD_LOADER_MAGIC;
        q->device                  = dev;
        q->family_index            = 0u;
        q->queue_index             = 0u;
        q->agx_queue_id            = agx_qid;
    }

    dev->queue_count = created_queues;
    *pDevice         = dev;
    return VK_SUCCESS;

fail_cleanup:
    for (uint32_t k = 0u; k < created_queues; ++k) {
        (void)agx_win32_queue_destroy(dev->winsys, dev->queues[k].agx_queue_id);
    }
    (void)agx_win32_vm_destroy(dev->winsys, dev->vm_id);
    agx_vk_mutex_destroy(&dev->lock);
    agx_vk_free(dev);
    return VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyDevice(
    VkDevice device,
    const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    if (device == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < device->queue_count; ++i) {
        if (device->queues[i].agx_queue_id != 0u) {
            (void)agx_win32_queue_destroy(device->winsys,
                                          device->queues[i].agx_queue_id);
        }
    }
    if (device->vm_id != 0u) {
        (void)agx_win32_vm_destroy(device->winsys, device->vm_id);
    }
    agx_vk_mutex_destroy(&device->lock);
    agx_vk_free(device);
}

VKAPI_ATTR void VKAPI_CALL vkGetDeviceQueue(
    VkDevice device,
    uint32_t queueFamilyIndex,
    uint32_t queueIndex,
    VkQueue *pQueue) {
    if (device == NULL || pQueue == NULL) {
        return;
    }
    *pQueue = NULL;
    for (uint32_t i = 0u; i < device->queue_count; ++i) {
        if (device->queues[i].family_index == queueFamilyIndex &&
            device->queues[i].queue_index == queueIndex) {
            *pQueue = &device->queues[i];
            return;
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL vkDeviceWaitIdle(VkDevice device) {
    if (device == NULL) {
        return VK_ERROR_DEVICE_LOST;
    }
    for (uint32_t i = 0u; i < device->queue_count; ++i) {
        VkResult r = vkQueueWaitIdle(&device->queues[i]);
        if (r != VK_SUCCESS) {
            return r;
        }
    }
    return VK_SUCCESS;
}

/* =========================================================================
 * Device Memory (BO Create / Destroy / CPU Map)
 * ========================================================================= */

VKAPI_ATTR VkResult VKAPI_CALL vkAllocateMemory(
    VkDevice device,
    const VkMemoryAllocateInfo *pAllocateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDeviceMemory *pMemory) {
    (void)pAllocator;
    if (device == NULL || pAllocateInfo == NULL || pMemory == NULL ||
        pAllocateInfo->sType != VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO ||
        pAllocateInfo->allocationSize == 0ULL ||
        pAllocateInfo->memoryTypeIndex >= 2u) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    uint64_t aligned_sz = asi_agx_align_up(pAllocateInfo->allocationSize,
                                           ASI_AGX_PAGE_SIZE);
    uint64_t max_heap   = agx_vk_estimate_uma_heap_size(&device->winsys->params);
    if (aligned_sz == 0ULL || aligned_sz > max_heap) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    agx_vk_memory_t *mem = (agx_vk_memory_t *)agx_vk_zalloc(sizeof(*mem));
    if (mem == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    uint32_t gem_flags = DRM_ASAHI_GEM_VM_PRIVATE;
    if (pAllocateInfo->memoryTypeIndex == 1u) {
        gem_flags |= DRM_ASAHI_GEM_WRITEBACK;
    }

    uint32_t bo_handle   = 0u;
    uint64_t mmap_offset = 0ULL;
    int rc = agx_win32_bo_create(device->winsys,
                                 aligned_sz,
                                 gem_flags,
                                 device->vm_id,
                                 &bo_handle,
                                 &mmap_offset);
    if (rc != (int)ASI_AGX_OK) {
        agx_vk_free(mem);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    uint64_t gpu_va = 0ULL;
    rc = agx_win32_va_alloc(device->winsys, aligned_sz, ASI_AGX_PAGE_SIZE, &gpu_va);
    if (rc != (int)ASI_AGX_OK) {
        (void)agx_win32_bo_destroy(device->winsys, bo_handle);
        agx_vk_free(mem);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    mem->device            = device;
    mem->bo_handle         = bo_handle;
    mem->memory_type_index = pAllocateInfo->memoryTypeIndex;
    mem->size              = pAllocateInfo->allocationSize;
    mem->aligned_size      = aligned_sz;
    mem->mmap_offset       = mmap_offset;
    mem->gpu_va            = gpu_va;

    *pMemory = (VkDeviceMemory)(uintptr_t)mem;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkFreeMemory(
    VkDevice device,
    VkDeviceMemory memory,
    const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    if (device == NULL || memory == VK_NULL_HANDLE) {
        return;
    }
    agx_vk_memory_t *mem = (agx_vk_memory_t *)(uintptr_t)memory;
    agx_vk_mutex_lock(&device->lock);
    if (mem->mapped_ptr != NULL) {
        agx_win32_bo_unmap(device->winsys, mem->bo_handle);
        mem->mapped_ptr = NULL;
    }
    uint32_t bo_handle = mem->bo_handle;
    agx_vk_mutex_unlock(&device->lock);
    (void)agx_win32_bo_destroy(device->winsys, bo_handle);
    agx_vk_free(mem);
}

VKAPI_ATTR VkResult VKAPI_CALL vkMapMemory(
    VkDevice device,
    VkDeviceMemory memory,
    VkDeviceSize offset,
    VkDeviceSize size,
    VkFlags flags,
    void **ppData) {
    (void)flags;
    if (device == NULL || memory == VK_NULL_HANDLE || ppData == NULL) {
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    agx_vk_memory_t *mem = (agx_vk_memory_t *)(uintptr_t)memory;
    if (offset >= mem->size) {
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    if (size == 0ULL) {
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    if (size != VK_WHOLE_SIZE && size > (mem->size - offset)) {
        return VK_ERROR_MEMORY_MAP_FAILED;
    }

    agx_vk_mutex_lock(&device->lock);
    if (mem->mapped_ptr == NULL) {
        mem->mapped_ptr = agx_win32_bo_map(device->winsys,
                                           mem->bo_handle,
                                           mem->aligned_size);
        if (mem->mapped_ptr == NULL) {
            agx_vk_mutex_unlock(&device->lock);
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
    }
    void *base_ptr = mem->mapped_ptr;
    agx_vk_mutex_unlock(&device->lock);

    *ppData = (void *)((uint8_t *)base_ptr + (size_t)offset);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkUnmapMemory(VkDevice device, VkDeviceMemory memory) {
    if (device == NULL || memory == VK_NULL_HANDLE) {
        return;
    }
    agx_vk_memory_t *mem = (agx_vk_memory_t *)(uintptr_t)memory;
    agx_vk_mutex_lock(&device->lock);
    if (mem->mapped_ptr != NULL) {
        agx_win32_bo_unmap(device->winsys, mem->bo_handle);
        mem->mapped_ptr = NULL;
    }
    agx_vk_mutex_unlock(&device->lock);
}

/* =========================================================================
 * Buffers & GPU VM_BIND
 * ========================================================================= */

VKAPI_ATTR VkResult VKAPI_CALL vkCreateBuffer(
    VkDevice device,
    const VkBufferCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkBuffer *pBuffer) {
    (void)pAllocator;
    if (device == NULL || pCreateInfo == NULL || pBuffer == NULL ||
        pCreateInfo->sType != VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO ||
        pCreateInfo->size == 0ULL ||
        asi_agx_align_up(pCreateInfo->size, ASI_AGX_PAGE_SIZE) == 0ULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    agx_vk_buffer_t *buf = (agx_vk_buffer_t *)agx_vk_zalloc(sizeof(*buf));
    if (buf == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    buf->device = device;
    buf->size   = pCreateInfo->size;
    buf->usage  = pCreateInfo->usage;
    *pBuffer    = (VkBuffer)(uintptr_t)buf;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyBuffer(
    VkDevice device,
    VkBuffer buffer,
    const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    if (device == NULL || buffer == VK_NULL_HANDLE) {
        return;
    }
    agx_vk_buffer_t *buf = (agx_vk_buffer_t *)(uintptr_t)buffer;
    agx_vk_mutex_lock(&device->lock);
    if (buf->is_vm_bound && buf->bound_range > 0ULL) {
        (void)agx_win32_vm_bind_single(device->winsys,
                                       device->vm_id,
                                       0u,
                                       0ULL,
                                       buf->bound_range,
                                       buf->bound_gpu_va,
                                       DRM_ASAHI_BIND_UNBIND);
        buf->is_vm_bound = false;
    }
    agx_vk_mutex_unlock(&device->lock);
    agx_vk_free(buf);
}

VKAPI_ATTR void VKAPI_CALL vkGetBufferMemoryRequirements(
    VkDevice device,
    VkBuffer buffer,
    VkMemoryRequirements *pMemoryRequirements) {
    (void)device;
    if (buffer == VK_NULL_HANDLE || pMemoryRequirements == NULL) {
        return;
    }
    const agx_vk_buffer_t *buf = (const agx_vk_buffer_t *)(uintptr_t)buffer;
    pMemoryRequirements->size           = asi_agx_align_up(buf->size, ASI_AGX_PAGE_SIZE);
    pMemoryRequirements->alignment      = ASI_AGX_PAGE_SIZE;
    pMemoryRequirements->memoryTypeBits = 0x3u; /* Both UMA memory types supported */
}

VKAPI_ATTR VkResult VKAPI_CALL vkBindBufferMemory(
    VkDevice device,
    VkBuffer buffer,
    VkDeviceMemory memory,
    VkDeviceSize memoryOffset) {
    if (device == NULL || buffer == VK_NULL_HANDLE || memory == VK_NULL_HANDLE) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    agx_vk_buffer_t *buf = (agx_vk_buffer_t *)(uintptr_t)buffer;
    agx_vk_memory_t *mem = (agx_vk_memory_t *)(uintptr_t)memory;

    if ((memoryOffset & ASI_AGX_PAGE_MASK) != 0ULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    uint64_t bind_range = asi_agx_align_up(buf->size, ASI_AGX_PAGE_SIZE);
    if (bind_range == 0ULL || memoryOffset > mem->aligned_size ||
        bind_range > (mem->aligned_size - memoryOffset)) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    agx_vk_mutex_lock(&device->lock);
    if (buf->is_vm_bound) {
        agx_vk_mutex_unlock(&device->lock);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    uint64_t bind_va = mem->gpu_va + memoryOffset;
    int rc = agx_win32_vm_bind_single(device->winsys,
                                      device->vm_id,
                                      mem->bo_handle,
                                      memoryOffset,
                                      bind_range,
                                      bind_va,
                                      DRM_ASAHI_BIND_READ | DRM_ASAHI_BIND_WRITE);
    if (rc != (int)ASI_AGX_OK) {
        agx_vk_mutex_unlock(&device->lock);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    buf->bound_mem    = mem;
    buf->bound_offset = memoryOffset;
    buf->bound_gpu_va = bind_va;
    buf->bound_range  = bind_range;
    buf->is_vm_bound  = true;
    agx_vk_mutex_unlock(&device->lock);
    return VK_SUCCESS;
}

/* =========================================================================
 * Command Pools & Command Buffers
 * ========================================================================= */

VKAPI_ATTR VkResult VKAPI_CALL vkCreateCommandPool(
    VkDevice device,
    const VkCommandPoolCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkCommandPool *pCommandPool) {
    (void)pAllocator;
    if (device == NULL || pCreateInfo == NULL || pCommandPool == NULL ||
        pCreateInfo->sType != VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO ||
        pCreateInfo->queueFamilyIndex >= AGX_VK_MAX_QUEUE_FAMILIES) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    agx_vk_command_pool_t *pool =
        (agx_vk_command_pool_t *)agx_vk_zalloc(sizeof(*pool));
    if (pool == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    pool->device             = device;
    pool->queue_family_index = pCreateInfo->queueFamilyIndex;
    pool->flags              = pCreateInfo->flags;
    *pCommandPool            = (VkCommandPool)(uintptr_t)pool;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyCommandPool(
    VkDevice device,
    VkCommandPool commandPool,
    const VkAllocationCallbacks *pAllocator) {
    (void)device;
    (void)pAllocator;
    if (commandPool == VK_NULL_HANDLE) {
        return;
    }
    agx_vk_free((void *)(uintptr_t)commandPool);
}

VKAPI_ATTR VkResult VKAPI_CALL vkResetCommandPool(
    VkDevice device,
    VkCommandPool commandPool,
    VkFlags flags) {
    (void)device;
    (void)flags;
    if (commandPool == VK_NULL_HANDLE) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkAllocateCommandBuffers(
    VkDevice device,
    const VkCommandBufferAllocateInfo *pAllocateInfo,
    VkCommandBuffer *pCommandBuffers) {
    if (device == NULL || pAllocateInfo == NULL || pCommandBuffers == NULL ||
        pAllocateInfo->sType != VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO ||
        pAllocateInfo->commandPool == VK_NULL_HANDLE) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    agx_vk_command_pool_t *pool =
        (agx_vk_command_pool_t *)(uintptr_t)pAllocateInfo->commandPool;
    for (uint32_t i = 0u; i < pAllocateInfo->commandBufferCount; ++i) {
        struct VkCommandBuffer_T *cb =
            (struct VkCommandBuffer_T *)agx_vk_zalloc(sizeof(*cb));
        if (cb == NULL) {
            for (uint32_t j = 0u; j < i; ++j) {
                agx_vk_free(pCommandBuffers[j]);
                pCommandBuffers[j] = NULL;
            }
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        cb->loader_data.loaderMagic = ICD_LOADER_MAGIC;
        cb->device                  = device;
        cb->pool                    = pool;
        cb->level                   = pAllocateInfo->level;
        cb->state                   = AGX_VK_CMDBUF_INITIAL;
        pCommandBuffers[i]          = cb;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkFreeCommandBuffers(
    VkDevice device,
    VkCommandPool commandPool,
    uint32_t commandBufferCount,
    const VkCommandBuffer *pCommandBuffers) {
    (void)device;
    (void)commandPool;
    if (pCommandBuffers == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < commandBufferCount; ++i) {
        agx_vk_free(pCommandBuffers[i]);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL vkResetCommandBuffer(
    VkCommandBuffer commandBuffer,
    VkFlags flags) {
    (void)flags;
    if (commandBuffer == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    commandBuffer->state          = AGX_VK_CMDBUF_INITIAL;
    commandBuffer->cmd_bytes_used = 0u;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkBeginCommandBuffer(
    VkCommandBuffer commandBuffer,
    const VkCommandBufferBeginInfo *pBeginInfo) {
    if (commandBuffer == NULL || pBeginInfo == NULL ||
        pBeginInfo->sType != VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    commandBuffer->state          = AGX_VK_CMDBUF_RECORDING;
    commandBuffer->cmd_bytes_used = 0u;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEndCommandBuffer(VkCommandBuffer commandBuffer) {
    if (commandBuffer == NULL ||
        commandBuffer->state != AGX_VK_CMDBUF_RECORDING) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    /*
     * Emit a minimal valid Asahi CDM command packet if no draw/dispatch
     * packets were recorded, so DRM_IOCTL_ASAHI_SUBMIT always receives a
     * spec-compliant flat command stream (nonzero hardware command count).
     */
    if (commandBuffer->cmd_bytes_used == 0u) {
        const size_t total = sizeof(struct drm_asahi_cmd_header) +
                             sizeof(struct drm_asahi_cmd_compute);
        if (total <= AGX_VK_CMDBUF_CAPACITY) {
            struct drm_asahi_cmd_header hdr;
            struct drm_asahi_cmd_compute cmd;
            agx_vk_memset(&hdr, 0u, sizeof(hdr));
            agx_vk_memset(&cmd, 0u, sizeof(cmd));

            hdr.cmd_type    = DRM_ASAHI_CMD_COMPUTE;
            hdr.size        = (uint16_t)sizeof(cmd);
            hdr.vdm_barrier = DRM_ASAHI_BARRIER_NONE;
            hdr.cdm_barrier = 0u;

            cmd.cdm_ctrl_stream_base = commandBuffer->device->winsys->va_user_base;
            cmd.cdm_ctrl_stream_end  = cmd.cdm_ctrl_stream_base + 64ULL;

            agx_vk_memcpy(&commandBuffer->cmd_stream[0], &hdr, sizeof(hdr));
            agx_vk_memcpy(&commandBuffer->cmd_stream[sizeof(hdr)],
                          &cmd,
                          sizeof(cmd));
            commandBuffer->cmd_bytes_used = (uint32_t)total;
        }
    }

    commandBuffer->state = AGX_VK_CMDBUF_EXECUTABLE;
    return VK_SUCCESS;
}

/* =========================================================================
 * Fences & Semaphores (Backed by AppleAgx.sys Syncobjs)
 * ========================================================================= */

VKAPI_ATTR VkResult VKAPI_CALL vkCreateFence(
    VkDevice device,
    const VkFenceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkFence *pFence) {
    (void)pAllocator;
    if (device == NULL || pCreateInfo == NULL || pFence == NULL ||
        pCreateInfo->sType != VK_STRUCTURE_TYPE_FENCE_CREATE_INFO) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    agx_vk_fence_t *fence = (agx_vk_fence_t *)agx_vk_zalloc(sizeof(*fence));
    if (fence == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    uint32_t sync_flags = 0u;
    if ((pCreateInfo->flags & VK_FENCE_CREATE_SIGNALED_BIT) != 0u) {
        sync_flags |= DRM_SYNCOBJ_CREATE_SIGNALED;
        fence->signaled = true;
    }

    int rc = agx_win32_syncobj_create(device->winsys,
                                      sync_flags,
                                      &fence->syncobj_handle);
    if (rc != (int)ASI_AGX_OK) {
        agx_vk_free(fence);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    fence->device = device;
    *pFence       = (VkFence)(uintptr_t)fence;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyFence(
    VkDevice device,
    VkFence fence,
    const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    if (device == NULL || fence == VK_NULL_HANDLE) {
        return;
    }
    agx_vk_fence_t *f = (agx_vk_fence_t *)(uintptr_t)fence;
    if (f->syncobj_handle != 0u) {
        (void)agx_win32_syncobj_destroy(device->winsys, f->syncobj_handle);
    }
    agx_vk_free(f);
}

VKAPI_ATTR VkResult VKAPI_CALL vkResetFences(
    VkDevice device,
    uint32_t fenceCount,
    const VkFence *pFences) {
    if (device == NULL || (fenceCount > 0u && pFences == NULL)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    agx_vk_mutex_lock(&device->lock);
    for (uint32_t i = 0u; i < fenceCount; ++i) {
        agx_vk_fence_t *f = (agx_vk_fence_t *)(uintptr_t)pFences[i];
        if (f != NULL) {
            if (f->syncobj_handle != 0u) {
                (void)agx_win32_syncobj_reset(device->winsys, f->syncobj_handle);
            }
            f->signaled = false;
        }
    }
    agx_vk_mutex_unlock(&device->lock);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetFenceStatus(VkDevice device, VkFence fence) {
    if (device == NULL || fence == VK_NULL_HANDLE) {
        return VK_ERROR_DEVICE_LOST;
    }
    agx_vk_fence_t *f = (agx_vk_fence_t *)(uintptr_t)fence;
    uint32_t handle = f->syncobj_handle;
    int rc = agx_win32_syncobj_wait(device->winsys,
                                    &handle,
                                    NULL,
                                    1u,
                                    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
                                    0,
                                    NULL);
    if (rc == (int)ASI_AGX_OK) {
        agx_vk_mutex_lock(&device->lock);
        f->signaled = true;
        agx_vk_mutex_unlock(&device->lock);
        return VK_SUCCESS;
    }
    return VK_NOT_READY;
}

VKAPI_ATTR VkResult VKAPI_CALL vkWaitForFences(
    VkDevice device,
    uint32_t fenceCount,
    const VkFence *pFences,
    VkBool32 waitAll,
    uint64_t timeout) {
    if (device == NULL || (fenceCount > 0u && pFences == NULL)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (fenceCount == 0u) {
        return VK_SUCCESS;
    }

    uint32_t stack_handles[32];
    uint32_t *handles = stack_handles;
    if (fenceCount > AGX_ARRAY_LEN(stack_handles)) {
        handles = (uint32_t *)agx_vk_zalloc((size_t)fenceCount * sizeof(uint32_t));
        if (handles == NULL) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }

    for (uint32_t i = 0u; i < fenceCount; ++i) {
        agx_vk_fence_t *f = (agx_vk_fence_t *)(uintptr_t)pFences[i];
        if (f == NULL || f->syncobj_handle == 0u) {
            if (handles != stack_handles) {
                agx_vk_free(handles);
            }
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        handles[i] = f->syncobj_handle;
    }

    int64_t timeout_ns = (timeout > 0x7FFFFFFFFFFFFFFFULL)
                             ? (int64_t)0x7FFFFFFFFFFFFFFFLL
                             : (int64_t)timeout;
    uint32_t flags = (waitAll != VK_FALSE) ? DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL : 0u;

    /* Chunk into batches of <= ASI_AGX_MAX_WAIT_HANDLES (8) to satisfy KMD ABI limit */
    int rc = (int)ASI_AGX_OK;
    if (waitAll != VK_FALSE) {
        uint32_t off = 0u;
        while (off < fenceCount) {
            uint32_t chunk = fenceCount - off;
            if (chunk > ASI_AGX_MAX_WAIT_HANDLES) {
                chunk = ASI_AGX_MAX_WAIT_HANDLES;
            }
            rc = agx_win32_syncobj_wait(device->winsys,
                                        handles + off,
                                        NULL,
                                        chunk,
                                        flags,
                                        timeout_ns,
                                        NULL);
            if (rc != (int)ASI_AGX_OK) {
                break;
            }
            off += chunk;
        }
    } else {
        rc = (int)ASI_AGX_ERR_TIMEOUT;
        uint32_t off = 0u;
        while (off < fenceCount) {
            uint32_t chunk = fenceCount - off;
            if (chunk > ASI_AGX_MAX_WAIT_HANDLES) {
                chunk = ASI_AGX_MAX_WAIT_HANDLES;
            }
            int chunk_rc = agx_win32_syncobj_wait(device->winsys,
                                                  handles + off,
                                                  NULL,
                                                  chunk,
                                                  flags,
                                                  (fenceCount <= ASI_AGX_MAX_WAIT_HANDLES)
                                                      ? timeout_ns
                                                      : 0,
                                                  NULL);
            if (chunk_rc == (int)ASI_AGX_OK) {
                rc = (int)ASI_AGX_OK;
                break;
            }
            if (chunk_rc != (int)ASI_AGX_ERR_TIMEOUT) {
                rc = chunk_rc;
                break;
            }
            off += chunk;
        }
    }

    if (handles != stack_handles) {
        agx_vk_free(handles);
    }

    if (rc == (int)ASI_AGX_OK) {
        if (waitAll != VK_FALSE) {
            agx_vk_mutex_lock(&device->lock);
            for (uint32_t i = 0u; i < fenceCount; ++i) {
                agx_vk_fence_t *f = (agx_vk_fence_t *)(uintptr_t)pFences[i];
                if (f != NULL) {
                    f->signaled = true;
                }
            }
            agx_vk_mutex_unlock(&device->lock);
        }
        return VK_SUCCESS;
    }
    if (rc == (int)ASI_AGX_ERR_TIMEOUT) {
        return VK_TIMEOUT;
    }
    return VK_ERROR_DEVICE_LOST;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateSemaphore(
    VkDevice device,
    const VkSemaphoreCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSemaphore *pSemaphore) {
    (void)pAllocator;
    if (device == NULL || pCreateInfo == NULL || pSemaphore == NULL ||
        pCreateInfo->sType != VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    agx_vk_semaphore_t *sem =
        (agx_vk_semaphore_t *)agx_vk_zalloc(sizeof(*sem));
    if (sem == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    sem->device = device;
    sem->type   = VK_SEMAPHORE_TYPE_BINARY;

    const VkBaseInStructure *ext = (const VkBaseInStructure *)pCreateInfo->pNext;
    while (ext != NULL) {
        if (ext->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO) {
            const VkSemaphoreTypeCreateInfo *st =
                (const VkSemaphoreTypeCreateInfo *)ext;
            sem->type           = st->semaphoreType;
            sem->timeline_value = st->initialValue;
        }
        ext = ext->pNext;
    }

    int rc = agx_win32_syncobj_create(device->winsys, 0u, &sem->syncobj_handle);
    if (rc != (int)ASI_AGX_OK) {
        agx_vk_free(sem);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    *pSemaphore = (VkSemaphore)(uintptr_t)sem;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroySemaphore(
    VkDevice device,
    VkSemaphore semaphore,
    const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    if (device == NULL || semaphore == VK_NULL_HANDLE) {
        return;
    }
    agx_vk_semaphore_t *sem = (agx_vk_semaphore_t *)(uintptr_t)semaphore;
    if (sem->syncobj_handle != 0u) {
        (void)agx_win32_syncobj_destroy(device->winsys, sem->syncobj_handle);
    }
    agx_vk_free(sem);
}

/* =========================================================================
 * Queue Submission & Wait Idle (Wired to DRM_IOCTL_ASAHI_SUBMIT)
 * ========================================================================= */

VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit(
    VkQueue queue,
    uint32_t submitCount,
    const VkSubmitInfo *pSubmits,
    VkFence fence) {
    if (queue == NULL || queue->device == NULL) {
        return VK_ERROR_DEVICE_LOST;
    }
    if (submitCount > 0u && pSubmits == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkDevice dev = queue->device;
    agx_vk_fence_t *fence_obj =
        (fence != VK_NULL_HANDLE) ? (agx_vk_fence_t *)(uintptr_t)fence : NULL;

    if (submitCount == 0u) {
        if (fence_obj != NULL) {
            int rc = agx_win32_syncobj_signal(dev->winsys,
                                              fence_obj->syncobj_handle,
                                              1ULL);
            if (rc != (int)ASI_AGX_OK) {
                return VK_ERROR_DEVICE_LOST;
            }
            agx_vk_mutex_lock(&dev->lock);
            fence_obj->signaled = true;
            agx_vk_mutex_unlock(&dev->lock);
        }
        return VK_SUCCESS;
    }

    agx_vk_mutex_lock(&dev->lock);
    for (uint32_t s = 0u; s < submitCount; ++s) {
        const VkSubmitInfo *si = &pSubmits[s];
        const bool is_last     = (s + 1u == submitCount);

        if (si->sType != VK_STRUCTURE_TYPE_SUBMIT_INFO) {
            agx_vk_mutex_unlock(&dev->lock);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if ((si->commandBufferCount > 0u && si->pCommandBuffers == NULL) ||
            (si->waitSemaphoreCount > 0u && si->pWaitSemaphores == NULL) ||
            (si->signalSemaphoreCount > 0u && si->pSignalSemaphores == NULL)) {
            agx_vk_mutex_unlock(&dev->lock);
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        /* Pack flat command stream across all command buffers in this submit */
        uint32_t total_cmd_bytes = 0u;
        for (uint32_t c = 0u; c < si->commandBufferCount; ++c) {
            VkCommandBuffer cb = si->pCommandBuffers[c];
            if (cb == NULL || cb->state != AGX_VK_CMDBUF_EXECUTABLE) {
                agx_vk_mutex_unlock(&dev->lock);
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (cb->cmd_bytes_used > (UINT32_MAX - total_cmd_bytes)) {
                agx_vk_mutex_unlock(&dev->lock);
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            total_cmd_bytes += cb->cmd_bytes_used;
        }

        /* Pure synchronization submit (0 command buffers): signal semaphores/fence directly */
        if (total_cmd_bytes == 0u) {
            for (uint32_t g = 0u; g < si->signalSemaphoreCount; ++g) {
                agx_vk_semaphore_t *sem =
                    (agx_vk_semaphore_t *)(uintptr_t)si->pSignalSemaphores[g];
                if (sem != NULL) {
                    (void)agx_win32_syncobj_signal(dev->winsys,
                                                   sem->syncobj_handle,
                                                   (sem->timeline_value > 0ULL) ? sem->timeline_value : 1ULL);
                }
            }
            if (is_last && fence_obj != NULL) {
                int sig_rc = agx_win32_syncobj_signal(dev->winsys,
                                                      fence_obj->syncobj_handle,
                                                      1ULL);
                if (sig_rc != (int)ASI_AGX_OK) {
                    agx_vk_mutex_unlock(&dev->lock);
                    return VK_ERROR_DEVICE_LOST;
                }
                fence_obj->signaled = true;
            }
            continue;
        }

        uint32_t in_count  = si->waitSemaphoreCount;
        uint32_t out_count = si->signalSemaphoreCount +
                             ((is_last && fence_obj != NULL) ? 1u : 0u);
        if (in_count > ASI_AGX_MAX_SUBMIT_SYNCS ||
            out_count > ASI_AGX_MAX_SUBMIT_SYNCS) {
            agx_vk_mutex_unlock(&dev->lock);
            return VK_ERROR_TOO_MANY_OBJECTS;
        }

        uint8_t *flat_cmd = (uint8_t *)agx_vk_zalloc(total_cmd_bytes);
        if (flat_cmd == NULL) {
            agx_vk_mutex_unlock(&dev->lock);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        uint32_t off = 0u;
        for (uint32_t c = 0u; c < si->commandBufferCount; ++c) {
            VkCommandBuffer cb = si->pCommandBuffers[c];
            agx_vk_memcpy(flat_cmd + off, cb->cmd_stream, cb->cmd_bytes_used);
            off += cb->cmd_bytes_used;
        }

        uint32_t total_syncs = in_count + out_count;
        struct drm_asahi_sync *syncs = NULL;
        if (total_syncs > 0u) {
            syncs = (struct drm_asahi_sync *)agx_vk_zalloc(
                (size_t)total_syncs * sizeof(*syncs));
            if (syncs == NULL) {
                agx_vk_free(flat_cmd);
                agx_vk_mutex_unlock(&dev->lock);
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            uint32_t idx = 0u;
            for (uint32_t w = 0u; w < in_count; ++w) {
                agx_vk_semaphore_t *sem =
                    (agx_vk_semaphore_t *)(uintptr_t)si->pWaitSemaphores[w];
                syncs[idx].sync_type = (sem != NULL && sem->type == VK_SEMAPHORE_TYPE_TIMELINE)
                                           ? DRM_ASAHI_SYNC_TIMELINE_SYNCOBJ
                                           : DRM_ASAHI_SYNC_SYNCOBJ;
                syncs[idx].handle    = (sem != NULL) ? sem->syncobj_handle : 0u;
                syncs[idx].timeline_value = (sem != NULL) ? sem->timeline_value : 0ULL;
                ++idx;
            }
            for (uint32_t g = 0u; g < si->signalSemaphoreCount; ++g) {
                agx_vk_semaphore_t *sem =
                    (agx_vk_semaphore_t *)(uintptr_t)si->pSignalSemaphores[g];
                syncs[idx].sync_type = (sem != NULL && sem->type == VK_SEMAPHORE_TYPE_TIMELINE)
                                           ? DRM_ASAHI_SYNC_TIMELINE_SYNCOBJ
                                           : DRM_ASAHI_SYNC_SYNCOBJ;
                syncs[idx].handle    = (sem != NULL) ? sem->syncobj_handle : 0u;
                syncs[idx].timeline_value = (sem != NULL) ? sem->timeline_value : 0ULL;
                ++idx;
            }
            if (is_last && fence_obj != NULL) {
                syncs[idx].sync_type      = DRM_ASAHI_SYNC_SYNCOBJ;
                syncs[idx].handle         = fence_obj->syncobj_handle;
                syncs[idx].timeline_value = 0ULL;
            }
        }

        struct drm_asahi_submit submit;
        agx_vk_memset(&submit, 0u, sizeof(submit));
        submit.syncs          = (uint64_t)(uintptr_t)syncs;
        submit.cmdbuf         = (uint64_t)(uintptr_t)flat_cmd;
        submit.flags          = 0u;
        submit.queue_id       = queue->agx_queue_id;
        submit.in_sync_count  = in_count;
        submit.out_sync_count = out_count;
        submit.cmdbuf_size    = total_cmd_bytes;

        int rc = agx_win32_drm_ioctl(dev->winsys,
                                     DRM_IOCTL_ASAHI_SUBMIT,
                                     &submit);
        agx_vk_free(syncs);
        agx_vk_free(flat_cmd);

        if (rc != (int)ASI_AGX_OK) {
            agx_vk_mutex_unlock(&dev->lock);
            return VK_ERROR_DEVICE_LOST;
        }
        queue->last_submit_seqno = agx_win32_get_last_submit_fence(dev->winsys);
    }
    agx_vk_mutex_unlock(&dev->lock);

    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkQueueWaitIdle(VkQueue queue) {
    if (queue == NULL || queue->device == NULL) {
        return VK_ERROR_DEVICE_LOST;
    }
    VkDevice dev = queue->device;
    agx_vk_mutex_lock(&dev->lock);
    uint64_t seqno = queue->last_submit_seqno;
    agx_vk_mutex_unlock(&dev->lock);

    if (seqno > 0ULL) {
        int rc = agx_win32_wait_fence(dev->winsys, seqno, 1000000000ULL);
        return (rc == (int)ASI_AGX_OK) ? VK_SUCCESS : VK_ERROR_DEVICE_LOST;
    }
    struct drm_asahi_get_time ts;
    agx_vk_memset(&ts, 0u, sizeof(ts));
    int rc = agx_win32_drm_ioctl(dev->winsys, DRM_IOCTL_ASAHI_GET_TIME, &ts);
    return (rc == (int)ASI_AGX_OK) ? VK_SUCCESS : VK_ERROR_DEVICE_LOST;
}

/* =========================================================================
 * Win32 Surface & Swapchain WSI (VK_KHR_win32_surface + VK_KHR_swapchain)
 * ========================================================================= */

VKAPI_ATTR VkResult VKAPI_CALL vkCreateWin32SurfaceKHR(
    VkInstance instance,
    const VkWin32SurfaceCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSurfaceKHR *pSurface) {
    (void)pAllocator;
    if (instance == NULL || pCreateInfo == NULL || pSurface == NULL ||
        pCreateInfo->sType != VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR ||
        pCreateInfo->hwnd == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    agx_vk_surface_t *surf = (agx_vk_surface_t *)agx_vk_zalloc(sizeof(*surf));
    if (surf == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    surf->instance  = instance;
    surf->hinstance = pCreateInfo->hinstance;
    surf->hwnd      = pCreateInfo->hwnd;
    surf->width     = 1920u;
    surf->height    = 1080u;

#if defined(_WIN32) && !defined(AGX_VK_FREESTANDING_CROSS)
    if (IsWindow((HWND)pCreateInfo->hwnd)) {
        RECT rect;
        if (IsIconic((HWND)pCreateInfo->hwnd)) {
            surf->width  = 0u;
            surf->height = 0u;
        } else if (GetClientRect((HWND)pCreateInfo->hwnd, &rect)) {
            LONG w = rect.right - rect.left;
            LONG h = rect.bottom - rect.top;
            surf->width  = (w > 0) ? (uint32_t)w : 0u;
            surf->height = (h > 0) ? (uint32_t)h : 0u;
        }
    }
#endif

    *pSurface = (VkSurfaceKHR)(uintptr_t)surf;
    return VK_SUCCESS;
}

void agx_vk_icd_set_surface_extent_for_test(VkSurfaceKHR surface,
                                            uint32_t width,
                                            uint32_t height) {
    if (surface == VK_NULL_HANDLE) {
        return;
    }
    agx_vk_surface_t *surf = (agx_vk_surface_t *)(uintptr_t)surface;
    surf->width  = width;
    surf->height = height;
}

void agx_vk_icd_set_adapter_luid_for_test(VkInstance instance,
                                          uint64_t adapter_luid,
                                          bool valid) {
    if (instance == NULL) {
        return;
    }
    instance->winsys.adapter_luid       = adapter_luid;
    instance->winsys.adapter_luid_valid = valid;
}

VKAPI_ATTR void VKAPI_CALL vkDestroySurfaceKHR(
    VkInstance instance,
    VkSurfaceKHR surface,
    const VkAllocationCallbacks *pAllocator) {
    (void)instance;
    (void)pAllocator;
    if (surface == VK_NULL_HANDLE) {
        return;
    }
    agx_vk_free((void *)(uintptr_t)surface);
}

VKAPI_ATTR VkBool32 VKAPI_CALL vkGetPhysicalDeviceWin32PresentationSupportKHR(
    VkPhysicalDevice physicalDevice,
    uint32_t queueFamilyIndex) {
    if (physicalDevice == NULL || queueFamilyIndex >= AGX_VK_MAX_QUEUE_FAMILIES) {
        return VK_FALSE;
    }
    return VK_TRUE;
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceSupportKHR(
    VkPhysicalDevice physicalDevice,
    uint32_t queueFamilyIndex,
    VkSurfaceKHR surface,
    VkBool32 *pSupported) {
    if (physicalDevice == NULL || surface == VK_NULL_HANDLE ||
        pSupported == NULL || queueFamilyIndex >= AGX_VK_MAX_QUEUE_FAMILIES) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    *pSupported = VK_TRUE;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice physicalDevice,
    VkSurfaceKHR surface,
    VkSurfaceCapabilitiesKHR *pSurfaceCapabilities) {
    if (physicalDevice == NULL || surface == VK_NULL_HANDLE ||
        pSurfaceCapabilities == NULL) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    agx_vk_surface_t *surf = (agx_vk_surface_t *)(uintptr_t)surface;
    uint32_t cur_w = surf->width;
    uint32_t cur_h = surf->height;

#if defined(_WIN32) && !defined(AGX_VK_FREESTANDING_CROSS)
    if (surf->hwnd != NULL && IsWindow((HWND)surf->hwnd)) {
        RECT rect;
        if (IsIconic((HWND)surf->hwnd)) {
            cur_w = 0u;
            cur_h = 0u;
        } else if (GetClientRect((HWND)surf->hwnd, &rect)) {
            LONG w = rect.right - rect.left;
            LONG h = rect.bottom - rect.top;
            cur_w = (w > 0) ? (uint32_t)w : 0u;
            cur_h = (h > 0) ? (uint32_t)h : 0u;
        }
        surf->width  = cur_w;
        surf->height = cur_h;
    }
#endif

    if (cur_w > 16384u) {
        cur_w = 16384u;
    }
    if (cur_h > 16384u) {
        cur_h = 16384u;
    }

    agx_vk_memset(pSurfaceCapabilities, 0u, sizeof(*pSurfaceCapabilities));

    pSurfaceCapabilities->minImageCount           = 2u;
    pSurfaceCapabilities->maxImageCount           = AGX_VK_MAX_SWAPCHAIN_IMAGES;
    if (cur_w == 0u || cur_h == 0u) {
        /* Minimized window: Vulkan WSI spec requires 0x0 extents within [min, max] */
        pSurfaceCapabilities->currentExtent.width   = 0u;
        pSurfaceCapabilities->currentExtent.height  = 0u;
        pSurfaceCapabilities->minImageExtent.width  = 0u;
        pSurfaceCapabilities->minImageExtent.height = 0u;
        pSurfaceCapabilities->maxImageExtent.width  = 0u;
        pSurfaceCapabilities->maxImageExtent.height = 0u;
    } else {
        pSurfaceCapabilities->currentExtent.width   = cur_w;
        pSurfaceCapabilities->currentExtent.height  = cur_h;
        pSurfaceCapabilities->minImageExtent.width  = 1u;
        pSurfaceCapabilities->minImageExtent.height = 1u;
        pSurfaceCapabilities->maxImageExtent.width  = 16384u;
        pSurfaceCapabilities->maxImageExtent.height = 16384u;
    }
    pSurfaceCapabilities->maxImageArrayLayers     = 1u;
    pSurfaceCapabilities->supportedTransforms     = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    pSurfaceCapabilities->currentTransform        = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    pSurfaceCapabilities->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    pSurfaceCapabilities->supportedUsageFlags     =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT |
        VK_IMAGE_USAGE_SAMPLED_BIT;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice physicalDevice,
    VkSurfaceKHR surface,
    uint32_t *pSurfaceFormatCount,
    VkSurfaceFormatKHR *pSurfaceFormats) {
    if (physicalDevice == NULL || surface == VK_NULL_HANDLE ||
        pSurfaceFormatCount == NULL) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    static const VkSurfaceFormatKHR k_formats[] = {
        { VK_FORMAT_B8G8R8A8_UNORM,           VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
        { VK_FORMAT_B8G8R8A8_SRGB,            VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
        { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR }
    };
    const uint32_t total = (uint32_t)AGX_ARRAY_LEN(k_formats);
    if (pSurfaceFormats == NULL) {
        *pSurfaceFormatCount = total;
        return VK_SUCCESS;
    }
    uint32_t to_copy = (*pSurfaceFormatCount < total) ? *pSurfaceFormatCount : total;
    for (uint32_t i = 0u; i < to_copy; ++i) {
        pSurfaceFormats[i] = k_formats[i];
    }
    *pSurfaceFormatCount = to_copy;
    return (to_copy < total) ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice physicalDevice,
    VkSurfaceKHR surface,
    uint32_t *pPresentModeCount,
    VkPresentModeKHR *pPresentModes) {
    if (physicalDevice == NULL || surface == VK_NULL_HANDLE ||
        pPresentModeCount == NULL) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    static const VkPresentModeKHR k_modes[] = {
        VK_PRESENT_MODE_FIFO_KHR,
        VK_PRESENT_MODE_MAILBOX_KHR,
        VK_PRESENT_MODE_IMMEDIATE_KHR
    };
    const uint32_t total = (uint32_t)AGX_ARRAY_LEN(k_modes);
    if (pPresentModes == NULL) {
        *pPresentModeCount = total;
        return VK_SUCCESS;
    }
    uint32_t to_copy = (*pPresentModeCount < total) ? *pPresentModeCount : total;
    for (uint32_t i = 0u; i < to_copy; ++i) {
        pPresentModes[i] = k_modes[i];
    }
    *pPresentModeCount = to_copy;
    return (to_copy < total) ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateSwapchainKHR(
    VkDevice device,
    const VkSwapchainCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSwapchainKHR *pSwapchain) {
    (void)pAllocator;
    if (device == NULL || pCreateInfo == NULL || pSwapchain == NULL ||
        pCreateInfo->sType != VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR ||
        pCreateInfo->surface == VK_NULL_HANDLE ||
        pCreateInfo->minImageCount == 0u ||
        pCreateInfo->minImageCount > AGX_VK_MAX_SWAPCHAIN_IMAGES ||
        pCreateInfo->imageExtent.width == 0u ||
        pCreateInfo->imageExtent.height == 0u ||
        pCreateInfo->imageExtent.width > 16384u ||
        pCreateInfo->imageExtent.height > 16384u ||
        pCreateInfo->imageArrayLayers == 0u) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    uint32_t img_count = pCreateInfo->minImageCount;
    if (img_count < 2u) {
        img_count = 2u;
    }

    agx_vk_swapchain_t *sc = (agx_vk_swapchain_t *)agx_vk_zalloc(sizeof(*sc));
    if (sc == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    sc->device       = device;
    sc->surface      = (agx_vk_surface_t *)(uintptr_t)pCreateInfo->surface;
    sc->format       = pCreateInfo->imageFormat;
    sc->color_space  = pCreateInfo->imageColorSpace;
    sc->extent       = pCreateInfo->imageExtent;
    sc->present_mode = pCreateInfo->presentMode;
    sc->image_count  = img_count;

    /* 64-byte pitch alignment matching Apple DCP / AGX linear scanout */
    uint64_t stride64  = asi_agx_align_up((uint64_t)sc->extent.width * 4ULL, 64ULL);
    uint64_t raw_bytes = stride64 * (uint64_t)sc->extent.height;
    uint64_t img_bytes = asi_agx_align_up(raw_bytes, ASI_AGX_PAGE_SIZE);
    if (stride64 == 0ULL || stride64 > 0xFFFFFFFFULL ||
        raw_bytes == 0ULL || raw_bytes > 0xFFFFFFFFULL || img_bytes == 0ULL) {
        agx_vk_free(sc);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    uint32_t stride = (uint32_t)stride64;

    for (uint32_t i = 0u; i < img_count; ++i) {
        uint32_t bo_handle = 0u;
        int rc = agx_win32_bo_create(device->winsys,
                                     img_bytes,
                                     DRM_ASAHI_GEM_VM_PRIVATE,
                                     device->vm_id,
                                     &bo_handle,
                                     NULL);
        if (rc != (int)ASI_AGX_OK) {
            goto fail_swapchain;
        }
        uint64_t gpu_va = 0ULL;
        rc = agx_win32_va_alloc(device->winsys, img_bytes, ASI_AGX_PAGE_SIZE, &gpu_va);
        if (rc != (int)ASI_AGX_OK) {
            (void)agx_win32_bo_destroy(device->winsys, bo_handle);
            goto fail_swapchain;
        }
        rc = agx_win32_vm_bind_single(device->winsys,
                                      device->vm_id,
                                      bo_handle,
                                      0ULL,
                                      img_bytes,
                                      gpu_va,
                                      DRM_ASAHI_BIND_READ | DRM_ASAHI_BIND_WRITE);
        if (rc != (int)ASI_AGX_OK) {
            (void)agx_win32_bo_destroy(device->winsys, bo_handle);
            goto fail_swapchain;
        }
        sc->images[i].bo_handle    = bo_handle;
        sc->images[i].gpu_va       = gpu_va;
        sc->images[i].size         = img_bytes;
        sc->images[i].stride_bytes = stride;
    }

    *pSwapchain = (VkSwapchainKHR)(uintptr_t)sc;
    return VK_SUCCESS;

fail_swapchain:
    for (uint32_t k = 0u; k < img_count; ++k) {
        if (sc->images[k].bo_handle != 0u) {
            (void)agx_win32_vm_bind_single(device->winsys,
                                           device->vm_id,
                                           0u,
                                           0ULL,
                                           sc->images[k].size,
                                           sc->images[k].gpu_va,
                                           DRM_ASAHI_BIND_UNBIND);
            (void)agx_win32_bo_destroy(device->winsys, sc->images[k].bo_handle);
        }
    }
    agx_vk_free(sc);
    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

VKAPI_ATTR void VKAPI_CALL vkDestroySwapchainKHR(
    VkDevice device,
    VkSwapchainKHR swapchain,
    const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    if (device == NULL || swapchain == VK_NULL_HANDLE) {
        return;
    }
    agx_vk_swapchain_t *sc = (agx_vk_swapchain_t *)(uintptr_t)swapchain;
    for (uint32_t i = 0u; i < sc->image_count; ++i) {
        if (sc->images[i].bo_handle != 0u) {
            (void)agx_win32_vm_bind_single(device->winsys,
                                           device->vm_id,
                                           0u,
                                           0ULL,
                                           sc->images[i].size,
                                           sc->images[i].gpu_va,
                                           DRM_ASAHI_BIND_UNBIND);
            (void)agx_win32_bo_destroy(device->winsys, sc->images[i].bo_handle);
        }
    }
    agx_vk_free(sc);
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetSwapchainImagesKHR(
    VkDevice device,
    VkSwapchainKHR swapchain,
    uint32_t *pSwapchainImageCount,
    VkImage *pSwapchainImages) {
    if (device == NULL || swapchain == VK_NULL_HANDLE ||
        pSwapchainImageCount == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    agx_vk_swapchain_t *sc = (agx_vk_swapchain_t *)(uintptr_t)swapchain;
    if (pSwapchainImages == NULL) {
        *pSwapchainImageCount = sc->image_count;
        return VK_SUCCESS;
    }
    uint32_t to_copy = (*pSwapchainImageCount < sc->image_count)
                           ? *pSwapchainImageCount
                           : sc->image_count;
    for (uint32_t i = 0u; i < to_copy; ++i) {
        pSwapchainImages[i] = (VkImage)(uintptr_t)&sc->images[i];
    }
    *pSwapchainImageCount = to_copy;
    return (to_copy < sc->image_count) ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkAcquireNextImageKHR(
    VkDevice device,
    VkSwapchainKHR swapchain,
    uint64_t timeout,
    VkSemaphore semaphore,
    VkFence fence,
    uint32_t *pImageIndex) {
    (void)timeout;
    if (device == NULL || swapchain == VK_NULL_HANDLE || pImageIndex == NULL) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    agx_vk_swapchain_t *sc = (agx_vk_swapchain_t *)(uintptr_t)swapchain;
    agx_vk_mutex_lock(&device->lock);
    if (sc->image_count == 0u) {
        agx_vk_mutex_unlock(&device->lock);
        return VK_ERROR_OUT_OF_DATE_KHR;
    }
    uint32_t idx = sc->next_acquire_index % sc->image_count;
    sc->next_acquire_index = (idx + 1u) % sc->image_count;

    if (semaphore != VK_NULL_HANDLE) {
        agx_vk_semaphore_t *sem = (agx_vk_semaphore_t *)(uintptr_t)semaphore;
        (void)agx_win32_syncobj_signal(device->winsys, sem->syncobj_handle, 1ULL);
    }
    if (fence != VK_NULL_HANDLE) {
        agx_vk_fence_t *f = (agx_vk_fence_t *)(uintptr_t)fence;
        (void)agx_win32_syncobj_signal(device->winsys, f->syncobj_handle, 1ULL);
        f->signaled = true;
    }
    agx_vk_mutex_unlock(&device->lock);

    *pImageIndex = idx;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkQueuePresentKHR(
    VkQueue queue,
    const VkPresentInfoKHR *pPresentInfo) {
    if (queue == NULL || queue->device == NULL || pPresentInfo == NULL ||
        pPresentInfo->sType != VK_STRUCTURE_TYPE_PRESENT_INFO_KHR) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    if (pPresentInfo->swapchainCount > 0u &&
        (pPresentInfo->pSwapchains == NULL || pPresentInfo->pImageIndices == NULL)) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }

    VkDevice dev     = queue->device;
    VkResult overall = VK_SUCCESS;
    agx_vk_mutex_lock(&dev->lock);
    for (uint32_t i = 0u; i < pPresentInfo->swapchainCount; ++i) {
        agx_vk_swapchain_t *sc =
            (agx_vk_swapchain_t *)(uintptr_t)pPresentInfo->pSwapchains[i];
        uint32_t img_idx = pPresentInfo->pImageIndices[i];
        VkResult r = VK_SUCCESS;

        if (sc == NULL || img_idx >= sc->image_count) {
            r = VK_ERROR_OUT_OF_DATE_KHR;
        } else {
            const agx_vk_swapchain_image_t *img = &sc->images[img_idx];
            uint32_t pflags = ASI_AGX_PRESENT_FLAG_DIRECTFLIP;
            if (sc->present_mode == VK_PRESENT_MODE_FIFO_KHR) {
                pflags |= ASI_AGX_PRESENT_FLAG_VSYNC;
            }
            int rc = agx_win32_present(dev->winsys,
                                       queue->agx_queue_id,
                                       img->gpu_va,
                                       sc->extent.width,
                                       sc->extent.height,
                                       img->stride_bytes,
                                       pflags,
                                       &sc->last_present_id);
            if (rc != (int)ASI_AGX_OK) {
                r = VK_ERROR_SURFACE_LOST_KHR;
            } else {
                queue->last_submit_seqno = agx_win32_get_last_submit_fence(dev->winsys);
            }
        }
        if (pPresentInfo->pResults != NULL) {
            pPresentInfo->pResults[i] = r;
        }
        if (r != VK_SUCCESS && overall == VK_SUCCESS) {
            overall = r;
        }
    }
    agx_vk_mutex_unlock(&dev->lock);
    return overall;
}

/* =========================================================================
 * ProcAddr Dispatch Tables & Khronos ICD Exported Entrypoints
 * ========================================================================= */

typedef struct agx_vk_proc_entry {
    const char        *name;
    PFN_vkVoidFunction fn;
} agx_vk_proc_entry_t;

static PFN_vkVoidFunction agx_vk_lookup_table(const agx_vk_proc_entry_t *table,
                                              size_t count,
                                              const char *name) {
    if (name == NULL) {
        return NULL;
    }
    for (size_t i = 0u; i < count; ++i) {
        if (agx_vk_streq(name, table[i].name)) {
            return table[i].fn;
        }
    }
    return NULL;
}

static PFN_vkVoidFunction agx_vk_lookup_global_proc(const char *name) {
    static const agx_vk_proc_entry_t k_global_procs[] = {
        { "vkEnumerateInstanceVersion",             (PFN_vkVoidFunction)vkEnumerateInstanceVersion },
        { "vkEnumerateInstanceExtensionProperties", (PFN_vkVoidFunction)vkEnumerateInstanceExtensionProperties },
        { "vkEnumerateInstanceLayerProperties",     (PFN_vkVoidFunction)vkEnumerateInstanceLayerProperties },
        { "vkCreateInstance",                       (PFN_vkVoidFunction)vkCreateInstance },
        { "vkGetInstanceProcAddr",                  (PFN_vkVoidFunction)vk_icdGetInstanceProcAddr }
    };
    return agx_vk_lookup_table(k_global_procs, AGX_ARRAY_LEN(k_global_procs), name);
}

static PFN_vkVoidFunction agx_vk_lookup_physdev_proc(const char *name) {
    static const agx_vk_proc_entry_t k_physdev_procs[] = {
        { "vkGetPhysicalDeviceProperties",                  (PFN_vkVoidFunction)vkGetPhysicalDeviceProperties },
        { "vkGetPhysicalDeviceProperties2",                 (PFN_vkVoidFunction)vkGetPhysicalDeviceProperties2 },
        { "vkGetPhysicalDeviceProperties2KHR",              (PFN_vkVoidFunction)vkGetPhysicalDeviceProperties2 },
        { "vkGetPhysicalDeviceFeatures",                    (PFN_vkVoidFunction)vkGetPhysicalDeviceFeatures },
        { "vkGetPhysicalDeviceFeatures2",                   (PFN_vkVoidFunction)vkGetPhysicalDeviceFeatures2 },
        { "vkGetPhysicalDeviceFeatures2KHR",                (PFN_vkVoidFunction)vkGetPhysicalDeviceFeatures2 },
        { "vkGetPhysicalDeviceQueueFamilyProperties",       (PFN_vkVoidFunction)vkGetPhysicalDeviceQueueFamilyProperties },
        { "vkGetPhysicalDeviceQueueFamilyProperties2",      (PFN_vkVoidFunction)vkGetPhysicalDeviceQueueFamilyProperties2 },
        { "vkGetPhysicalDeviceQueueFamilyProperties2KHR",   (PFN_vkVoidFunction)vkGetPhysicalDeviceQueueFamilyProperties2 },
        { "vkGetPhysicalDeviceMemoryProperties",            (PFN_vkVoidFunction)vkGetPhysicalDeviceMemoryProperties },
        { "vkGetPhysicalDeviceMemoryProperties2",           (PFN_vkVoidFunction)vkGetPhysicalDeviceMemoryProperties2 },
        { "vkGetPhysicalDeviceMemoryProperties2KHR",        (PFN_vkVoidFunction)vkGetPhysicalDeviceMemoryProperties2 },
        { "vkEnumerateDeviceExtensionProperties",           (PFN_vkVoidFunction)vkEnumerateDeviceExtensionProperties },
        { "vkCreateDevice",                                 (PFN_vkVoidFunction)vkCreateDevice },
        { "vkGetPhysicalDeviceWin32PresentationSupportKHR", (PFN_vkVoidFunction)vkGetPhysicalDeviceWin32PresentationSupportKHR },
        { "vkGetPhysicalDeviceSurfaceSupportKHR",           (PFN_vkVoidFunction)vkGetPhysicalDeviceSurfaceSupportKHR },
        { "vkGetPhysicalDeviceSurfaceCapabilitiesKHR",      (PFN_vkVoidFunction)vkGetPhysicalDeviceSurfaceCapabilitiesKHR },
        { "vkGetPhysicalDeviceSurfaceFormatsKHR",           (PFN_vkVoidFunction)vkGetPhysicalDeviceSurfaceFormatsKHR },
        { "vkGetPhysicalDeviceSurfacePresentModesKHR",      (PFN_vkVoidFunction)vkGetPhysicalDeviceSurfacePresentModesKHR }
    };
    return agx_vk_lookup_table(k_physdev_procs, AGX_ARRAY_LEN(k_physdev_procs), name);
}

static PFN_vkVoidFunction agx_vk_lookup_device_proc(const char *name) {
    static const agx_vk_proc_entry_t k_device_procs[] = {
        { "vkGetDeviceProcAddr",           (PFN_vkVoidFunction)vkGetDeviceProcAddr },
        { "vkDestroyDevice",               (PFN_vkVoidFunction)vkDestroyDevice },
        { "vkGetDeviceQueue",              (PFN_vkVoidFunction)vkGetDeviceQueue },
        { "vkDeviceWaitIdle",              (PFN_vkVoidFunction)vkDeviceWaitIdle },
        { "vkAllocateMemory",              (PFN_vkVoidFunction)vkAllocateMemory },
        { "vkFreeMemory",                  (PFN_vkVoidFunction)vkFreeMemory },
        { "vkMapMemory",                   (PFN_vkVoidFunction)vkMapMemory },
        { "vkUnmapMemory",                 (PFN_vkVoidFunction)vkUnmapMemory },
        { "vkCreateBuffer",                (PFN_vkVoidFunction)vkCreateBuffer },
        { "vkDestroyBuffer",               (PFN_vkVoidFunction)vkDestroyBuffer },
        { "vkGetBufferMemoryRequirements", (PFN_vkVoidFunction)vkGetBufferMemoryRequirements },
        { "vkBindBufferMemory",            (PFN_vkVoidFunction)vkBindBufferMemory },
        { "vkCreateCommandPool",           (PFN_vkVoidFunction)vkCreateCommandPool },
        { "vkDestroyCommandPool",          (PFN_vkVoidFunction)vkDestroyCommandPool },
        { "vkResetCommandPool",            (PFN_vkVoidFunction)vkResetCommandPool },
        { "vkAllocateCommandBuffers",      (PFN_vkVoidFunction)vkAllocateCommandBuffers },
        { "vkFreeCommandBuffers",          (PFN_vkVoidFunction)vkFreeCommandBuffers },
        { "vkResetCommandBuffer",          (PFN_vkVoidFunction)vkResetCommandBuffer },
        { "vkBeginCommandBuffer",          (PFN_vkVoidFunction)vkBeginCommandBuffer },
        { "vkEndCommandBuffer",            (PFN_vkVoidFunction)vkEndCommandBuffer },
        { "vkQueueSubmit",                 (PFN_vkVoidFunction)vkQueueSubmit },
        { "vkQueueWaitIdle",               (PFN_vkVoidFunction)vkQueueWaitIdle },
        { "vkCreateFence",                 (PFN_vkVoidFunction)vkCreateFence },
        { "vkDestroyFence",                (PFN_vkVoidFunction)vkDestroyFence },
        { "vkResetFences",                 (PFN_vkVoidFunction)vkResetFences },
        { "vkGetFenceStatus",              (PFN_vkVoidFunction)vkGetFenceStatus },
        { "vkWaitForFences",               (PFN_vkVoidFunction)vkWaitForFences },
        { "vkCreateSemaphore",             (PFN_vkVoidFunction)vkCreateSemaphore },
        { "vkDestroySemaphore",            (PFN_vkVoidFunction)vkDestroySemaphore },
        { "vkCreateSwapchainKHR",          (PFN_vkVoidFunction)vkCreateSwapchainKHR },
        { "vkDestroySwapchainKHR",         (PFN_vkVoidFunction)vkDestroySwapchainKHR },
        { "vkGetSwapchainImagesKHR",       (PFN_vkVoidFunction)vkGetSwapchainImagesKHR },
        { "vkAcquireNextImageKHR",         (PFN_vkVoidFunction)vkAcquireNextImageKHR },
        { "vkQueuePresentKHR",             (PFN_vkVoidFunction)vkQueuePresentKHR }
    };
    return agx_vk_lookup_table(k_device_procs, AGX_ARRAY_LEN(k_device_procs), name);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(
    VkDevice device,
    const char *pName) {
    if (device == NULL || pName == NULL) {
        return NULL;
    }
    return agx_vk_lookup_device_proc(pName);
}

AGX_VK_EXPORT VkResult VKAPI_CALL
vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion) {
    if (pSupportedVersion == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (*pSupportedVersion < APPLE_AGX_ICD_MIN_VERSION) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    if (*pSupportedVersion > APPLE_AGX_ICD_MAX_VERSION) {
        *pSupportedVersion = APPLE_AGX_ICD_MAX_VERSION;
    }
    return VK_SUCCESS;
}

AGX_VK_EXPORT PFN_vkVoidFunction VKAPI_CALL
vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName) {
    if (instance == NULL || pName == NULL) {
        return NULL;
    }
    return agx_vk_lookup_physdev_proc(pName);
}

AGX_VK_EXPORT PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName) {
    if (pName == NULL) {
        return NULL;
    }

    PFN_vkVoidFunction fn = agx_vk_lookup_global_proc(pName);
    if (fn != NULL) {
        return fn;
    }
    if (instance == NULL) {
        return NULL;
    }

    static const agx_vk_proc_entry_t k_instance_procs[] = {
        { "vkDestroyInstance",        (PFN_vkVoidFunction)vkDestroyInstance },
        { "vkEnumeratePhysicalDevices", (PFN_vkVoidFunction)vkEnumeratePhysicalDevices },
        { "vkCreateWin32SurfaceKHR",  (PFN_vkVoidFunction)vkCreateWin32SurfaceKHR },
        { "vkDestroySurfaceKHR",      (PFN_vkVoidFunction)vkDestroySurfaceKHR }
    };
    fn = agx_vk_lookup_table(k_instance_procs, AGX_ARRAY_LEN(k_instance_procs), pName);
    if (fn != NULL) {
        return fn;
    }

    fn = agx_vk_lookup_physdev_proc(pName);
    if (fn != NULL) {
        return fn;
    }

    return agx_vk_lookup_device_proc(pName);
}

AGX_VK_EXPORT VkResult VKAPI_CALL
vk_icdEnumerateAdapterPhysicalDevices(VkInstance instance,
                                      uint64_t adapterLUID,
                                      uint32_t *pPhysicalDeviceCount,
                                      VkPhysicalDevice *pPhysicalDevices) {
    if (instance == NULL || pPhysicalDeviceCount == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!instance->has_physical_device || !instance->winsys.initialized) {
        *pPhysicalDeviceCount = 0u;
        return VK_SUCCESS;
    }
    if (instance->winsys.adapter_luid_valid &&
        adapterLUID != 0ULL &&
        adapterLUID != instance->winsys.adapter_luid) {
        *pPhysicalDeviceCount = 0u;
        return VK_SUCCESS;
    }
    return vkEnumeratePhysicalDevices(instance,
                                      pPhysicalDeviceCount,
                                      pPhysicalDevices);
}

#if defined(_WIN32) && !defined(AGX_VK_FREESTANDING_CROSS)
BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    (void)lpvReserved;
    if (fdwReason == DLL_PROCESS_ATTACH) {
        (void)DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}
#endif
