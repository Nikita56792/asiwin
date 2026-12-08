/* SPDX-License-Identifier: MIT */
/*
 * Apple AGX Windows 11 ARM64 Khronos Vulkan 1.3 ICD Header
 *
 * Self-contained ABI-compatible Khronos Vulkan 1.3 + Win32 WSI + ICD Loader
 * interface (versions 5-7) wired to winsys/agx_device_win32.
 *
 * Compiles with zero external Vulkan SDK or WDK dependencies on:
 *  - MSVC ARM64 (AppleAgxVkIcd.vcxproj, /W4 /WX, kernel32.lib;gdi32.lib)
 *  - clang --target=aarch64-pc-windows-msvc -ffreestanding -Wall -Wextra -Werror
 *  - macOS/Linux host (ASan + UBSan test suite)
 */

#ifndef APPLE_AGX_VK_ICD_H_
#define APPLE_AGX_VK_ICD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../winsys/agx_device_win32.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Calling Convention & Symbol Export Macros (Khronos vk_platform.h ABI)
 * ========================================================================= */

#if defined(_WIN32)
#define VKAPI_ATTR
#define VKAPI_CALL     __stdcall
#define VKAPI_PTR      VKAPI_CALL
#define AGX_VK_EXPORT  __declspec(dllexport)
#else
#define VKAPI_ATTR
#define VKAPI_CALL
#define VKAPI_PTR
#define AGX_VK_EXPORT  __attribute__((visibility("default")))
#endif

/* =========================================================================
 * Core Vulkan 1.3 Primitive Types, Version Macros & Loader Magic
 * ========================================================================= */

typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef uint64_t VkDeviceSize;
typedef uint64_t VkDeviceAddress;
typedef uint32_t VkSampleMask;

#define VK_TRUE  1u
#define VK_FALSE 0u
#define VK_WHOLE_SIZE (~0ULL)
#define VK_NULL_HANDLE 0

#define VK_MAKE_API_VERSION(variant, major, minor, patch) \
    ((((uint32_t)(variant)) << 29u) | (((uint32_t)(major)) << 22u) | \
     (((uint32_t)(minor)) << 12u) | ((uint32_t)(patch)))

#define VK_API_VERSION_MAJOR(v) (((uint32_t)(v) >> 22u) & 0x7Fu)
#define VK_API_VERSION_MINOR(v) (((uint32_t)(v) >> 12u) & 0x3FFu)
#define VK_API_VERSION_PATCH(v) ((uint32_t)(v) & 0xFFFu)

#define VK_API_VERSION_1_0      VK_MAKE_API_VERSION(0u, 1u, 0u, 0u)
#define VK_API_VERSION_1_1      VK_MAKE_API_VERSION(0u, 1u, 1u, 0u)
#define VK_API_VERSION_1_2      VK_MAKE_API_VERSION(0u, 1u, 2u, 0u)
#define VK_API_VERSION_1_3      VK_MAKE_API_VERSION(0u, 1u, 3u, 0u)
#define APPLE_AGX_VK_API_VERSION VK_MAKE_API_VERSION(0u, 1u, 3u, 295u)
#define APPLE_AGX_VK_DRIVER_VERSION VK_MAKE_API_VERSION(0u, 24u, 3u, 0u)
#define APPLE_VENDOR_ID         0x106Bu

/* Khronos Loader ICD interface versions supported by this DLL */
#define APPLE_AGX_ICD_MIN_VERSION 5u
#define APPLE_AGX_ICD_MAX_VERSION 7u

/* Mandatory first field of every dispatchable Vulkan handle (vk_icd.h) */
#define ICD_LOADER_MAGIC 0x01CDC0DEu

typedef union VK_LOADER_DATA {
    uintptr_t loaderMagic;
    void     *loaderData;
} VK_LOADER_DATA;

/* Standard Vulkan limits & string sizes */
#define VK_MAX_PHYSICAL_DEVICE_NAME_SIZE 256u
#define VK_UUID_SIZE                     16u
#define VK_LUID_SIZE                     8u
#define VK_MAX_EXTENSION_NAME_SIZE       256u
#define VK_MAX_DESCRIPTION_SIZE          256u
#define VK_MAX_MEMORY_TYPES              32u
#define VK_MAX_MEMORY_HEAPS              16u
#define VK_MAX_DRIVER_NAME_SIZE          256u
#define VK_MAX_DRIVER_INFO_SIZE          256u

/* Dispatchable handles */
typedef struct VkInstance_T       *VkInstance;
typedef struct VkPhysicalDevice_T *VkPhysicalDevice;
typedef struct VkDevice_T         *VkDevice;
typedef struct VkQueue_T          *VkQueue;
typedef struct VkCommandBuffer_T  *VkCommandBuffer;

/* Non-dispatchable handles (64-bit on all architectures per Khronos ABI) */
typedef uint64_t VkDeviceMemory;
typedef uint64_t VkBuffer;
typedef uint64_t VkImage;
typedef uint64_t VkCommandPool;
typedef uint64_t VkFence;
typedef uint64_t VkSemaphore;
typedef uint64_t VkSurfaceKHR;
typedef uint64_t VkSwapchainKHR;

typedef void (VKAPI_PTR *PFN_vkVoidFunction)(void);

/* =========================================================================
 * Vulkan Enums (Exact Khronos Specification Values)
 * ========================================================================= */

typedef enum VkResult {
    VK_SUCCESS                      = 0,
    VK_NOT_READY                    = 1,
    VK_TIMEOUT                      = 2,
    VK_EVENT_SET                    = 3,
    VK_EVENT_RESET                  = 4,
    VK_INCOMPLETE                   = 5,
    VK_ERROR_OUT_OF_HOST_MEMORY     = -1,
    VK_ERROR_OUT_OF_DEVICE_MEMORY   = -2,
    VK_ERROR_INITIALIZATION_FAILED  = -3,
    VK_ERROR_DEVICE_LOST            = -4,
    VK_ERROR_MEMORY_MAP_FAILED      = -5,
    VK_ERROR_LAYER_NOT_PRESENT      = -6,
    VK_ERROR_EXTENSION_NOT_PRESENT  = -7,
    VK_ERROR_FEATURE_NOT_PRESENT    = -8,
    VK_ERROR_INCOMPATIBLE_DRIVER    = -9,
    VK_ERROR_TOO_MANY_OBJECTS       = -10,
    VK_ERROR_FORMAT_NOT_SUPPORTED   = -11,
    VK_ERROR_SURFACE_LOST_KHR       = -1000000000,
    VK_ERROR_OUT_OF_DATE_KHR        = -1000001004
} VkResult;

typedef enum VkStructureType {
    VK_STRUCTURE_TYPE_APPLICATION_INFO                         = 0,
    VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO                     = 1,
    VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO                 = 2,
    VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO                       = 3,
    VK_STRUCTURE_TYPE_SUBMIT_INFO                              = 4,
    VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO                     = 5,
    VK_STRUCTURE_TYPE_FENCE_CREATE_INFO                        = 8,
    VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO                    = 9,
    VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO                       = 12,
    VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO                 = 39,
    VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO             = 40,
    VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO                = 42,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES      = 49,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES    = 50,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES      = 51,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES    = 52,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES      = 53,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES    = 54,
    VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR                = 1000001000,
    VK_STRUCTURE_TYPE_PRESENT_INFO_KHR                         = 1000001001,
    VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR            = 1000009000,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2               = 1000059000,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2             = 1000059001,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_QUEUE_FAMILY_PROPERTIES_2 = 1000059005,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2      = 1000059006,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES        = 1000196000,
    VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO               = 1000207002
} VkStructureType;

typedef enum VkPhysicalDeviceType {
    VK_PHYSICAL_DEVICE_TYPE_OTHER          = 0,
    VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU = 1,
    VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU   = 2,
    VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU    = 3,
    VK_PHYSICAL_DEVICE_TYPE_CPU            = 4
} VkPhysicalDeviceType;

typedef enum VkQueueFlagBits {
    VK_QUEUE_GRAPHICS_BIT       = 0x00000001,
    VK_QUEUE_COMPUTE_BIT        = 0x00000002,
    VK_QUEUE_TRANSFER_BIT       = 0x00000004,
    VK_QUEUE_SPARSE_BINDING_BIT = 0x00000008
} VkQueueFlagBits;

typedef enum VkMemoryPropertyFlagBits {
    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT     = 0x00000001,
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT     = 0x00000002,
    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT    = 0x00000004,
    VK_MEMORY_PROPERTY_HOST_CACHED_BIT      = 0x00000008,
    VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT = 0x00000010
} VkMemoryPropertyFlagBits;

typedef enum VkMemoryHeapFlagBits {
    VK_MEMORY_HEAP_DEVICE_LOCAL_BIT = 0x00000001
} VkMemoryHeapFlagBits;

typedef enum VkSharingMode {
    VK_SHARING_MODE_EXCLUSIVE  = 0,
    VK_SHARING_MODE_CONCURRENT = 1
} VkSharingMode;

typedef enum VkCommandBufferLevel {
    VK_COMMAND_BUFFER_LEVEL_PRIMARY   = 0,
    VK_COMMAND_BUFFER_LEVEL_SECONDARY = 1
} VkCommandBufferLevel;

typedef enum VkFenceCreateFlagBits {
    VK_FENCE_CREATE_SIGNALED_BIT = 0x00000001
} VkFenceCreateFlagBits;

typedef enum VkSemaphoreType {
    VK_SEMAPHORE_TYPE_BINARY   = 0,
    VK_SEMAPHORE_TYPE_TIMELINE = 1
} VkSemaphoreType;

typedef enum VkDriverId {
    VK_DRIVER_ID_MESA_HONEYKRISP = 27
} VkDriverId;

typedef enum VkFormat {
    VK_FORMAT_UNDEFINED             = 0,
    VK_FORMAT_R8G8B8A8_UNORM        = 37,
    VK_FORMAT_R8G8B8A8_SRGB         = 43,
    VK_FORMAT_B8G8R8A8_UNORM        = 44,
    VK_FORMAT_B8G8R8A8_SRGB         = 50,
    VK_FORMAT_A2B10G10R10_UNORM_PACK32 = 64
} VkFormat;

typedef enum VkColorSpaceKHR {
    VK_COLOR_SPACE_SRGB_NONLINEAR_KHR = 0,
    VK_COLOR_SPACE_HDR10_ST2084_EXT   = 1000104008
} VkColorSpaceKHR;

typedef enum VkPresentModeKHR {
    VK_PRESENT_MODE_IMMEDIATE_KHR = 0,
    VK_PRESENT_MODE_MAILBOX_KHR   = 1,
    VK_PRESENT_MODE_FIFO_KHR      = 2
} VkPresentModeKHR;

typedef enum VkSurfaceTransformFlagBitsKHR {
    VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR = 0x00000001
} VkSurfaceTransformFlagBitsKHR;

typedef enum VkCompositeAlphaFlagBitsKHR {
    VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR = 0x00000001
} VkCompositeAlphaFlagBitsKHR;

typedef enum VkImageUsageFlagBits {
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT     = 0x00000001,
    VK_IMAGE_USAGE_TRANSFER_DST_BIT     = 0x00000002,
    VK_IMAGE_USAGE_SAMPLED_BIT          = 0x00000004,
    VK_IMAGE_USAGE_STORAGE_BIT          = 0x00000008,
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT = 0x00000010
} VkImageUsageFlagBits;

/* =========================================================================
 * Core Vulkan 1.3 & WSI Structures (Exact Khronos Field Order & ABI)
 * ========================================================================= */

typedef struct VkBaseInStructure {
    VkStructureType                 sType;
    const struct VkBaseInStructure *pNext;
} VkBaseInStructure;

typedef struct VkBaseOutStructure {
    VkStructureType            sType;
    struct VkBaseOutStructure *pNext;
} VkBaseOutStructure;

typedef struct VkAllocationCallbacks {
    void *pUserData;
    void *pfnAllocation;
    void *pfnReallocation;
    void *pfnFree;
    void *pfnInternalAllocation;
    void *pfnInternalFree;
} VkAllocationCallbacks;

typedef struct VkExtent2D {
    uint32_t width;
    uint32_t height;
} VkExtent2D;

typedef struct VkExtent3D {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
} VkExtent3D;

typedef struct VkExtensionProperties {
    char     extensionName[VK_MAX_EXTENSION_NAME_SIZE];
    uint32_t specVersion;
} VkExtensionProperties;

typedef struct VkLayerProperties {
    char     layerName[VK_MAX_EXTENSION_NAME_SIZE];
    uint32_t specVersion;
    uint32_t implementationVersion;
    char     description[VK_MAX_DESCRIPTION_SIZE];
} VkLayerProperties;

typedef struct VkApplicationInfo {
    VkStructureType sType;
    const void     *pNext;
    const char     *pApplicationName;
    uint32_t        applicationVersion;
    const char     *pEngineName;
    uint32_t        engineVersion;
    uint32_t        apiVersion;
} VkApplicationInfo;

typedef struct VkInstanceCreateInfo {
    VkStructureType          sType;
    const void              *pNext;
    VkFlags                  flags;
    const VkApplicationInfo *pApplicationInfo;
    uint32_t                 enabledLayerCount;
    const char *const       *ppEnabledLayerNames;
    uint32_t                 enabledExtensionCount;
    const char *const       *ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef struct VkPhysicalDeviceLimits {
    uint32_t     maxImageDimension1D;
    uint32_t     maxImageDimension2D;
    uint32_t     maxImageDimension3D;
    uint32_t     maxImageDimensionCube;
    uint32_t     maxImageArrayLayers;
    uint32_t     maxTexelBufferElements;
    uint32_t     maxUniformBufferRange;
    uint32_t     maxStorageBufferRange;
    uint32_t     maxPushConstantsSize;
    uint32_t     maxMemoryAllocationCount;
    uint32_t     maxSamplerAllocationCount;
    VkDeviceSize bufferImageGranularity;
    VkDeviceSize sparseAddressSpaceSize;
    uint32_t     maxBoundDescriptorSets;
    uint32_t     maxPerStageDescriptorSamplers;
    uint32_t     maxPerStageDescriptorUniformBuffers;
    uint32_t     maxPerStageDescriptorStorageBuffers;
    uint32_t     maxPerStageDescriptorSampledImages;
    uint32_t     maxPerStageDescriptorStorageImages;
    uint32_t     maxPerStageDescriptorInputAttachments;
    uint32_t     maxPerStageResources;
    uint32_t     maxDescriptorSetSamplers;
    uint32_t     maxDescriptorSetUniformBuffers;
    uint32_t     maxDescriptorSetUniformBuffersDynamic;
    uint32_t     maxDescriptorSetStorageBuffers;
    uint32_t     maxDescriptorSetStorageBuffersDynamic;
    uint32_t     maxDescriptorSetSampledImages;
    uint32_t     maxDescriptorSetStorageImages;
    uint32_t     maxDescriptorSetInputAttachments;
    uint32_t     maxVertexInputAttributes;
    uint32_t     maxVertexInputBindings;
    uint32_t     maxVertexInputAttributeOffset;
    uint32_t     maxVertexInputBindingStride;
    uint32_t     maxVertexOutputComponents;
    uint32_t     maxTessellationGenerationLevel;
    uint32_t     maxTessellationPatchSize;
    uint32_t     maxTessellationControlPerVertexInputComponents;
    uint32_t     maxTessellationControlPerVertexOutputComponents;
    uint32_t     maxTessellationControlPerPatchOutputComponents;
    uint32_t     maxTessellationControlTotalOutputComponents;
    uint32_t     maxTessellationEvaluationInputComponents;
    uint32_t     maxTessellationEvaluationOutputComponents;
    uint32_t     maxGeometryShaderInvocations;
    uint32_t     maxGeometryInputComponents;
    uint32_t     maxGeometryOutputComponents;
    uint32_t     maxGeometryOutputVertices;
    uint32_t     maxGeometryTotalOutputComponents;
    uint32_t     maxFragmentInputComponents;
    uint32_t     maxFragmentOutputAttachments;
    uint32_t     maxFragmentDualSrcAttachments;
    uint32_t     maxFragmentCombinedOutputResources;
    uint32_t     maxComputeSharedMemorySize;
    uint32_t     maxComputeWorkGroupCount[3];
    uint32_t     maxComputeWorkGroupInvocations;
    uint32_t     maxComputeWorkGroupSize[3];
    uint32_t     subPixelPrecisionBits;
    uint32_t     subTexelPrecisionBits;
    uint32_t     mipmapPrecisionBits;
    uint32_t     maxDrawIndexedIndexValue;
    uint32_t     maxDrawIndirectCount;
    float        maxSamplerLodBias;
    float        maxSamplerAnisotropy;
    uint32_t     maxViewports;
    uint32_t     maxViewportDimensions[2];
    float        viewportBoundsRange[2];
    uint32_t     viewportSubPixelBits;
    size_t       minMemoryMapAlignment;
    VkDeviceSize minTexelBufferOffsetAlignment;
    VkDeviceSize minUniformBufferOffsetAlignment;
    VkDeviceSize minStorageBufferOffsetAlignment;
    int32_t      minTexelOffset;
    uint32_t     maxTexelOffset;
    int32_t      minTexelGatherOffset;
    uint32_t     maxTexelGatherOffset;
    float        minInterpolationOffset;
    float        maxInterpolationOffset;
    uint32_t     subPixelInterpolationOffsetBits;
    uint32_t     maxFramebufferWidth;
    uint32_t     maxFramebufferHeight;
    uint32_t     maxFramebufferLayers;
    VkFlags      framebufferColorSampleCounts;
    VkFlags      framebufferDepthSampleCounts;
    VkFlags      framebufferStencilSampleCounts;
    VkFlags      framebufferNoAttachmentsSampleCounts;
    uint32_t     maxColorAttachments;
    VkFlags      sampledImageColorSampleCounts;
    VkFlags      sampledImageIntegerSampleCounts;
    VkFlags      sampledImageDepthSampleCounts;
    VkFlags      sampledImageStencilSampleCounts;
    VkFlags      storageImageSampleCounts;
    uint32_t     maxSampleMaskWords;
    VkBool32     timestampComputeAndGraphics;
    float        timestampPeriod;
    uint32_t     maxClipDistances;
    uint32_t     maxCullDistances;
    uint32_t     maxCombinedClipAndCullDistances;
    uint32_t     discreteQueuePriorities;
    float        pointSizeRange[2];
    float        lineWidthRange[2];
    float        pointSizeGranularity;
    float        lineWidthGranularity;
    VkBool32     strictLines;
    VkBool32     standardSampleLocations;
    VkDeviceSize optimalBufferCopyOffsetAlignment;
    VkDeviceSize optimalBufferCopyRowPitchAlignment;
    VkDeviceSize nonCoherentAtomSize;
} VkPhysicalDeviceLimits;

typedef struct VkPhysicalDeviceSparseProperties {
    VkBool32 residencyStandard2DBlockShape;
    VkBool32 residencyStandard2DMultisampleBlockShape;
    VkBool32 residencyStandard3DBlockShape;
    VkBool32 residencyAlignedMipSize;
    VkBool32 residencyNonResidentStrict;
} VkPhysicalDeviceSparseProperties;

typedef struct VkPhysicalDeviceProperties {
    uint32_t                         apiVersion;
    uint32_t                         driverVersion;
    uint32_t                         vendorID;
    uint32_t                         deviceID;
    VkPhysicalDeviceType             deviceType;
    char                             deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    uint8_t                          pipelineCacheUUID[VK_UUID_SIZE];
    VkPhysicalDeviceLimits           limits;
    VkPhysicalDeviceSparseProperties sparseProperties;
} VkPhysicalDeviceProperties;

typedef struct VkPhysicalDeviceProperties2 {
    VkStructureType            sType;
    void                      *pNext;
    VkPhysicalDeviceProperties properties;
} VkPhysicalDeviceProperties2;

typedef struct VkConformanceVersion {
    uint8_t major;
    uint8_t minor;
    uint8_t subminor;
    uint8_t patch;
} VkConformanceVersion;

typedef struct VkPhysicalDeviceDriverProperties {
    VkStructureType      sType;
    void                *pNext;
    VkDriverId           driverID;
    char                 driverName[VK_MAX_DRIVER_NAME_SIZE];
    char                 driverInfo[VK_MAX_DRIVER_INFO_SIZE];
    VkConformanceVersion conformanceVersion;
} VkPhysicalDeviceDriverProperties;

typedef struct VkPhysicalDeviceVulkan11Properties {
    VkStructureType sType;
    void           *pNext;
    uint8_t         deviceUUID[VK_UUID_SIZE];
    uint8_t         driverUUID[VK_UUID_SIZE];
    uint8_t         deviceLUID[VK_LUID_SIZE];
    uint32_t        deviceNodeMask;
    VkBool32        deviceLUIDValid;
    uint32_t        subgroupSize;
    VkFlags         subgroupSupportedStages;
    VkFlags         subgroupSupportedOperations;
    VkBool32        subgroupQuadOperationsInAllStages;
    uint32_t        pointClippingBehavior;
    uint32_t        maxMultiviewViewCount;
    uint32_t        maxMultiviewInstanceIndex;
    VkBool32        protectedNoFault;
    uint32_t        maxPerSetDescriptors;
    VkDeviceSize    maxMemoryAllocationSize;
} VkPhysicalDeviceVulkan11Properties;

typedef struct VkPhysicalDeviceVulkan12Properties {
    VkStructureType      sType;
    void                *pNext;
    VkDriverId           driverID;
    char                 driverName[VK_MAX_DRIVER_NAME_SIZE];
    char                 driverInfo[VK_MAX_DRIVER_INFO_SIZE];
    VkConformanceVersion conformanceVersion;
    uint32_t             denormBehaviorIndependence;
    uint32_t             roundingModeIndependence;
    VkBool32             shaderSignedZeroInfNanPreserveFloat16;
    VkBool32             shaderSignedZeroInfNanPreserveFloat32;
    VkBool32             shaderSignedZeroInfNanPreserveFloat64;
    VkBool32             shaderDenormPreserveFloat16;
    VkBool32             shaderDenormPreserveFloat32;
    VkBool32             shaderDenormPreserveFloat64;
    VkBool32             shaderDenormFlushToZeroFloat16;
    VkBool32             shaderDenormFlushToZeroFloat32;
    VkBool32             shaderDenormFlushToZeroFloat64;
    VkBool32             shaderRoundingModeRTEFloat16;
    VkBool32             shaderRoundingModeRTEFloat32;
    VkBool32             shaderRoundingModeRTEFloat64;
    VkBool32             shaderRoundingModeRTZFloat16;
    VkBool32             shaderRoundingModeRTZFloat32;
    VkBool32             shaderRoundingModeRTZFloat64;
    uint32_t             maxUpdateAfterBindDescriptorsInAllPools;
    VkBool32             shaderUniformBufferArrayNonUniformIndexingNative;
    VkBool32             shaderSampledImageArrayNonUniformIndexingNative;
    VkBool32             shaderStorageBufferArrayNonUniformIndexingNative;
    VkBool32             shaderStorageImageArrayNonUniformIndexingNative;
    VkBool32             shaderInputAttachmentArrayNonUniformIndexingNative;
    VkBool32             robustBufferAccessUpdateAfterBind;
    VkBool32             quadDivergentImplicitLod;
    uint32_t             maxPerStageDescriptorUpdateAfterBindSamplers;
    uint32_t             maxPerStageDescriptorUpdateAfterBindUniformBuffers;
    uint32_t             maxPerStageDescriptorUpdateAfterBindStorageBuffers;
    uint32_t             maxPerStageDescriptorUpdateAfterBindSampledImages;
    uint32_t             maxPerStageDescriptorUpdateAfterBindStorageImages;
    uint32_t             maxPerStageDescriptorUpdateAfterBindInputAttachments;
    uint32_t             maxPerStageUpdateAfterBindResources;
    uint32_t             maxDescriptorSetUpdateAfterBindSamplers;
    uint32_t             maxDescriptorSetUpdateAfterBindUniformBuffers;
    uint32_t             maxDescriptorSetUpdateAfterBindUniformBuffersDynamic;
    uint32_t             maxDescriptorSetUpdateAfterBindStorageBuffers;
    uint32_t             maxDescriptorSetUpdateAfterBindStorageBuffersDynamic;
    uint32_t             maxDescriptorSetUpdateAfterBindSampledImages;
    uint32_t             maxDescriptorSetUpdateAfterBindStorageImages;
    uint32_t             maxDescriptorSetUpdateAfterBindInputAttachments;
    VkFlags              supportedDepthResolveModes;
    VkFlags              supportedStencilResolveModes;
    VkBool32             independentResolveNone;
    VkBool32             independentResolve;
    VkBool32             filterMinmaxSingleComponentFormats;
    VkBool32             filterMinmaxImageComponentMapping;
    uint64_t             maxTimelineSemaphoreValueDifference;
    VkFlags              framebufferIntegerColorSampleCounts;
} VkPhysicalDeviceVulkan12Properties;

typedef struct VkPhysicalDeviceVulkan13Properties {
    VkStructureType sType;
    void           *pNext;
    uint32_t        minSubgroupSize;
    uint32_t        maxSubgroupSize;
    uint32_t        maxComputeWorkgroupSubgroups;
    VkFlags         requiredSubgroupSizeStages;
    uint32_t        maxInlineUniformBlockSize;
    uint32_t        maxPerStageDescriptorInlineUniformBlocks;
    uint32_t        maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks;
    uint32_t        maxDescriptorSetInlineUniformBlocks;
    uint32_t        maxDescriptorSetUpdateAfterBindInlineUniformBlocks;
    uint32_t        maxInlineUniformTotalSize;
    VkBool32        integerDotProduct8BitUnsignedAccelerated;
    VkBool32        integerDotProduct8BitSignedAccelerated;
    VkBool32        integerDotProduct8BitMixedSignednessAccelerated;
    VkBool32        integerDotProduct4x8BitPackedUnsignedAccelerated;
    VkBool32        integerDotProduct4x8BitPackedSignedAccelerated;
    VkBool32        integerDotProduct4x8BitPackedMixedSignednessAccelerated;
    VkBool32        integerDotProduct16BitUnsignedAccelerated;
    VkBool32        integerDotProduct16BitSignedAccelerated;
    VkBool32        integerDotProduct16BitMixedSignednessAccelerated;
    VkBool32        integerDotProduct32BitUnsignedAccelerated;
    VkBool32        integerDotProduct32BitSignedAccelerated;
    VkBool32        integerDotProduct32BitMixedSignednessAccelerated;
    VkBool32        integerDotProduct64BitUnsignedAccelerated;
    VkBool32        integerDotProduct64BitSignedAccelerated;
    VkBool32        integerDotProduct64BitMixedSignednessAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating8BitUnsignedAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating8BitSignedAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating8BitMixedSignednessAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating4x8BitPackedUnsignedAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating4x8BitPackedSignedAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating4x8BitPackedMixedSignednessAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating16BitUnsignedAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating16BitSignedAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating16BitMixedSignednessAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating32BitUnsignedAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating32BitSignedAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating32BitMixedSignednessAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating64BitUnsignedAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating64BitSignedAccelerated;
    VkBool32        integerDotProductAccumulatingSaturating64BitMixedSignednessAccelerated;
    VkDeviceSize    storageTexelBufferOffsetAlignmentBytes;
    VkBool32        storageTexelBufferOffsetSingleTexelAlignment;
    VkDeviceSize    uniformTexelBufferOffsetAlignmentBytes;
    VkBool32        uniformTexelBufferOffsetSingleTexelAlignment;
    VkDeviceSize    maxBufferSize;
} VkPhysicalDeviceVulkan13Properties;

typedef struct VkPhysicalDeviceFeatures {
    VkBool32 robustBufferAccess;
    VkBool32 fullDrawIndexUint32;
    VkBool32 imageCubeArray;
    VkBool32 independentBlend;
    VkBool32 geometryShader;
    VkBool32 tessellationShader;
    VkBool32 sampleRateShading;
    VkBool32 dualSrcBlend;
    VkBool32 logicOp;
    VkBool32 multiDrawIndirect;
    VkBool32 drawIndirectFirstInstance;
    VkBool32 depthClamp;
    VkBool32 depthBiasClamp;
    VkBool32 fillModeNonSolid;
    VkBool32 depthBounds;
    VkBool32 wideLines;
    VkBool32 largePoints;
    VkBool32 alphaToOne;
    VkBool32 multiViewport;
    VkBool32 samplerAnisotropy;
    VkBool32 textureCompressionETC2;
    VkBool32 textureCompressionASTC_LDR;
    VkBool32 textureCompressionBC;
    VkBool32 occlusionQueryPrecise;
    VkBool32 pipelineStatisticsQuery;
    VkBool32 vertexPipelineStoresAndAtomics;
    VkBool32 fragmentStoresAndAtomics;
    VkBool32 shaderTessellationAndGeometryPointSize;
    VkBool32 shaderImageGatherExtended;
    VkBool32 shaderStorageImageExtendedFormats;
    VkBool32 shaderStorageImageMultisample;
    VkBool32 shaderStorageImageReadWithoutFormat;
    VkBool32 shaderStorageImageWriteWithoutFormat;
    VkBool32 shaderUniformBufferArrayDynamicIndexing;
    VkBool32 shaderSampledImageArrayDynamicIndexing;
    VkBool32 shaderStorageBufferArrayDynamicIndexing;
    VkBool32 shaderStorageImageArrayDynamicIndexing;
    VkBool32 shaderClipDistance;
    VkBool32 shaderCullDistance;
    VkBool32 shaderFloat64;
    VkBool32 shaderInt64;
    VkBool32 shaderInt16;
    VkBool32 shaderResourceResidency;
    VkBool32 shaderResourceMinLod;
    VkBool32 sparseBinding;
    VkBool32 sparseResidencyBuffer;
    VkBool32 sparseResidencyImage2D;
    VkBool32 sparseResidencyImage3D;
    VkBool32 sparseResidency2Samples;
    VkBool32 sparseResidency4Samples;
    VkBool32 sparseResidency8Samples;
    VkBool32 sparseResidency16Samples;
    VkBool32 sparseResidencyAliased;
    VkBool32 variableMultisampleRate;
    VkBool32 inheritedQueries;
} VkPhysicalDeviceFeatures;

typedef struct VkPhysicalDeviceFeatures2 {
    VkStructureType          sType;
    void                    *pNext;
    VkPhysicalDeviceFeatures features;
} VkPhysicalDeviceFeatures2;

typedef struct VkPhysicalDeviceVulkan12Features {
    VkStructureType sType;
    void           *pNext;
    VkBool32        samplerMirrorClampToEdge;
    VkBool32        drawIndirectCount;
    VkBool32        storageBuffer8BitAccess;
    VkBool32        uniformAndStorageBuffer8BitAccess;
    VkBool32        storagePushConstant8;
    VkBool32        shaderBufferInt64Atomics;
    VkBool32        shaderSharedInt64Atomics;
    VkBool32        shaderFloat16;
    VkBool32        shaderInt8;
    VkBool32        descriptorIndexing;
    VkBool32        shaderInputAttachmentArrayDynamicIndexing;
    VkBool32        shaderUniformTexelBufferArrayDynamicIndexing;
    VkBool32        shaderStorageTexelBufferArrayDynamicIndexing;
    VkBool32        shaderUniformBufferArrayNonUniformIndexing;
    VkBool32        shaderSampledImageArrayNonUniformIndexing;
    VkBool32        shaderStorageBufferArrayNonUniformIndexing;
    VkBool32        shaderStorageImageArrayNonUniformIndexing;
    VkBool32        shaderInputAttachmentArrayNonUniformIndexing;
    VkBool32        shaderUniformTexelBufferArrayNonUniformIndexing;
    VkBool32        shaderStorageTexelBufferArrayNonUniformIndexing;
    VkBool32        descriptorBindingUniformBufferUpdateAfterBind;
    VkBool32        descriptorBindingSampledImageUpdateAfterBind;
    VkBool32        descriptorBindingStorageImageUpdateAfterBind;
    VkBool32        descriptorBindingStorageBufferUpdateAfterBind;
    VkBool32        descriptorBindingUniformTexelBufferUpdateAfterBind;
    VkBool32        descriptorBindingStorageTexelBufferUpdateAfterBind;
    VkBool32        descriptorBindingUpdateUnusedWhilePending;
    VkBool32        descriptorBindingPartiallyBound;
    VkBool32        descriptorBindingVariableDescriptorCount;
    VkBool32        runtimeDescriptorArray;
    VkBool32        samplerFilterMinmax;
    VkBool32        scalarBlockLayout;
    VkBool32        imagelessFramebuffer;
    VkBool32        uniformBufferStandardLayout;
    VkBool32        shaderSubgroupExtendedTypes;
    VkBool32        separateDepthStencilLayouts;
    VkBool32        hostQueryReset;
    VkBool32        timelineSemaphore;
    VkBool32        bufferDeviceAddress;
    VkBool32        bufferDeviceAddressCaptureReplay;
    VkBool32        bufferDeviceAddressMultiDevice;
    VkBool32        vulkanMemoryModel;
    VkBool32        vulkanMemoryModelDeviceScope;
    VkBool32        vulkanMemoryModelAvailabilityVisibilityChains;
    VkBool32        shaderOutputViewportIndex;
    VkBool32        shaderOutputLayer;
    VkBool32        subgroupBroadcastDynamicId;
} VkPhysicalDeviceVulkan12Features;

typedef struct VkPhysicalDeviceVulkan13Features {
    VkStructureType sType;
    void           *pNext;
    VkBool32        robustImageAccess;
    VkBool32        inlineUniformBlock;
    VkBool32        descriptorBindingInlineUniformBlockUpdateAfterBind;
    VkBool32        pipelineCreationCacheControl;
    VkBool32        privateData;
    VkBool32        shaderDemoteToHelperInvocation;
    VkBool32        shaderTerminateInvocation;
    VkBool32        subgroupSizeControl;
    VkBool32        computeFullSubgroups;
    VkBool32        synchronization2;
    VkBool32        textureCompressionASTC_HDR;
    VkBool32        shaderZeroInitializeWorkgroupMemory;
    VkBool32        dynamicRendering;
    VkBool32        shaderIntegerDotProduct;
    VkBool32        maintenance4;
} VkPhysicalDeviceVulkan13Features;

typedef struct VkQueueFamilyProperties {
    VkFlags    queueFlags;
    uint32_t   queueCount;
    uint32_t   timestampValidBits;
    VkExtent3D minImageTransferGranularity;
} VkQueueFamilyProperties;

typedef struct VkQueueFamilyProperties2 {
    VkStructureType         sType;
    void                   *pNext;
    VkQueueFamilyProperties queueFamilyProperties;
} VkQueueFamilyProperties2;

typedef struct VkMemoryType {
    VkFlags  propertyFlags;
    uint32_t heapIndex;
} VkMemoryType;

typedef struct VkMemoryHeap {
    VkDeviceSize size;
    VkFlags      flags;
} VkMemoryHeap;

typedef struct VkPhysicalDeviceMemoryProperties {
    uint32_t     memoryTypeCount;
    VkMemoryType memoryTypes[VK_MAX_MEMORY_TYPES];
    uint32_t     memoryHeapCount;
    VkMemoryHeap memoryHeaps[VK_MAX_MEMORY_HEAPS];
} VkPhysicalDeviceMemoryProperties;

typedef struct VkPhysicalDeviceMemoryProperties2 {
    VkStructureType                  sType;
    void                            *pNext;
    VkPhysicalDeviceMemoryProperties memoryProperties;
} VkPhysicalDeviceMemoryProperties2;

typedef struct VkDeviceQueueCreateInfo {
    VkStructureType sType;
    const void     *pNext;
    VkFlags         flags;
    uint32_t        queueFamilyIndex;
    uint32_t        queueCount;
    const float    *pQueuePriorities;
} VkDeviceQueueCreateInfo;

typedef struct VkDeviceCreateInfo {
    VkStructureType                 sType;
    const void                     *pNext;
    VkFlags                         flags;
    uint32_t                        queueCreateInfoCount;
    const VkDeviceQueueCreateInfo  *pQueueCreateInfos;
    uint32_t                        enabledLayerCount;
    const char *const              *ppEnabledLayerNames;
    uint32_t                        enabledExtensionCount;
    const char *const              *ppEnabledExtensionNames;
    const VkPhysicalDeviceFeatures *pEnabledFeatures;
} VkDeviceCreateInfo;

typedef struct VkMemoryAllocateInfo {
    VkStructureType sType;
    const void     *pNext;
    VkDeviceSize    allocationSize;
    uint32_t        memoryTypeIndex;
} VkMemoryAllocateInfo;

typedef struct VkMemoryRequirements {
    VkDeviceSize size;
    VkDeviceSize alignment;
    uint32_t     memoryTypeBits;
} VkMemoryRequirements;

typedef struct VkBufferCreateInfo {
    VkStructureType sType;
    const void     *pNext;
    VkFlags         flags;
    VkDeviceSize    size;
    VkFlags         usage;
    VkSharingMode   sharingMode;
    uint32_t        queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo;

typedef struct VkCommandPoolCreateInfo {
    VkStructureType sType;
    const void     *pNext;
    VkFlags         flags;
    uint32_t        queueFamilyIndex;
} VkCommandPoolCreateInfo;

typedef struct VkCommandBufferAllocateInfo {
    VkStructureType      sType;
    const void          *pNext;
    VkCommandPool        commandPool;
    VkCommandBufferLevel level;
    uint32_t             commandBufferCount;
} VkCommandBufferAllocateInfo;

typedef struct VkCommandBufferBeginInfo {
    VkStructureType sType;
    const void     *pNext;
    VkFlags         flags;
    const void     *pInheritanceInfo;
} VkCommandBufferBeginInfo;

typedef struct VkSubmitInfo {
    VkStructureType        sType;
    const void            *pNext;
    uint32_t               waitSemaphoreCount;
    const VkSemaphore     *pWaitSemaphores;
    const VkFlags         *pWaitDstStageMask;
    uint32_t               commandBufferCount;
    const VkCommandBuffer *pCommandBuffers;
    uint32_t               signalSemaphoreCount;
    const VkSemaphore     *pSignalSemaphores;
} VkSubmitInfo;

typedef struct VkFenceCreateInfo {
    VkStructureType sType;
    const void     *pNext;
    VkFlags         flags;
} VkFenceCreateInfo;

typedef struct VkSemaphoreCreateInfo {
    VkStructureType sType;
    const void     *pNext;
    VkFlags         flags;
} VkSemaphoreCreateInfo;

typedef struct VkSemaphoreTypeCreateInfo {
    VkStructureType sType;
    const void     *pNext;
    VkSemaphoreType semaphoreType;
    uint64_t        initialValue;
} VkSemaphoreTypeCreateInfo;

/* Win32 Surface & Swapchain WSI Structures */
typedef struct VkWin32SurfaceCreateInfoKHR {
    VkStructureType sType;
    const void     *pNext;
    VkFlags         flags;
    void           *hinstance;
    void           *hwnd;
} VkWin32SurfaceCreateInfoKHR;

typedef struct VkSurfaceCapabilitiesKHR {
    uint32_t                      minImageCount;
    uint32_t                      maxImageCount;
    VkExtent2D                    currentExtent;
    VkExtent2D                    minImageExtent;
    VkExtent2D                    maxImageExtent;
    uint32_t                      maxImageArrayLayers;
    VkFlags                       supportedTransforms;
    VkSurfaceTransformFlagBitsKHR currentTransform;
    VkFlags                       supportedCompositeAlpha;
    VkFlags                       supportedUsageFlags;
} VkSurfaceCapabilitiesKHR;

typedef struct VkSurfaceFormatKHR {
    VkFormat        format;
    VkColorSpaceKHR colorSpace;
} VkSurfaceFormatKHR;

typedef struct VkSwapchainCreateInfoKHR {
    VkStructureType               sType;
    const void                   *pNext;
    VkFlags                       flags;
    VkSurfaceKHR                  surface;
    uint32_t                      minImageCount;
    VkFormat                      imageFormat;
    VkColorSpaceKHR               imageColorSpace;
    VkExtent2D                    imageExtent;
    uint32_t                      imageArrayLayers;
    VkFlags                       imageUsage;
    VkSharingMode                 imageSharingMode;
    uint32_t                      queueFamilyIndexCount;
    const uint32_t               *pQueueFamilyIndices;
    VkSurfaceTransformFlagBitsKHR preTransform;
    VkCompositeAlphaFlagBitsKHR   compositeAlpha;
    VkPresentModeKHR              presentMode;
    VkBool32                      clipped;
    VkSwapchainKHR                oldSwapchain;
} VkSwapchainCreateInfoKHR;

typedef struct VkPresentInfoKHR {
    VkStructureType       sType;
    const void           *pNext;
    uint32_t              waitSemaphoreCount;
    const VkSemaphore    *pWaitSemaphores;
    uint32_t              swapchainCount;
    const VkSwapchainKHR *pSwapchains;
    const uint32_t       *pImageIndices;
    VkResult             *pResults;
} VkPresentInfoKHR;

/* =========================================================================
 * Host Test Transport Override Hook (used by unit tests to inject mock KMD)
 * ========================================================================= */

void agx_vk_icd_set_transport_override(const agx_win32_transport_ops_t *ops,
                                       void *ctx);
void agx_vk_icd_set_surface_extent_for_test(VkSurfaceKHR surface,
                                            uint32_t width,
                                            uint32_t height);
void agx_vk_icd_set_adapter_luid_for_test(VkInstance instance,
                                          uint64_t adapter_luid,
                                          bool valid);

/* =========================================================================
 * Exported Khronos Vulkan ICD Loader Entrypoints
 * ========================================================================= */

AGX_VK_EXPORT VkResult VKAPI_CALL
vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion);

AGX_VK_EXPORT PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName);

AGX_VK_EXPORT PFN_vkVoidFunction VKAPI_CALL
vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName);

AGX_VK_EXPORT VkResult VKAPI_CALL
vk_icdEnumerateAdapterPhysicalDevices(VkInstance instance,
                                      uint64_t adapterLUID,
                                      uint32_t *pPhysicalDeviceCount,
                                      VkPhysicalDevice *pPhysicalDevices);

/* =========================================================================
 * Core Vulkan 1.3 & WSI Entrypoints
 * ========================================================================= */

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceVersion(uint32_t *pApiVersion);
VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(
    const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties);
VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(
    uint32_t *pPropertyCount, VkLayerProperties *pProperties);

VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance);
VKAPI_ATTR void VKAPI_CALL vkDestroyInstance(
    VkInstance instance, const VkAllocationCallbacks *pAllocator);

VKAPI_ATTR VkResult VKAPI_CALL vkEnumeratePhysicalDevices(
    VkInstance instance, uint32_t *pPhysicalDeviceCount, VkPhysicalDevice *pPhysicalDevices);

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties *pProperties);
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2 *pProperties);
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures *pFeatures);
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures2 *pFeatures);
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice physicalDevice, uint32_t *pQueueFamilyPropertyCount,
    VkQueueFamilyProperties *pQueueFamilyProperties);
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceQueueFamilyProperties2(
    VkPhysicalDevice physicalDevice, uint32_t *pQueueFamilyPropertyCount,
    VkQueueFamilyProperties2 *pQueueFamilyProperties);
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties *pMemoryProperties);
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties2 *pMemoryProperties);
VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice, const char *pLayerName,
    uint32_t *pPropertyCount, VkExtensionProperties *pProperties);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(
    VkDevice device, const char *pName);
VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice(
    VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkDevice *pDevice);
VKAPI_ATTR void VKAPI_CALL vkDestroyDevice(
    VkDevice device, const VkAllocationCallbacks *pAllocator);
VKAPI_ATTR void VKAPI_CALL vkGetDeviceQueue(
    VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue *pQueue);
VKAPI_ATTR VkResult VKAPI_CALL vkDeviceWaitIdle(VkDevice device);

VKAPI_ATTR VkResult VKAPI_CALL vkAllocateMemory(
    VkDevice device, const VkMemoryAllocateInfo *pAllocateInfo,
    const VkAllocationCallbacks *pAllocator, VkDeviceMemory *pMemory);
VKAPI_ATTR void VKAPI_CALL vkFreeMemory(
    VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *pAllocator);
VKAPI_ATTR VkResult VKAPI_CALL vkMapMemory(
    VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
    VkDeviceSize size, VkFlags flags, void **ppData);
VKAPI_ATTR void VKAPI_CALL vkUnmapMemory(VkDevice device, VkDeviceMemory memory);

VKAPI_ATTR VkResult VKAPI_CALL vkCreateBuffer(
    VkDevice device, const VkBufferCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkBuffer *pBuffer);
VKAPI_ATTR void VKAPI_CALL vkDestroyBuffer(
    VkDevice device, VkBuffer buffer, const VkAllocationCallbacks *pAllocator);
VKAPI_ATTR void VKAPI_CALL vkGetBufferMemoryRequirements(
    VkDevice device, VkBuffer buffer, VkMemoryRequirements *pMemoryRequirements);
VKAPI_ATTR VkResult VKAPI_CALL vkBindBufferMemory(
    VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize memoryOffset);

VKAPI_ATTR VkResult VKAPI_CALL vkCreateCommandPool(
    VkDevice device, const VkCommandPoolCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkCommandPool *pCommandPool);
VKAPI_ATTR void VKAPI_CALL vkDestroyCommandPool(
    VkDevice device, VkCommandPool commandPool, const VkAllocationCallbacks *pAllocator);
VKAPI_ATTR VkResult VKAPI_CALL vkResetCommandPool(
    VkDevice device, VkCommandPool commandPool, VkFlags flags);

VKAPI_ATTR VkResult VKAPI_CALL vkAllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo *pAllocateInfo,
    VkCommandBuffer *pCommandBuffers);
VKAPI_ATTR void VKAPI_CALL vkFreeCommandBuffers(
    VkDevice device, VkCommandPool commandPool,
    uint32_t commandBufferCount, const VkCommandBuffer *pCommandBuffers);
VKAPI_ATTR VkResult VKAPI_CALL vkResetCommandBuffer(
    VkCommandBuffer commandBuffer, VkFlags flags);
VKAPI_ATTR VkResult VKAPI_CALL vkBeginCommandBuffer(
    VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo *pBeginInfo);
VKAPI_ATTR VkResult VKAPI_CALL vkEndCommandBuffer(VkCommandBuffer commandBuffer);

VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo *pSubmits, VkFence fence);
VKAPI_ATTR VkResult VKAPI_CALL vkQueueWaitIdle(VkQueue queue);

VKAPI_ATTR VkResult VKAPI_CALL vkCreateFence(
    VkDevice device, const VkFenceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkFence *pFence);
VKAPI_ATTR void VKAPI_CALL vkDestroyFence(
    VkDevice device, VkFence fence, const VkAllocationCallbacks *pAllocator);
VKAPI_ATTR VkResult VKAPI_CALL vkResetFences(
    VkDevice device, uint32_t fenceCount, const VkFence *pFences);
VKAPI_ATTR VkResult VKAPI_CALL vkGetFenceStatus(VkDevice device, VkFence fence);
VKAPI_ATTR VkResult VKAPI_CALL vkWaitForFences(
    VkDevice device, uint32_t fenceCount, const VkFence *pFences,
    VkBool32 waitAll, uint64_t timeout);

VKAPI_ATTR VkResult VKAPI_CALL vkCreateSemaphore(
    VkDevice device, const VkSemaphoreCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkSemaphore *pSemaphore);
VKAPI_ATTR void VKAPI_CALL vkDestroySemaphore(
    VkDevice device, VkSemaphore semaphore, const VkAllocationCallbacks *pAllocator);

/* Win32 WSI Surface & Swapchain Entrypoints */
VKAPI_ATTR VkResult VKAPI_CALL vkCreateWin32SurfaceKHR(
    VkInstance instance, const VkWin32SurfaceCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkSurfaceKHR *pSurface);
VKAPI_ATTR void VKAPI_CALL vkDestroySurfaceKHR(
    VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks *pAllocator);
VKAPI_ATTR VkBool32 VKAPI_CALL vkGetPhysicalDeviceWin32PresentationSupportKHR(
    VkPhysicalDevice physicalDevice, uint32_t queueFamilyIndex);
VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceSupportKHR(
    VkPhysicalDevice physicalDevice, uint32_t queueFamilyIndex,
    VkSurfaceKHR surface, VkBool32 *pSupported);
VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice physicalDevice, VkSurfaceKHR surface,
    VkSurfaceCapabilitiesKHR *pSurfaceCapabilities);
VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice physicalDevice, VkSurfaceKHR surface,
    uint32_t *pSurfaceFormatCount, VkSurfaceFormatKHR *pSurfaceFormats);
VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice physicalDevice, VkSurfaceKHR surface,
    uint32_t *pPresentModeCount, VkPresentModeKHR *pPresentModes);

VKAPI_ATTR VkResult VKAPI_CALL vkCreateSwapchainKHR(
    VkDevice device, const VkSwapchainCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkSwapchainKHR *pSwapchain);
VKAPI_ATTR void VKAPI_CALL vkDestroySwapchainKHR(
    VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks *pAllocator);
VKAPI_ATTR VkResult VKAPI_CALL vkGetSwapchainImagesKHR(
    VkDevice device, VkSwapchainKHR swapchain,
    uint32_t *pSwapchainImageCount, VkImage *pSwapchainImages);
VKAPI_ATTR VkResult VKAPI_CALL vkAcquireNextImageKHR(
    VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
    VkSemaphore semaphore, VkFence fence, uint32_t *pImageIndex);
VKAPI_ATTR VkResult VKAPI_CALL vkQueuePresentKHR(
    VkQueue queue, const VkPresentInfoKHR *pPresentInfo);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_VK_ICD_H_ */
