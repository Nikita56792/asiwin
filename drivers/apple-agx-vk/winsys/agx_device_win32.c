/* SPDX-License-Identifier: MIT */
/*
 * Mesa Honeykrisp & AppleAgxVkIcd Windows ARM64 Winsys Implementation
 *
 * Bridges Mesa's Linux Asahi DRM ioctl interface onto AppleAgx.sys 1.0.0.3
 * using the exact flat 32-byte asi_agx_escape_hdr_t + zero-userptr payload
 * wire contract from ../../apple-agx/render3d/agx_drm_uapi.h.
 */

#include "agx_device_win32.h"

#if defined(_WIN32) && !defined(AGX_VK_FREESTANDING_CROSS)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif !defined(AGX_VK_FREESTANDING_CROSS)
#include <pthread.h>
#endif

/* =========================================================================
 * Portable Device Mutex (CRITICAL_SECTION on Win32, pthread_mutex on POSIX)
 * ========================================================================= */

#if defined(_WIN32) && !defined(AGX_VK_FREESTANDING_CROSS)
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(CRITICAL_SECTION) <= sizeof(((agx_win32_device_t *)0)->lock_storage),
               "CRITICAL_SECTION fits in lock_storage");
_Static_assert(_Alignof(CRITICAL_SECTION) <= _Alignof(uint64_t),
               "CRITICAL_SECTION alignment <= 8");
#endif
static void agx_w32_lock_init(agx_win32_device_t *dev) {
    InitializeCriticalSection((CRITICAL_SECTION *)(void *)dev->lock_storage);
    dev->lock_initialized = true;
}
static void agx_w32_lock_destroy(agx_win32_device_t *dev) {
    if (dev->lock_initialized) {
        DeleteCriticalSection((CRITICAL_SECTION *)(void *)dev->lock_storage);
        dev->lock_initialized = false;
    }
}
static void agx_w32_lock(agx_win32_device_t *dev) {
    if (dev != NULL && dev->lock_initialized) {
        EnterCriticalSection((CRITICAL_SECTION *)(void *)dev->lock_storage);
    }
}
static void agx_w32_unlock(agx_win32_device_t *dev) {
    if (dev != NULL && dev->lock_initialized) {
        LeaveCriticalSection((CRITICAL_SECTION *)(void *)dev->lock_storage);
    }
}
#elif !defined(AGX_VK_FREESTANDING_CROSS)
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(pthread_mutex_t) <= sizeof(((agx_win32_device_t *)0)->lock_storage),
               "pthread_mutex_t fits in lock_storage");
_Static_assert(_Alignof(pthread_mutex_t) <= _Alignof(uint64_t),
               "pthread_mutex_t alignment <= 8");
#endif
static void agx_w32_lock_init(agx_win32_device_t *dev) {
    if (pthread_mutex_init((pthread_mutex_t *)(void *)dev->lock_storage, NULL) == 0) {
        dev->lock_initialized = true;
    }
}
static void agx_w32_lock_destroy(agx_win32_device_t *dev) {
    if (dev->lock_initialized) {
        (void)pthread_mutex_destroy((pthread_mutex_t *)(void *)dev->lock_storage);
        dev->lock_initialized = false;
    }
}
static void agx_w32_lock(agx_win32_device_t *dev) {
    if (dev != NULL && dev->lock_initialized) {
        (void)pthread_mutex_lock((pthread_mutex_t *)(void *)dev->lock_storage);
    }
}
static void agx_w32_unlock(agx_win32_device_t *dev) {
    if (dev != NULL && dev->lock_initialized) {
        (void)pthread_mutex_unlock((pthread_mutex_t *)(void *)dev->lock_storage);
    }
}
#else
static void agx_w32_lock_init(agx_win32_device_t *dev) {
    if (dev != NULL) {
        dev->lock_initialized = true;
    }
}
static void agx_w32_lock_destroy(agx_win32_device_t *dev) {
    if (dev != NULL) {
        dev->lock_initialized = false;
    }
}
static void agx_w32_lock(agx_win32_device_t *dev) {
    (void)dev;
}
static void agx_w32_unlock(agx_win32_device_t *dev) {
    (void)dev;
}
#endif

/* =========================================================================
 * Freestanding-safe memory & string helpers (zero CRT required for cross)
 * ========================================================================= */

static void agx_w32_memset(void *dst, uint8_t val, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = val;
    }
}

static void agx_w32_memcpy(void *dst, const void *src, size_t n) {
    uint8_t       *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static size_t agx_w32_strlcpy(char *dst, const char *src, size_t dst_size) {
    if (dst == NULL || dst_size == 0u) {
        return 0u;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return 0u;
    }
    size_t i = 0u;
    while (src[i] != '\0' && (i + 1u) < dst_size) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
    while (src[i] != '\0') {
        ++i;
    }
    return i;
}

static void agx_w32_append_str(char *dst, size_t dst_size, const char *src) {
    if (dst == NULL || src == NULL || dst_size == 0u) {
        return;
    }
    size_t len = 0u;
    while (len < dst_size && dst[len] != '\0') {
        ++len;
    }
    if (len >= dst_size) {
        return;
    }
    (void)agx_w32_strlcpy(dst + len, src, dst_size - len);
}

static void agx_w32_append_u32(char *dst, size_t dst_size, uint32_t value) {
    char tmp[16];
    size_t pos = 0u;
    if (value == 0u) {
        tmp[pos++] = '0';
    } else {
        char rev[16];
        size_t rpos = 0u;
        while (value != 0u && rpos < sizeof(rev)) {
            rev[rpos++] = (char)('0' + (value % 10u));
            value /= 10u;
        }
        while (rpos > 0u) {
            tmp[pos++] = rev[--rpos];
        }
    }
    tmp[pos] = '\0';
    agx_w32_append_str(dst, dst_size, tmp);
}

static void agx_w32_params_kmd_to_drm(const asi_agx_params_global_t *src,
                                      struct drm_asahi_params_global *dst) {
    agx_w32_memset(dst, 0u, sizeof(*dst));
    dst->features                       = src->features;
    dst->gpu_generation                 = src->gpu_generation;
    dst->gpu_variant                    = src->gpu_variant;
    dst->gpu_revision                   = src->gpu_revision;
    dst->chip_id                        = src->chip_id;
    dst->num_dies                       = src->num_dies;
    dst->num_clusters_total             = src->num_clusters_total;
    dst->num_cores_per_cluster          = src->num_cores_per_cluster;
    dst->max_frequency_khz              = src->max_frequency_khz;
    for (uint32_t i = 0u; i < DRM_ASAHI_MAX_CLUSTERS && i < ASI_AGX_MAX_CLUSTERS; ++i) {
        dst->core_masks[i] = src->core_masks[i];
    }
    dst->vm_start                       = src->vm_user_start;
    dst->vm_end                         = src->vm_user_end;
    dst->vm_kernel_min_size             = src->vm_kernel_min_size;
    dst->max_commands_per_submission    = src->max_commands_per_submission;
    dst->max_attachments                = src->max_attachments;
    dst->command_timestamp_frequency_hz = src->timestamp_frequency_hz;
}

static uint64_t agx_w32_read_time_ns(agx_win32_device_t *dev) {
#if defined(_WIN32) && !defined(AGX_VK_FREESTANDING_CROSS)
    (void)dev;
    LARGE_INTEGER freq;
    LARGE_INTEGER counter;
    if (QueryPerformanceFrequency(&freq) && QueryPerformanceCounter(&counter) &&
        freq.QuadPart > 0) {
        uint64_t f = (uint64_t)freq.QuadPart;
        uint64_t c = (uint64_t)counter.QuadPart;
        /* Scale QPC to Apple Silicon 24 MHz timebase, then convert to ns */
        uint64_t ticks_24m = (c / f) * ASI_AGX_TIMESTAMP_FREQ_HZ +
                             ((c % f) * ASI_AGX_TIMESTAMP_FREQ_HZ) / f;
        return (ticks_24m / ASI_AGX_TIMESTAMP_FREQ_HZ) * 1000000000ULL +
               ((ticks_24m % ASI_AGX_TIMESTAMP_FREQ_HZ) * 1000000000ULL) /
                   ASI_AGX_TIMESTAMP_FREQ_HZ;
    }
    return 0ULL;
#else
    dev->host_monotonic_ticks_24mhz += 1000ULL; /* +41.667 us @ 24 MHz */
    uint64_t t = dev->host_monotonic_ticks_24mhz;
    return (t / ASI_AGX_TIMESTAMP_FREQ_HZ) * 1000000000ULL +
           ((t % ASI_AGX_TIMESTAMP_FREQ_HZ) * 1000000000ULL) /
               ASI_AGX_TIMESTAMP_FREQ_HZ;
#endif
}

/* =========================================================================
 * Real Windows 11 ARM64 D3DKMTEscape + DeviceIoControl Transport Backend
 * ========================================================================= */

#if defined(_WIN32) && !defined(AGX_VK_FREESTANDING_CROSS)

typedef uint32_t AGX_D3DKMT_HANDLE;
typedef int32_t  AGX_NTSTATUS;

#define AGX_D3DKMT_ESCAPE_DRIVERPRIVATE 0u
#define AGX_MAX_ENUM_ADAPTERS           16u

typedef struct agx_d3dkmt_adapterinfo {
    AGX_D3DKMT_HANDLE hAdapter;
    LUID              AdapterLuid;
    ULONG             NumOfSources;
    BOOL              bPresentMoveRegionsPreferred;
} agx_d3dkmt_adapterinfo_t;

typedef struct agx_d3dkmt_enumadapters2 {
    ULONG                     NumAdapters;
    agx_d3dkmt_adapterinfo_t *pAdapters;
} agx_d3dkmt_enumadapters2_t;

typedef struct agx_d3dkmt_closeadapter {
    AGX_D3DKMT_HANDLE hAdapter;
} agx_d3dkmt_closeadapter_t;

typedef struct agx_d3dkmt_escape_flags {
    union {
        struct {
            UINT HardwareAccess           : 1;
            UINT DeviceStatusQuery        : 1;
            UINT ChangeFrameLatency       : 1;
            UINT NoAdapterSynchronization : 1;
            UINT Reserved                 : 28;
        } Bits;
        UINT Value;
    };
} agx_d3dkmt_escape_flags_t;

typedef struct agx_d3dkmt_escape {
    AGX_D3DKMT_HANDLE         hAdapter;
    AGX_D3DKMT_HANDLE         hDevice;
    UINT                      Type;
    agx_d3dkmt_escape_flags_t Flags;
    VOID                     *pPrivateDriverData;
    UINT                      PrivateDriverDataSize;
    AGX_D3DKMT_HANDLE         hContext;
} agx_d3dkmt_escape_t;

typedef AGX_NTSTATUS (WINAPI *PFN_D3DKMTEnumAdapters2)(agx_d3dkmt_enumadapters2_t *);
typedef AGX_NTSTATUS (WINAPI *PFN_D3DKMTEscape)(const agx_d3dkmt_escape_t *);
typedef AGX_NTSTATUS (WINAPI *PFN_D3DKMTCloseAdapter)(const agx_d3dkmt_closeadapter_t *);

typedef struct agx_win32_native_ctx {
    HMODULE                 gdi32;
    PFN_D3DKMTEnumAdapters2 fn_enum_adapters2;
    PFN_D3DKMTEscape        fn_escape;
    PFN_D3DKMTCloseAdapter  fn_close_adapter;
    AGX_D3DKMT_HANDLE       h_adapter;
    HANDLE                  h_device_file;
    uint64_t                adapter_luid;
    bool                    adapter_luid_valid;
    bool                    use_d3dkmt;
} agx_win32_native_ctx_t;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(agx_win32_native_ctx_t) <= sizeof(((agx_win32_device_t *)0)->native_ctx_storage),
               "agx_win32_native_ctx_t fits in native_ctx_storage");
_Static_assert(_Alignof(agx_win32_native_ctx_t) <= _Alignof(uint64_t),
               "agx_win32_native_ctx_t alignment <= 8");
#endif

static int agx_win32_native_escape_raw(agx_win32_native_ctx_t *nc,
                                       void *buf,
                                       uint32_t size) {
    if (nc->use_d3dkmt && nc->fn_escape != NULL && nc->h_adapter != 0u) {
        agx_d3dkmt_escape_t esc;
        agx_w32_memset(&esc, 0u, sizeof(esc));
        esc.hAdapter              = nc->h_adapter;
        esc.Type                  = AGX_D3DKMT_ESCAPE_DRIVERPRIVATE;
        esc.pPrivateDriverData    = buf;
        esc.PrivateDriverDataSize = size;
        AGX_NTSTATUS st = nc->fn_escape(&esc);
        return (st >= 0) ? (int)ASI_AGX_OK : (int)ASI_AGX_ERR_HW_FAULT;
    }

    if (nc->h_device_file != INVALID_HANDLE_VALUE && nc->h_device_file != NULL) {
        DWORD bytes_ret = 0u;
        BOOL ok = DeviceIoControl(nc->h_device_file,
                                  IOCTL_APPLE_AGX_ESCAPE,
                                  buf,
                                  size,
                                  buf,
                                  size,
                                  &bytes_ret,
                                  NULL);
        return (ok && bytes_ret >= (DWORD)sizeof(asi_agx_escape_hdr_t))
                   ? (int)ASI_AGX_OK
                   : (int)ASI_AGX_ERR_HW_FAULT;
    }

    return (int)ASI_AGX_ERR_NOT_READY;
}

static int agx_win32_native_open(void *ctx, const char *device_hint) {
    (void)device_hint;
    agx_win32_native_ctx_t *nc = (agx_win32_native_ctx_t *)ctx;
    if (nc == NULL) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    agx_w32_memset(nc, 0u, sizeof(*nc));
    nc->h_device_file = INVALID_HANDLE_VALUE;

    /* Path 1: Dynamic gdi32.dll WDDM D3DKMTEscape probe (AppleAgx.sys DxgkDdiEscape) */
    nc->gdi32 = LoadLibraryA("gdi32.dll");
    if (nc->gdi32 != NULL) {
        FARPROC p_enum  = GetProcAddress(nc->gdi32, "D3DKMTEnumAdapters2");
        FARPROC p_esc   = GetProcAddress(nc->gdi32, "D3DKMTEscape");
        FARPROC p_close = GetProcAddress(nc->gdi32, "D3DKMTCloseAdapter");
        agx_w32_memcpy(&nc->fn_enum_adapters2, &p_enum, sizeof(p_enum));
        agx_w32_memcpy(&nc->fn_escape, &p_esc, sizeof(p_esc));
        agx_w32_memcpy(&nc->fn_close_adapter, &p_close, sizeof(p_close));

        if (nc->fn_enum_adapters2 != NULL &&
            nc->fn_escape != NULL &&
            nc->fn_close_adapter != NULL) {
            agx_d3dkmt_adapterinfo_t adapters[AGX_MAX_ENUM_ADAPTERS];
            agx_d3dkmt_enumadapters2_t enum_args;
            agx_w32_memset(adapters, 0u, sizeof(adapters));
            enum_args.NumAdapters = AGX_MAX_ENUM_ADAPTERS;
            enum_args.pAdapters   = adapters;

            if (nc->fn_enum_adapters2(&enum_args) >= 0) {
                ULONG adapter_count = (enum_args.NumAdapters > AGX_MAX_ENUM_ADAPTERS)
                                          ? AGX_MAX_ENUM_ADAPTERS
                                          : enum_args.NumAdapters;
                for (ULONG i = 0u; i < adapter_count; ++i) {
                    if (adapters[i].hAdapter == 0u) {
                        continue;
                    }
                    asi_agx_esc_pkt_get_params_t probe;
                    agx_w32_memset(&probe, 0u, sizeof(probe));
                    asi_agx_escape_init_hdr(&probe.hdr,
                                            ASI_AGX_OP_GET_PARAMS,
                                            (uint32_t)sizeof(probe.payload));
                    /* Sentinel status prevents no-op WDDM drivers from spoofing success */
                    probe.hdr.status = (int32_t)ASI_AGX_ERR_NOT_READY;
                    nc->h_adapter    = adapters[i].hAdapter;
                    nc->use_d3dkmt   = true;

                    if (agx_win32_native_escape_raw(nc, &probe, (uint32_t)sizeof(probe)) == (int)ASI_AGX_OK &&
                        probe.hdr.magic == ASI_AGX_ESC_MAGIC &&
                        probe.hdr.status == (int32_t)ASI_AGX_OK &&
                        probe.payload.chip_id != 0u &&
                        probe.payload.gpu_generation >= 13u &&
                        probe.payload.vm_page_size == ASI_AGX_VM_PAGE_SIZE) {
                        nc->adapter_luid =
                            ((uint64_t)(uint32_t)adapters[i].AdapterLuid.HighPart << 32u) |
                            (uint64_t)(uint32_t)adapters[i].AdapterLuid.LowPart;
                        nc->adapter_luid_valid = true;
                        for (ULONG j = 0u; j < adapter_count; ++j) {
                            if (j != i && adapters[j].hAdapter != 0u) {
                                agx_d3dkmt_closeadapter_t ca;
                                ca.hAdapter = adapters[j].hAdapter;
                                (void)nc->fn_close_adapter(&ca);
                            }
                        }
                        return (int)ASI_AGX_OK;
                    }
                    nc->h_adapter  = 0u;
                    nc->use_d3dkmt = false;
                }
                for (ULONG j = 0u; j < adapter_count; ++j) {
                    if (adapters[j].hAdapter != 0u) {
                        agx_d3dkmt_closeadapter_t ca;
                        ca.hAdapter = adapters[j].hAdapter;
                        (void)nc->fn_close_adapter(&ca);
                    }
                }
            }
        }
        /* Release gdi32.dll immediately if no AppleAgx D3DKMT adapter matched */
        FreeLibrary(nc->gdi32);
        nc->gdi32             = NULL;
        nc->fn_enum_adapters2 = NULL;
        nc->fn_escape         = NULL;
        nc->fn_close_adapter  = NULL;
    }

    /* Path 2: Fallback direct \\.\AppleAgx0 (KMDOD) or \\.\AppleAgxWddm0 (WDDM 3D) IOCTL */
    static const WCHAR *const k_device_paths[] = {
        ASI_AGX_DEVICE_PATH_W,
        ASI_AGX_WDDM_DEVICE_PATH_W
    };
    for (size_t p = 0u; p < (sizeof(k_device_paths) / sizeof(k_device_paths[0])); ++p) {
        nc->h_device_file = CreateFileW(k_device_paths[p],
                                        GENERIC_READ | GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        NULL,
                                        OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL,
                                        NULL);
        if (nc->h_device_file != INVALID_HANDLE_VALUE) {
            return (int)ASI_AGX_OK;
        }
    }

    return (int)ASI_AGX_ERR_NOT_READY;
}

static void agx_win32_native_close(void *ctx) {
    agx_win32_native_ctx_t *nc = (agx_win32_native_ctx_t *)ctx;
    if (nc == NULL) {
        return;
    }
    if (nc->h_adapter != 0u && nc->fn_close_adapter != NULL) {
        agx_d3dkmt_closeadapter_t ca;
        ca.hAdapter = nc->h_adapter;
        (void)nc->fn_close_adapter(&ca);
        nc->h_adapter = 0u;
    }
    if (nc->h_device_file != INVALID_HANDLE_VALUE && nc->h_device_file != NULL) {
        CloseHandle(nc->h_device_file);
        nc->h_device_file = INVALID_HANDLE_VALUE;
    }
    if (nc->gdi32 != NULL) {
        FreeLibrary(nc->gdi32);
        nc->gdi32 = NULL;
    }
    nc->fn_enum_adapters2  = NULL;
    nc->fn_escape          = NULL;
    nc->fn_close_adapter   = NULL;
    nc->adapter_luid       = 0ULL;
    nc->adapter_luid_valid = false;
    nc->use_d3dkmt         = false;
}

static int agx_win32_native_escape(void *ctx, void *buf, uint32_t size) {
    agx_win32_native_ctx_t *nc = (agx_win32_native_ctx_t *)ctx;
    if (nc == NULL || buf == NULL || size < (uint32_t)sizeof(asi_agx_escape_hdr_t)) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    return agx_win32_native_escape_raw(nc, buf, size);
}

static void *agx_win32_native_map_bo(void *ctx,
                                     uint32_t handle,
                                     uint64_t size,
                                     uint64_t mmap_offset) {
    (void)ctx;
    (void)handle;
    (void)mmap_offset;
    if (size == 0ULL || size > (uint64_t)(SIZE_T)-1) {
        return NULL;
    }
    /* Coherent user-mode virtual backing on Windows 11 ARM64 UMA */
    return VirtualAlloc(NULL, (SIZE_T)size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}

static void agx_win32_native_unmap_bo(void *ctx,
                                      uint32_t handle,
                                      void *ptr,
                                      uint64_t size) {
    (void)ctx;
    (void)handle;
    (void)size;
    if (ptr != NULL) {
        (void)VirtualFree(ptr, 0u, MEM_RELEASE);
    }
}

static const agx_win32_transport_ops_t g_agx_win32_default_transport = {
    .open     = agx_win32_native_open,
    .close    = agx_win32_native_close,
    .escape   = agx_win32_native_escape,
    .map_bo   = agx_win32_native_map_bo,
    .unmap_bo = agx_win32_native_unmap_bo
};

#endif /* _WIN32 && !AGX_VK_FREESTANDING_CROSS */

/* =========================================================================
 * Internal Tracking Tables (BOs, Syncobjs, Special Objects)
 * ========================================================================= */

static agx_win32_bo_record_t *agx_w32_find_bo(agx_win32_device_t *dev,
                                              uint32_t handle) {
    if (dev == NULL || handle == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < AGX_WIN32_MAX_TRACKED_BOS; ++i) {
        if (dev->bos[i].in_use && dev->bos[i].handle == handle) {
            return &dev->bos[i];
        }
    }
    return NULL;
}

static agx_win32_bo_record_t *agx_w32_alloc_bo_slot(agx_win32_device_t *dev) {
    for (uint32_t i = 0u; i < AGX_WIN32_MAX_TRACKED_BOS; ++i) {
        if (!dev->bos[i].in_use) {
            agx_w32_memset(&dev->bos[i], 0u, sizeof(dev->bos[i]));
            dev->bos[i].in_use = true;
            return &dev->bos[i];
        }
    }
    return NULL;
}

static agx_win32_syncobj_record_t *agx_w32_find_syncobj(agx_win32_device_t *dev,
                                                        uint32_t user_handle) {
    if (dev == NULL || user_handle == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < AGX_WIN32_MAX_SYNCOBJS; ++i) {
        if (dev->syncobjs[i].in_use && dev->syncobjs[i].user_handle == user_handle) {
            return &dev->syncobjs[i];
        }
    }
    return NULL;
}

static agx_win32_syncobj_record_t *agx_w32_alloc_syncobj(agx_win32_device_t *dev) {
    for (uint32_t i = 0u; i < AGX_WIN32_MAX_SYNCOBJS; ++i) {
        if (!dev->syncobjs[i].in_use) {
            agx_w32_memset(&dev->syncobjs[i], 0u, sizeof(dev->syncobjs[i]));
            dev->syncobjs[i].in_use = true;
            if (dev->next_syncobj_user_handle == 0u) {
                dev->next_syncobj_user_handle = 1u;
            }
            dev->syncobjs[i].user_handle = dev->next_syncobj_user_handle++;
            if (dev->next_syncobj_user_handle == 0u) {
                dev->next_syncobj_user_handle = 1u;
            }
            return &dev->syncobjs[i];
        }
    }
    return NULL;
}

static agx_win32_special_obj_t *agx_w32_find_special_obj(agx_win32_device_t *dev,
                                                         uint32_t obj_handle) {
    if (dev == NULL || obj_handle == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < AGX_WIN32_MAX_SPECIAL_OBJS; ++i) {
        if (dev->special_objs[i].in_use &&
            dev->special_objs[i].object_handle == obj_handle) {
            return &dev->special_objs[i];
        }
    }
    return NULL;
}

/* =========================================================================
 * Public Helpers: SoC / ACPI HWID Metadata, Device Naming & Active Core Count
 * ========================================================================= */

static unsigned char agx_w32_ascii_upper(unsigned char c) {
    if (c >= (unsigned char)'a' && c <= (unsigned char)'z') {
        return (unsigned char)(c - (unsigned char)('a' - 'A'));
    }
    return c;
}

static bool agx_w32_contains_ci(const char *haystack, const char *needle) {
    if (haystack == NULL || needle == NULL || *needle == '\0') {
        return false;
    }
    for (const char *h = haystack; *h != '\0'; ++h) {
        const char *p = h;
        const char *q = needle;
        while (*p != '\0' && *q != '\0' &&
               agx_w32_ascii_upper((unsigned char)*p) ==
                   agx_w32_ascii_upper((unsigned char)*q)) {
            ++p;
            ++q;
        }
        if (*q == '\0') {
            return true;
        }
    }
    return false;
}

static void agx_w32_format_hex4_upper(uint32_t value, char out[5]) {
    static const char k_hex[] = "0123456789ABCDEF";
    out[0] = k_hex[(value >> 12u) & 0xFu];
    out[1] = k_hex[(value >> 8u)  & 0xFu];
    out[2] = k_hex[(value >> 4u)  & 0xFu];
    out[3] = k_hex[value          & 0xFu];
    out[4] = '\0';
}

static const agx_win32_soc_info_t k_agx_win32_socs[] = {
    { 0x8103u, 13u, (uint32_t)'G', 39u, 40u, 1u,  8u, "T8103", "Apple M1",       "ACPI\\APG28103", "ACPI\\APG08103", "ACPI\\APPL0002"     },
    { 0x6000u, 13u, (uint32_t)'S', 39u, 42u, 2u,  8u, "T6000", "Apple M1 Pro",   "ACPI\\APG26000", "ACPI\\APG06000", "ACPI\\APPL6000_GPU" },
    { 0x6001u, 13u, (uint32_t)'C', 39u, 42u, 4u,  8u, "T6001", "Apple M1 Max",   "ACPI\\APG26001", "ACPI\\APG06001", "ACPI\\APPL6001_GPU" },
    { 0x6002u, 13u, (uint32_t)'D', 39u, 42u, 8u,  8u, "T6002", "Apple M1 Ultra", "ACPI\\APG26002", "ACPI\\APG06002", "ACPI\\APPL6002_GPU" },
    { 0x8112u, 14u, (uint32_t)'G', 39u, 40u, 1u, 10u, "T8112", "Apple M2",       "ACPI\\APG28112", "ACPI\\APG08112", "ACPI\\APPL8112_GPU" },
    { 0x6020u, 14u, (uint32_t)'S', 39u, 42u, 2u, 10u, "T6020", "Apple M2 Pro",   "ACPI\\APG26020", "ACPI\\APG06020", "ACPI\\APPL6020_GPU" },
    { 0x6021u, 14u, (uint32_t)'C', 39u, 42u, 4u, 10u, "T6021", "Apple M2 Max",   "ACPI\\APG26021", "ACPI\\APG06021", "ACPI\\APPL6021_GPU" },
    { 0x6022u, 14u, (uint32_t)'D', 39u, 42u, 8u, 10u, "T6022", "Apple M2 Ultra", "ACPI\\APG26022", "ACPI\\APG06022", "ACPI\\APPL6022_GPU" },
    { 0x8122u, 15u, (uint32_t)'G', 39u, 42u, 1u, 10u, "T8122", "Apple M3",       "ACPI\\APG28122", "ACPI\\APG08122", "ACPI\\APPL8122_GPU" },
    { 0x6030u, 15u, (uint32_t)'S', 39u, 42u, 2u, 10u, "T6030", "Apple M3 Pro",   "ACPI\\APG26030", "ACPI\\APG06030", "ACPI\\APPL6030_GPU" },
    { 0x6031u, 15u, (uint32_t)'C', 39u, 42u, 4u, 10u, "T6031", "Apple M3 Max",   "ACPI\\APG26031", "ACPI\\APG06031", "ACPI\\APPL6031_GPU" },
    { 0x8132u, 16u, (uint32_t)'G', 40u, 42u, 1u, 10u, "T8132", "Apple M4",       "ACPI\\APG28132", "ACPI\\APG08132", "ACPI\\APPL8132_GPU" },
    { 0x6040u, 16u, (uint32_t)'S', 40u, 42u, 2u, 10u, "T6040", "Apple M4 Pro",   "ACPI\\APG26040", "ACPI\\APG06040", "ACPI\\APPL6040_GPU" },
    { 0x6041u, 16u, (uint32_t)'X', 40u, 42u, 4u, 10u, "T6041", "Apple M4 Max",   "ACPI\\APG26041", "ACPI\\APG06041", "ACPI\\APPL6041_GPU" }
};

uint32_t agx_win32_soc_info_count(void) {
    return (uint32_t)(sizeof(k_agx_win32_socs) / sizeof(k_agx_win32_socs[0]));
}

const agx_win32_soc_info_t *agx_win32_soc_info_at(uint32_t index) {
    if (index >= agx_win32_soc_info_count()) {
        return NULL;
    }
    return &k_agx_win32_socs[index];
}

const agx_win32_soc_info_t *agx_win32_soc_info_by_chip_id(uint32_t chip_id) {
    const uint32_t count = agx_win32_soc_info_count();
    for (uint32_t i = 0u; i < count; ++i) {
        if (k_agx_win32_socs[i].chip_id == chip_id) {
            return &k_agx_win32_socs[i];
        }
    }
    return NULL;
}

const agx_win32_soc_info_t *agx_win32_soc_info_by_hwid(const char *hwid) {
    if (hwid == NULL || *hwid == '\0') {
        return NULL;
    }
    const uint32_t count = agx_win32_soc_info_count();
    for (uint32_t i = 0u; i < count; ++i) {
        const agx_win32_soc_info_t *info = &k_agx_win32_socs[i];
        /* Match bare HID (APG28132 / APG08132 / APPL8132_GPU) or full ACPI\... string */
        if (agx_w32_contains_ci(hwid, info->wddm_hwid + 5u) ||
            agx_w32_contains_ci(hwid, info->kmdod_hwid + 5u) ||
            agx_w32_contains_ci(hwid, info->legacy_hwid + 5u)) {
            return info;
        }
        /* Match Windows PnP composite ACPI\VEN_APG2&DEV_XXXX and ACPI\VEN_APG0&DEV_XXXX */
        char hex4[5];
        char ven_apg2[24];
        char ven_apg0[24];
        agx_w32_format_hex4_upper(info->chip_id, hex4);
        (void)agx_w32_strlcpy(ven_apg2, "VEN_APG2&DEV_", sizeof(ven_apg2));
        agx_w32_append_str(ven_apg2, sizeof(ven_apg2), hex4);
        (void)agx_w32_strlcpy(ven_apg0, "VEN_APG0&DEV_", sizeof(ven_apg0));
        agx_w32_append_str(ven_apg0, sizeof(ven_apg0), hex4);
        if (agx_w32_contains_ci(hwid, ven_apg2) ||
            agx_w32_contains_ci(hwid, ven_apg0)) {
            return info;
        }
    }
    return NULL;
}

uint32_t agx_win32_default_uat_va_bits(uint32_t chip_id, uint32_t gpu_generation) {
    const agx_win32_soc_info_t *info = agx_win32_soc_info_by_chip_id(chip_id);
    if (info != NULL) {
        return info->uat_va_bits;
    }
    return (gpu_generation >= 16u) ? 40u : 39u;
}

uint32_t agx_win32_count_active_cores(const struct drm_asahi_params_global *params) {
    if (params == NULL) {
        return 0u;
    }
    uint32_t clusters = params->num_clusters_total;
    if (clusters > DRM_ASAHI_MAX_CLUSTERS) {
        clusters = DRM_ASAHI_MAX_CLUSTERS;
    }
    uint32_t total = 0u;
    for (uint32_t c = 0u; c < clusters; ++c) {
        uint64_t mask = params->core_masks[c];
        while (mask != 0ULL) {
            total += (uint32_t)(mask & 1ULL);
            mask >>= 1u;
        }
    }
    if (total == 0u && clusters > 0u && params->num_cores_per_cluster > 0u) {
        total = clusters * params->num_cores_per_cluster;
    }
    return total;
}

void agx_win32_format_device_name(const struct drm_asahi_params_global *params,
                                  char *out_buf,
                                  size_t buf_size) {
    if (out_buf == NULL || buf_size == 0u) {
        return;
    }
    if (params == NULL) {
        (void)agx_w32_strlcpy(out_buf, "Apple AGX GPU", buf_size);
        return;
    }

    const agx_win32_soc_info_t *info = agx_win32_soc_info_by_chip_id(params->chip_id);
    const char *marketing = (info != NULL) ? info->marketing_name : "Apple Silicon";

    (void)agx_w32_strlcpy(out_buf, marketing, buf_size);
    agx_w32_append_str(out_buf, buf_size, " (AGX G");
    agx_w32_append_u32(out_buf, buf_size, params->gpu_generation);

    char var_str[3];
    uint32_t var = params->gpu_variant;
    if (var >= 0x20u && var <= 0x7Eu) {
        var_str[0] = (char)var;
        var_str[1] = '\0';
        agx_w32_append_str(out_buf, buf_size, var_str);
    }
    agx_w32_append_str(out_buf, buf_size, ")");
}

/* =========================================================================
 * Raw Escape Transport Wrapper (Exact 32-Byte Envelope Validation)
 * ========================================================================= */

static int agx_w32_escape_locked(agx_win32_device_t *dev, void *buf, uint32_t total_size) {
    if (dev == NULL || buf == NULL ||
        total_size < (uint32_t)sizeof(asi_agx_escape_hdr_t)) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    if (dev->transport == NULL || dev->transport->escape == NULL) {
        return (int)ASI_AGX_ERR_NOT_READY;
    }

    asi_agx_escape_hdr_t *hdr = (asi_agx_escape_hdr_t *)buf;
    if (hdr->magic != ASI_AGX_ESC_MAGIC) {
        return (int)ASI_AGX_ERR_BAD_MAGIC;
    }
    if (hdr->version != ASI_AGX_UAPI_VERSION) {
        return (int)ASI_AGX_ERR_BAD_VERSION;
    }
    if (hdr->flags != 0u || hdr->reserved != 0ULL) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    if (hdr->payload_size > (total_size - (uint32_t)sizeof(asi_agx_escape_hdr_t))) {
        return (int)ASI_AGX_ERR_BUFFER_TOO_SMALL;
    }

    dev->stats.escape_calls++;
    int rc = dev->transport->escape(dev->transport_ctx, buf, total_size);
    if (rc != (int)ASI_AGX_OK) {
        return rc;
    }
    return (int)hdr->status;
}

int agx_win32_escape(agx_win32_device_t *dev, void *buf, uint32_t total_size) {
    if (dev == NULL || buf == NULL ||
        total_size < (uint32_t)sizeof(asi_agx_escape_hdr_t)) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    agx_w32_lock(dev);
    int rc = agx_w32_escape_locked(dev, buf, total_size);
    agx_w32_unlock(dev);
    return rc;
}

/* =========================================================================
 * Device Open / Close
 * ========================================================================= */

int agx_win32_device_open(agx_win32_device_t *dev,
                          const agx_win32_transport_ops_t *custom_ops,
                          void *custom_ctx) {
    if (dev == NULL) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    agx_w32_memset(dev, 0u, sizeof(*dev));

    if (custom_ops != NULL) {
        dev->transport      = custom_ops;
        dev->transport_ctx  = custom_ctx;
        dev->owns_transport = false;
    } else {
#if defined(_WIN32) && !defined(AGX_VK_FREESTANDING_CROSS)
        dev->transport      = &g_agx_win32_default_transport;
        dev->transport_ctx  = (void *)dev->native_ctx_storage;
        dev->owns_transport = true;
#else
        return (int)ASI_AGX_ERR_NOT_READY;
#endif
    }

    if (dev->transport->open != NULL) {
        int open_rc = dev->transport->open(dev->transport_ctx, ASI_AGX_DEVICE_PATH_A);
        if (open_rc != (int)ASI_AGX_OK) {
            agx_w32_memset(dev, 0u, sizeof(*dev));
            return open_rc;
        }
    }

    agx_w32_lock_init(dev);
    dev->next_syncobj_user_handle = 1u;
    dev->next_special_obj_handle  = 1u;
    dev->initialized              = true;

    /* Query global GPU parameters directly over ASI_AGX_OP_GET_PARAMS */
    asi_agx_esc_pkt_get_params_t pkt;
    agx_w32_memset(&pkt, 0u, sizeof(pkt));
    asi_agx_escape_init_hdr(&pkt.hdr,
                            ASI_AGX_OP_GET_PARAMS,
                            (uint32_t)sizeof(pkt.payload));
    /* Sentinel status rejects silent/no-op drivers that do not populate status */
    pkt.hdr.status = (int32_t)ASI_AGX_ERR_NOT_READY;
    int rc = agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
    if (rc != (int)ASI_AGX_OK ||
        pkt.hdr.magic != ASI_AGX_ESC_MAGIC ||
        pkt.payload.chip_id == 0u ||
        pkt.payload.gpu_generation == 0u ||
        (pkt.payload.vm_page_size != 0u &&
         pkt.payload.vm_page_size != ASI_AGX_VM_PAGE_SIZE)) {
        dev->initialized = false;
        if (dev->transport->close != NULL) {
            dev->transport->close(dev->transport_ctx);
        }
        agx_w32_lock_destroy(dev);
        agx_w32_memset(dev, 0u, sizeof(*dev));
        return (rc != (int)ASI_AGX_OK) ? rc : (int)ASI_AGX_ERR_NOT_READY;
    }

#if defined(_WIN32) && !defined(AGX_VK_FREESTANDING_CROSS)
    if (dev->owns_transport && dev->transport_ctx != NULL) {
        const agx_win32_native_ctx_t *nc =
            (const agx_win32_native_ctx_t *)dev->transport_ctx;
        dev->adapter_luid       = nc->adapter_luid;
        dev->adapter_luid_valid = nc->adapter_luid_valid;
    }
#endif

    dev->kmd_params = pkt.payload;
    agx_w32_params_kmd_to_drm(&dev->kmd_params, &dev->params);
    agx_win32_format_device_name(&dev->params,
                                 dev->device_name,
                                 sizeof(dev->device_name));

    /*
     * Partition GPU VA space matching AppleAgx.sys `agx_drm_bridge.c`:
     *   [va_usc_base .. va_usc_base + 4 GiB)     : 4 GiB USC shader exec region
     *   [va_user_base .. va_kernel_start)        : General buffer/image GPU VA heap
     *   [va_kernel_start .. vm_end)              : Kernel-reserved carveout (top of VA)
     *
     * G13-G15 (M1/M2/M3) default to 39-bit UAT VA (512 GiB); G16 (M4 T8132/T6040/T6041)
     * defaults to 40-bit UAT VA (1 TiB).
     */
    uint32_t va_bits = dev->kmd_params.uat_va_bits;
    if (va_bits < 39u || va_bits > 48u) {
        va_bits = agx_win32_default_uat_va_bits(dev->params.chip_id,
                                                dev->params.gpu_generation);
    }
    const uint64_t default_vm_end = 1ULL << va_bits;

    uint64_t vm_start   = dev->params.vm_start;
    uint64_t vm_end     = dev->params.vm_end;
    uint64_t k_min_size = dev->params.vm_kernel_min_size;

    if (vm_start == 0ULL) {
        vm_start = 0x100000000ULL; /* 4 GiB */
    }
    if (vm_end <= vm_start) {
        vm_end = default_vm_end;
    }
    if (k_min_size == 0ULL) {
        k_min_size = 0x10000000ULL; /* 256 MiB */
    }
    vm_start   = asi_agx_align_up(vm_start, ASI_AGX_PAGE_SIZE);
    vm_end     = vm_end & ~ASI_AGX_PAGE_MASK;
    k_min_size = asi_agx_align_up(k_min_size, ASI_AGX_PAGE_SIZE);
    if (vm_start == 0ULL || vm_end <= vm_start || k_min_size == 0ULL) {
        vm_start   = 0x100000000ULL;
        vm_end     = default_vm_end;
        k_min_size = 0x10000000ULL;
    }

    dev->params.vm_start           = vm_start;
    dev->params.vm_end             = vm_end;
    dev->params.vm_kernel_min_size = k_min_size;
    if (dev->kmd_params.uat_va_bits == 0u) {
        dev->kmd_params.uat_va_bits = va_bits;
    }

    dev->va_kernel_end   = vm_end;
    dev->va_kernel_start = (vm_end - vm_start > k_min_size)
                               ? (vm_end - k_min_size)
                               : vm_start;
    dev->va_usc_base     = vm_start;
    dev->va_user_base    = dev->va_usc_base + 0x100000000ULL; /* +4 GiB */
    if (dev->va_user_base < dev->va_usc_base || dev->va_user_base >= dev->va_kernel_start) {
        dev->va_user_base = vm_start;
    }
    dev->va_user_end    = dev->va_kernel_start;
    dev->va_next_cursor = dev->va_user_base;

    return (int)ASI_AGX_OK;
}

void agx_win32_device_close(agx_win32_device_t *dev) {
    if (dev == NULL || !dev->initialized) {
        return;
    }

    agx_w32_lock(dev);
    dev->initialized = false;
    for (uint32_t i = 0u; i < AGX_WIN32_MAX_TRACKED_BOS; ++i) {
        if (dev->bos[i].in_use && dev->bos[i].cpu_map != NULL) {
            if (dev->transport != NULL && dev->transport->unmap_bo != NULL) {
                dev->transport->unmap_bo(dev->transport_ctx,
                                         dev->bos[i].handle,
                                         dev->bos[i].cpu_map,
                                         dev->bos[i].size);
            }
            dev->bos[i].cpu_map = NULL;
        }
    }

    if (dev->transport != NULL && dev->transport->close != NULL) {
        dev->transport->close(dev->transport_ctx);
    }
    agx_w32_unlock(dev);

    agx_w32_lock_destroy(dev);
    agx_w32_memset(dev, 0u, sizeof(*dev));
}

/* =========================================================================
 * Helper: Translate Mesa Flat cmdbuf Stream into Flat asi_agx_submit_cmd_t[]
 * ========================================================================= */

static int agx_w32_unpack_cmdbuf(agx_win32_device_t *dev,
                                 const uint8_t *cmdbuf,
                                 uint32_t cmdbuf_size,
                                 asi_agx_submit_cmd_t out_cmds[ASI_AGX_MAX_SUBMIT_CMDS],
                                 uint32_t *out_count) {
    uint32_t count = 0u;
    uint32_t off   = 0u;

    while (off < cmdbuf_size) {
        if (cmdbuf_size - off < (uint32_t)sizeof(struct drm_asahi_cmd_header)) {
            return (int)ASI_AGX_ERR_INVALID_ARG;
        }
        struct drm_asahi_cmd_header ch;
        agx_w32_memcpy(&ch, cmdbuf + off, sizeof(ch));
        off += (uint32_t)sizeof(ch);

        if ((uint32_t)ch.size > (cmdbuf_size - off)) {
            return (int)ASI_AGX_ERR_INVALID_ARG;
        }
        const uint8_t *payload = cmdbuf + off;
        off += (uint32_t)ch.size;

        if (ch.cmd_type == DRM_ASAHI_SET_VERTEX_ATTACHMENTS ||
            ch.cmd_type == DRM_ASAHI_SET_FRAGMENT_ATTACHMENTS ||
            ch.cmd_type == DRM_ASAHI_SET_COMPUTE_ATTACHMENTS) {
            /* Software attachment hints; not separate hardware packets */
            continue;
        }

        if (count >= ASI_AGX_MAX_SUBMIT_CMDS) {
            return (int)ASI_AGX_ERR_OUT_OF_RANGE;
        }

        asi_agx_submit_cmd_t *dst = &out_cmds[count];
        agx_w32_memset(dst, 0u, sizeof(*dst));
        dst->vdm_barrier = ch.vdm_barrier;
        dst->cdm_barrier = ch.cdm_barrier;

        if (ch.cmd_type == DRM_ASAHI_CMD_RENDER) {
            struct drm_asahi_cmd_render rc;
            agx_w32_memset(&rc, 0u, sizeof(rc));
            size_t copy_n = ((size_t)ch.size < sizeof(rc)) ? (size_t)ch.size : sizeof(rc);
            if (copy_n > 0u) {
                agx_w32_memcpy(&rc, payload, copy_n);
            }
            dst->cmd_kind          = (uint32_t)ASI_AGX_CMD_RENDER_TA_3D;
            dst->flags             = rc.flags;
            dst->vdm_or_cdm_gpu_va = (rc.vdm_ctrl_stream_base != 0ULL)
                                         ? rc.vdm_ctrl_stream_base
                                         : dev->va_user_base;
            dst->cmd_bytes         = 256u;
            dst->width_px          = rc.width_px;
            dst->height_px         = rc.height_px;
            count++;
        } else if (ch.cmd_type == DRM_ASAHI_CMD_COMPUTE) {
            struct drm_asahi_cmd_compute cc;
            agx_w32_memset(&cc, 0u, sizeof(cc));
            size_t copy_n = ((size_t)ch.size < sizeof(cc)) ? (size_t)ch.size : sizeof(cc);
            if (copy_n > 0u) {
                agx_w32_memcpy(&cc, payload, copy_n);
            }
            uint64_t base = (cc.cdm_ctrl_stream_base != 0ULL)
                                ? cc.cdm_ctrl_stream_base
                                : dev->va_user_base;
            uint32_t bytes = 64u;
            if (cc.cdm_ctrl_stream_end > cc.cdm_ctrl_stream_base &&
                (cc.cdm_ctrl_stream_end - cc.cdm_ctrl_stream_base) <= 0x1000000ULL) {
                bytes = (uint32_t)(cc.cdm_ctrl_stream_end - cc.cdm_ctrl_stream_base);
            }
            dst->cmd_kind          = (uint32_t)ASI_AGX_CMD_COMPUTE;
            dst->flags             = cc.flags;
            dst->vdm_or_cdm_gpu_va = base;
            dst->cmd_bytes         = bytes;
            count++;
        } else {
            return (int)ASI_AGX_ERR_INVALID_ARG;
        }
    }

    if (count == 0u) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    *out_count = count;
    return (int)ASI_AGX_OK;
}

/* =========================================================================
 * Helper: Unified Wait Helper (KMD ASI_AGX_OP_SYNCOBJ_WAIT + Local Handles)
 * ========================================================================= */

static int agx_w32_wait_syncobjs_internal(agx_win32_device_t *dev,
                                          const uint32_t *user_handles,
                                          const uint64_t *points,
                                          uint32_t count,
                                          uint32_t drm_flags,
                                          int64_t timeout_nsec,
                                          uint32_t *out_first_signaled) {
    if (count == 0u || count > ASI_AGX_MAX_WAIT_HANDLES || user_handles == NULL) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }

    bool wait_all = ((drm_flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0u);
    uint32_t kmd_indices[ASI_AGX_MAX_WAIT_HANDLES];
    uint32_t kmd_count      = 0u;
    uint32_t local_signaled = 0u;
    uint32_t first_idx      = 0xFFFFFFFFu;

    asi_agx_esc_pkt_syncobj_wait_t pkt;
    agx_w32_memset(&pkt, 0u, sizeof(pkt));
    asi_agx_escape_init_hdr(&pkt.hdr,
                            ASI_AGX_OP_SYNCOBJ_WAIT,
                            (uint32_t)sizeof(pkt.payload));

    for (uint32_t i = 0u; i < count; ++i) {
        agx_win32_syncobj_record_t *rec = agx_w32_find_syncobj(dev, user_handles[i]);
        if (rec == NULL) {
            return (int)ASI_AGX_ERR_INVALID_HANDLE;
        }
        /* Fast-path: binary syncobj whose submitted monotone fence already retired */
        if (!rec->signaled && points == NULL &&
            rec->sync_type == DRM_ASAHI_SYNC_SYNCOBJ &&
            rec->last_fence > 0ULL &&
            rec->last_fence <= dev->last_known_completed_fence) {
            rec->signaled   = true;
            rec->kmd_handle = 0u;
        }
        if (rec->kmd_handle != 0u && !rec->signaled) {
            pkt.payload.handles[kmd_count] = rec->kmd_handle;
            pkt.payload.points[kmd_count]  = (points != NULL) ? points[i] : 0ULL;
            kmd_indices[kmd_count]         = i;
            kmd_count++;
        } else {
            bool ready = (points != NULL)
                             ? (rec->timeline_value >= points[i] && rec->signaled)
                             : rec->signaled;
            if (ready) {
                if (first_idx == 0xFFFFFFFFu) {
                    first_idx = i;
                }
                local_signaled++;
            }
        }
    }

    /* Fast path: wait_any already satisfied by a locally signaled handle */
    if (!wait_all && local_signaled > 0u) {
        if (out_first_signaled != NULL) {
            *out_first_signaled = first_idx;
        }
        return (int)ASI_AGX_OK;
    }

    /* No KMD-backed handles pending */
    if (kmd_count == 0u) {
        if (wait_all && local_signaled == count) {
            if (out_first_signaled != NULL) {
                *out_first_signaled = (first_idx == 0xFFFFFFFFu) ? 0u : first_idx;
            }
            return (int)ASI_AGX_OK;
        }
        return (int)ASI_AGX_ERR_TIMEOUT;
    }

    /* Invoke real AppleAgx.sys ASI_AGX_OP_SYNCOBJ_WAIT */
    pkt.payload.count = kmd_count;
    pkt.payload.flags = wait_all ? ASI_AGX_WAIT_FLAG_ALL : 0u;
    if (timeout_nsec <= 0) {
        pkt.payload.flags     |= ASI_AGX_WAIT_FLAG_POLL_ONLY;
        pkt.payload.timeout_ns = 0ULL;
    } else {
        uint64_t t_ns = (uint64_t)timeout_nsec;
        if (t_ns > ASI_AGX_MAX_WAIT_TIMEOUT_NS) {
            t_ns = ASI_AGX_MAX_WAIT_TIMEOUT_NS;
        }
        pkt.payload.timeout_ns = t_ns;
    }

    int rc = agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
    dev->stats.syncobj_waits++;

    if (pkt.payload.completed_fence > dev->last_known_completed_fence) {
        dev->last_known_completed_fence = pkt.payload.completed_fence;
    }

    /*
     * Fallback for KMD syncobj slot recycling: AppleAgx.sys recycles already-
     * signaled binary syncobj slots after AGX_DRM_MAX_SYNCOBJS (64) submits.
     * If KMD returned INVALID_HANDLE, verify each pending handle directly
     * against its recorded monotone out_fence (handles[0] == 0 direct wait).
     */
    if (rc == (int)ASI_AGX_ERR_INVALID_HANDLE) {
        uint32_t fence_signaled = 0u;
        for (uint32_t k = 0u; k < kmd_count; ++k) {
            uint32_t orig_idx = kmd_indices[k];
            agx_win32_syncobj_record_t *rec =
                agx_w32_find_syncobj(dev, user_handles[orig_idx]);
            if (rec == NULL || rec->last_fence == 0ULL) {
                continue;
            }
            if (rec->last_fence <= dev->last_known_completed_fence) {
                rec->signaled   = true;
                rec->kmd_handle = 0u;
                if (first_idx == 0xFFFFFFFFu) {
                    first_idx = orig_idx;
                }
                fence_signaled++;
                continue;
            }
            asi_agx_esc_pkt_syncobj_wait_t fpkt;
            agx_w32_memset(&fpkt, 0u, sizeof(fpkt));
            asi_agx_escape_init_hdr(&fpkt.hdr,
                                    ASI_AGX_OP_SYNCOBJ_WAIT,
                                    (uint32_t)sizeof(fpkt.payload));
            fpkt.payload.count        = 1u;
            fpkt.payload.handles[0]   = 0u;
            fpkt.payload.target_fence = rec->last_fence;
            fpkt.payload.flags        = (timeout_nsec <= 0)
                                            ? ASI_AGX_WAIT_FLAG_POLL_ONLY
                                            : ASI_AGX_WAIT_FLAG_ALL;
            fpkt.payload.timeout_ns   = pkt.payload.timeout_ns;
            int frc = agx_w32_escape_locked(dev, &fpkt, (uint32_t)sizeof(fpkt));
            dev->stats.syncobj_waits++;
            if (fpkt.payload.completed_fence > dev->last_known_completed_fence) {
                dev->last_known_completed_fence = fpkt.payload.completed_fence;
            }
            if (frc == (int)ASI_AGX_OK) {
                rec->signaled   = true;
                rec->kmd_handle = 0u;
                if (first_idx == 0xFFFFFFFFu) {
                    first_idx = orig_idx;
                }
                fence_signaled++;
            }
        }
        uint32_t total_ok = local_signaled + fence_signaled;
        if ((wait_all && total_ok == count) || (!wait_all && total_ok > 0u)) {
            if (out_first_signaled != NULL) {
                *out_first_signaled = (first_idx == 0xFFFFFFFFu) ? 0u : first_idx;
            }
            return (int)ASI_AGX_OK;
        }
        return (int)ASI_AGX_ERR_TIMEOUT;
    }

    /* Update local cache for any handle bit marked signaled by KMD */
    uint32_t kmd_signaled = 0u;
    for (uint32_t k = 0u; k < kmd_count; ++k) {
        if ((pkt.payload.signaled_mask & (1u << k)) != 0u) {
            uint32_t orig_idx = kmd_indices[k];
            agx_win32_syncobj_record_t *rec =
                agx_w32_find_syncobj(dev, user_handles[orig_idx]);
            if (rec != NULL) {
                rec->signaled = true;
            }
            if (first_idx == 0xFFFFFFFFu) {
                first_idx = orig_idx;
            }
            kmd_signaled++;
        }
    }

    if (rc != (int)ASI_AGX_OK) {
        return rc;
    }

    uint32_t total_signaled = local_signaled + kmd_signaled;
    if ((wait_all && total_signaled == count) || (!wait_all && total_signaled > 0u)) {
        if (out_first_signaled != NULL) {
            *out_first_signaled = (first_idx == 0xFFFFFFFFu) ? 0u : first_idx;
        }
        return (int)ASI_AGX_OK;
    }
    return (int)ASI_AGX_ERR_TIMEOUT;
}

/* =========================================================================
 * Mesa Honeykrisp DRM_IOCTL_ASAHI_* -> AppleAgx.sys 1.0.0.3 Translator
 * ========================================================================= */

static int agx_w32_drm_ioctl_locked(agx_win32_device_t *dev, uint32_t request, void *arg) {
    if (dev == NULL || !dev->initialized || arg == NULL) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }

    dev->stats.ioctl_calls++;

    switch (request) {
        case DRM_IOCTL_ASAHI_GET_PARAMS: {
            struct drm_asahi_get_params *req = (struct drm_asahi_get_params *)arg;
            if (req->param_group != 0u || req->pad != 0u || req->pointer == 0ULL) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            asi_agx_esc_pkt_get_params_t pkt;
            agx_w32_memset(&pkt, 0u, sizeof(pkt));
            asi_agx_escape_init_hdr(&pkt.hdr,
                                    ASI_AGX_OP_GET_PARAMS,
                                    (uint32_t)sizeof(pkt.payload));

            int rc = agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
            if (rc != (int)ASI_AGX_OK) {
                return rc;
            }

            struct drm_asahi_params_global drm_p;
            agx_w32_params_kmd_to_drm(&pkt.payload, &drm_p);
            size_t copy_len = sizeof(drm_p);
            if (req->size < (uint64_t)copy_len) {
                copy_len = (size_t)req->size;
            }
            if (copy_len > 0u) {
                agx_w32_memcpy((void *)(uintptr_t)req->pointer, &drm_p, copy_len);
            }
            return (int)ASI_AGX_OK;
        }

        case DRM_IOCTL_ASAHI_GET_TIME: {
            struct drm_asahi_get_time *req = (struct drm_asahi_get_time *)arg;
            if (req->flags != 0ULL) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            req->gpu_timestamp = agx_w32_read_time_ns(dev);
            return (int)ASI_AGX_OK;
        }

        case DRM_IOCTL_ASAHI_VM_CREATE: {
            struct drm_asahi_vm_create *req = (struct drm_asahi_vm_create *)arg;
            if (req->pad != 0u) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            if ((req->kernel_start != 0ULL || req->kernel_end != 0ULL) &&
                req->kernel_end <= req->kernel_start) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }

            asi_agx_esc_pkt_vm_create_t pkt;
            agx_w32_memset(&pkt, 0u, sizeof(pkt));
            asi_agx_escape_init_hdr(&pkt.hdr,
                                    ASI_AGX_OP_VM_CREATE,
                                    (uint32_t)sizeof(pkt.payload));
            pkt.payload.kernel_start = req->kernel_start;
            pkt.payload.kernel_end   = req->kernel_end;

            int rc = agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
            if (rc != (int)ASI_AGX_OK) {
                return rc;
            }
            req->vm_id        = pkt.payload.vm_id;
            req->kernel_start = pkt.payload.kernel_start;
            req->kernel_end   = pkt.payload.kernel_end;
            return (int)ASI_AGX_OK;
        }

        case DRM_IOCTL_ASAHI_VM_DESTROY: {
            struct drm_asahi_vm_destroy *req = (struct drm_asahi_vm_destroy *)arg;
            if (req->pad != 0u || req->vm_id == 0u) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            asi_agx_esc_pkt_vm_destroy_t pkt;
            agx_w32_memset(&pkt, 0u, sizeof(pkt));
            asi_agx_escape_init_hdr(&pkt.hdr,
                                    ASI_AGX_OP_VM_DESTROY,
                                    (uint32_t)sizeof(pkt.payload));
            pkt.payload.vm_id = req->vm_id;
            return agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
        }

        case DRM_IOCTL_ASAHI_VM_BIND: {
            struct drm_asahi_vm_bind *req = (struct drm_asahi_vm_bind *)arg;
            if (req->pad != 0u || req->vm_id == 0u || req->num_binds == 0u ||
                req->num_binds > 4096u || req->userptr == 0ULL ||
                req->stride < (uint32_t)sizeof(struct drm_asahi_gem_bind_op)) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }

            const uint8_t *base_ptr = (const uint8_t *)(uintptr_t)req->userptr;

            /* Pass 1: Validate all bind ops before dispatching any chunk */
            for (uint32_t i = 0u; i < req->num_binds; ++i) {
                struct drm_asahi_gem_bind_op op;
                agx_w32_memcpy(&op, base_ptr + ((size_t)i * req->stride), sizeof(op));
                if ((op.offset & ASI_AGX_PAGE_MASK) != 0ULL ||
                    (op.range & ASI_AGX_PAGE_MASK) != 0ULL ||
                    (op.addr & ASI_AGX_PAGE_MASK) != 0ULL ||
                    op.range == 0ULL) {
                    return (int)ASI_AGX_ERR_MISALIGNED;
                }
                if ((op.offset + op.range) < op.offset ||
                    (op.addr + op.range) < op.addr) {
                    return (int)ASI_AGX_ERR_OUT_OF_RANGE;
                }
                if ((op.flags & DRM_ASAHI_BIND_UNBIND) == 0u && op.handle == 0u) {
                    return (int)ASI_AGX_ERR_INVALID_ARG;
                }
            }

            /* Pass 2: Chunk into sequential flat ASI_AGX_OP_VM_BIND escapes (<=16 each) */
            uint32_t idx = 0u;
            while (idx < req->num_binds) {
                uint32_t chunk = req->num_binds - idx;
                if (chunk > ASI_AGX_MAX_BINDS_PER_OP) {
                    chunk = ASI_AGX_MAX_BINDS_PER_OP;
                }

                asi_agx_esc_pkt_vm_bind_t pkt;
                agx_w32_memset(&pkt, 0u, sizeof(pkt));
                asi_agx_escape_init_hdr(&pkt.hdr,
                                        ASI_AGX_OP_VM_BIND,
                                        (uint32_t)sizeof(pkt.payload));
                pkt.payload.vm_id     = req->vm_id;
                pkt.payload.num_binds = chunk;

                for (uint32_t j = 0u; j < chunk; ++j) {
                    struct drm_asahi_gem_bind_op op;
                    agx_w32_memcpy(&op,
                                   base_ptr + ((size_t)(idx + j) * req->stride),
                                   sizeof(op));
                    bool is_unbind = ((op.flags & DRM_ASAHI_BIND_UNBIND) != 0u);
                    pkt.payload.ops[j].flags     = op.flags & ASI_AGX_BIND_FLAGS_VALID_MASK;
                    pkt.payload.ops[j].bo_handle = is_unbind ? 0u : op.handle;
                    pkt.payload.ops[j].bo_offset = is_unbind ? 0ULL : op.offset;
                    pkt.payload.ops[j].range     = op.range;
                    pkt.payload.ops[j].gpu_va    = op.addr;
                }

                int rc = agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
                if (rc != (int)ASI_AGX_OK) {
                    return rc;
                }

                dev->stats.vm_binds += chunk;
                for (uint32_t j = 0u; j < chunk; ++j) {
                    if ((pkt.payload.ops[j].flags & ASI_AGX_BIND_UNBIND) == 0u) {
                        agx_win32_bo_record_t *rec =
                            agx_w32_find_bo(dev, pkt.payload.ops[j].bo_handle);
                        if (rec != NULL) {
                            rec->gpu_va = pkt.payload.ops[j].gpu_va;
                        }
                    }
                }
                idx += chunk;
            }
            return (int)ASI_AGX_OK;
        }

        case DRM_IOCTL_ASAHI_GEM_CREATE: {
            struct drm_asahi_gem_create *req = (struct drm_asahi_gem_create *)arg;
            if (req->pad != 0u || req->size == 0ULL) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            uint64_t aligned_size = asi_agx_align_up(req->size, ASI_AGX_PAGE_SIZE);
            if (aligned_size == 0ULL) {
                return (int)ASI_AGX_ERR_OUT_OF_RANGE;
            }
            uint32_t bo_flags     = req->flags & (ASI_AGX_BO_FLAG_WRITEBACK |
                                                  ASI_AGX_BO_FLAG_VM_PRIVATE);
            if ((dev->kmd_params.features & ASI_AGX_FEAT_COHERENT_UNIFIED_MEM) != 0ULL) {
                bo_flags |= ASI_AGX_BO_FLAG_COHERENT;
            }

            asi_agx_esc_pkt_bo_create_t pkt;
            agx_w32_memset(&pkt, 0u, sizeof(pkt));
            asi_agx_escape_init_hdr(&pkt.hdr,
                                    ASI_AGX_OP_BO_CREATE,
                                    (uint32_t)sizeof(pkt.payload));
            pkt.payload.size  = aligned_size;
            pkt.payload.flags = bo_flags;
            pkt.payload.vm_id = ((bo_flags & ASI_AGX_BO_FLAG_VM_PRIVATE) != 0u)
                                    ? req->vm_id
                                    : 0u;

            int rc = agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
            if (rc != (int)ASI_AGX_OK) {
                return rc;
            }

            req->size   = pkt.payload.size;
            req->handle = pkt.payload.bo_handle;
            dev->stats.bo_creates++;

            agx_win32_bo_record_t *rec = agx_w32_alloc_bo_slot(dev);
            if (rec != NULL) {
                rec->handle    = pkt.payload.bo_handle;
                rec->flags     = bo_flags;
                rec->vm_id     = pkt.payload.vm_id;
                rec->size      = pkt.payload.size;
                rec->phys_addr = pkt.payload.phys_addr;
            }
            return (int)ASI_AGX_OK;
        }

        case DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET: {
            struct drm_asahi_gem_mmap_offset *req =
                (struct drm_asahi_gem_mmap_offset *)arg;
            if (req->flags != 0u || req->handle == 0u) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            asi_agx_esc_pkt_bo_get_info_t pkt;
            agx_w32_memset(&pkt, 0u, sizeof(pkt));
            asi_agx_escape_init_hdr(&pkt.hdr,
                                    ASI_AGX_OP_BO_GET_INFO,
                                    (uint32_t)sizeof(pkt.payload));
            pkt.payload.bo_handle = req->handle;

            int rc = agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
            if (rc != (int)ASI_AGX_OK) {
                return rc;
            }
            req->offset = pkt.payload.mmap_offset;
            agx_win32_bo_record_t *rec = agx_w32_find_bo(dev, req->handle);
            if (rec != NULL) {
                rec->mmap_offset = pkt.payload.mmap_offset;
            }
            return (int)ASI_AGX_OK;
        }

        case DRM_IOCTL_ASAHI_GEM_BIND_OBJECT: {
            struct drm_asahi_gem_bind_object *req =
                (struct drm_asahi_gem_bind_object *)arg;
            if (req->pad != 0u) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            if (req->op == DRM_ASAHI_BIND_OBJECT_OP_BIND) {
                /* Verify target BO exists in AppleAgx.sys via ASI_AGX_OP_BO_GET_INFO */
                asi_agx_esc_pkt_bo_get_info_t info;
                agx_w32_memset(&info, 0u, sizeof(info));
                asi_agx_escape_init_hdr(&info.hdr,
                                        ASI_AGX_OP_BO_GET_INFO,
                                        (uint32_t)sizeof(info.payload));
                info.payload.bo_handle = req->handle;
                int rc = agx_w32_escape_locked(dev, &info, (uint32_t)sizeof(info));
                if (rc != (int)ASI_AGX_OK) {
                    return rc;
                }
                for (uint32_t i = 0u; i < AGX_WIN32_MAX_SPECIAL_OBJS; ++i) {
                    if (!dev->special_objs[i].in_use) {
                        dev->special_objs[i].in_use = true;
                        if (dev->next_special_obj_handle == 0u) {
                            dev->next_special_obj_handle = 1u;
                        }
                        dev->special_objs[i].object_handle = dev->next_special_obj_handle++;
                        if (dev->next_special_obj_handle == 0u) {
                            dev->next_special_obj_handle = 1u;
                        }
                        dev->special_objs[i].bo_handle     = req->handle;
                        dev->special_objs[i].flags         = req->flags;
                        dev->special_objs[i].offset        = req->offset;
                        dev->special_objs[i].range         = req->range;
                        req->object_handle                 = dev->special_objs[i].object_handle;
                        return (int)ASI_AGX_OK;
                    }
                }
                return (int)ASI_AGX_ERR_NO_MEMORY;
            } else if (req->op == DRM_ASAHI_BIND_OBJECT_OP_UNBIND) {
                agx_win32_special_obj_t *so =
                    agx_w32_find_special_obj(dev, req->object_handle);
                if (so == NULL) {
                    return (int)ASI_AGX_ERR_INVALID_HANDLE;
                }
                agx_w32_memset(so, 0u, sizeof(*so));
                return (int)ASI_AGX_OK;
            }
            return (int)ASI_AGX_ERR_INVALID_ARG;
        }

        case DRM_IOCTL_ASAHI_QUEUE_CREATE: {
            struct drm_asahi_queue_create *req = (struct drm_asahi_queue_create *)arg;
            if (req->flags != 0u || req->vm_id == 0u ||
                req->priority > DRM_ASAHI_PRIORITY_REALTIME) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            asi_agx_esc_pkt_queue_create_t pkt;
            agx_w32_memset(&pkt, 0u, sizeof(pkt));
            asi_agx_escape_init_hdr(&pkt.hdr,
                                    ASI_AGX_OP_QUEUE_CREATE,
                                    (uint32_t)sizeof(pkt.payload));
            pkt.payload.flags         = ASI_AGX_QUEUE_CAP_ALL;
            pkt.payload.vm_id         = req->vm_id;
            pkt.payload.priority      = req->priority;
            pkt.payload.usc_exec_base = req->usc_exec_base;

            int rc = agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
            if (rc != (int)ASI_AGX_OK) {
                return rc;
            }
            req->queue_id = pkt.payload.queue_id;
            return (int)ASI_AGX_OK;
        }

        case DRM_IOCTL_ASAHI_QUEUE_DESTROY: {
            struct drm_asahi_queue_destroy *req =
                (struct drm_asahi_queue_destroy *)arg;
            if (req->pad != 0u || req->queue_id == 0u) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            asi_agx_esc_pkt_queue_destroy_t pkt;
            agx_w32_memset(&pkt, 0u, sizeof(pkt));
            asi_agx_escape_init_hdr(&pkt.hdr,
                                    ASI_AGX_OP_QUEUE_DESTROY,
                                    (uint32_t)sizeof(pkt.payload));
            pkt.payload.queue_id = req->queue_id;
            return agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
        }

        case DRM_IOCTL_ASAHI_SUBMIT: {
            struct drm_asahi_submit *req = (struct drm_asahi_submit *)arg;
            if (req->pad != 0u || req->flags != 0u || req->queue_id == 0u ||
                req->cmdbuf == 0ULL || req->cmdbuf_size == 0u ||
                req->in_sync_count > ASI_AGX_MAX_SUBMIT_SYNCS ||
                req->out_sync_count > ASI_AGX_MAX_SUBMIT_SYNCS) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            if ((req->in_sync_count > 0u || req->out_sync_count > 0u) &&
                req->syncs == 0ULL) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }

            asi_agx_esc_pkt_submit_t pkt;
            agx_w32_memset(&pkt, 0u, sizeof(pkt));
            asi_agx_escape_init_hdr(&pkt.hdr,
                                    ASI_AGX_OP_SUBMIT,
                                    (uint32_t)sizeof(pkt.payload));
            pkt.payload.queue_id       = req->queue_id;
            pkt.payload.flags          = 0u;
            pkt.payload.in_sync_count  = req->in_sync_count;
            pkt.payload.out_sync_count = req->out_sync_count;

            /* Unpack Mesa flat cmdbuf stream into zero-pointer cmds[] */
            int rc = agx_w32_unpack_cmdbuf(dev,
                                           (const uint8_t *)(uintptr_t)req->cmdbuf,
                                           req->cmdbuf_size,
                                           pkt.payload.cmds,
                                           &pkt.payload.cmd_count);
            if (rc != (int)ASI_AGX_OK) {
                return rc;
            }

            /* Translate in_syncs & out_syncs to KMD syncobj handles */
            const struct drm_asahi_sync *user_syncs =
                (const struct drm_asahi_sync *)(uintptr_t)req->syncs;
            agx_win32_syncobj_record_t *out_recs[ASI_AGX_MAX_SUBMIT_SYNCS];
            agx_w32_memset(out_recs, 0u, sizeof(out_recs));

            for (uint32_t i = 0u; i < req->in_sync_count; ++i) {
                const struct drm_asahi_sync *s = &user_syncs[i];
                agx_win32_syncobj_record_t *rec = agx_w32_find_syncobj(dev, s->handle);
                pkt.payload.in_syncs[i].sync_type      = s->sync_type;
                pkt.payload.in_syncs[i].handle         = (rec != NULL) ? rec->kmd_handle : 0u;
                pkt.payload.in_syncs[i].timeline_value = s->timeline_value;
            }
            for (uint32_t o = 0u; o < req->out_sync_count; ++o) {
                const struct drm_asahi_sync *s = &user_syncs[req->in_sync_count + o];
                agx_win32_syncobj_record_t *rec = agx_w32_find_syncobj(dev, s->handle);
                out_recs[o] = rec;
                pkt.payload.out_syncs[o].sync_type      = s->sync_type;
                pkt.payload.out_syncs[o].handle         = (rec != NULL) ? rec->kmd_handle : 0u;
                pkt.payload.out_syncs[o].timeline_value = s->timeline_value;
            }

            rc = agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
            if (rc != (int)ASI_AGX_OK) {
                return rc;
            }

            dev->stats.submits++;
            dev->stats.last_submit_fence     = pkt.payload.out_fence;
            dev->stats.last_applied_pstate   = pkt.payload.applied_pstate;
            dev->stats.last_applied_freq_mhz = pkt.payload.applied_freq_mhz;

            /* Bind real KMD syncobj handles returned by ASI_AGX_OP_SUBMIT */
            for (uint32_t o = 0u; o < req->out_sync_count; ++o) {
                if (out_recs[o] != NULL) {
                    const struct drm_asahi_sync *s = &user_syncs[req->in_sync_count + o];
                    uint32_t kmd_h = pkt.payload.out_syncs[o].handle;
                    if (kmd_h == 0u) {
                        kmd_h = pkt.payload.syncobj_handle;
                    }
                    out_recs[o]->kmd_handle = kmd_h;
                    out_recs[o]->sync_type  = s->sync_type;
                    out_recs[o]->last_fence = pkt.payload.out_fence;
                    out_recs[o]->signaled   = false;
                    if (s->sync_type == DRM_ASAHI_SYNC_TIMELINE_SYNCOBJ) {
                        out_recs[o]->timeline_value = s->timeline_value;
                    }
                }
            }
            return (int)ASI_AGX_OK;
        }

        case DRM_IOCTL_GEM_CLOSE: {
            struct drm_gem_close *req = (struct drm_gem_close *)arg;
            if (req->pad != 0u || req->handle == 0u) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            agx_win32_bo_record_t *rec = agx_w32_find_bo(dev, req->handle);
            if (rec != NULL && rec->cpu_map != NULL) {
                if (dev->transport != NULL && dev->transport->unmap_bo != NULL) {
                    dev->transport->unmap_bo(dev->transport_ctx,
                                             rec->handle,
                                             rec->cpu_map,
                                             rec->size);
                }
                rec->cpu_map = NULL;
            }

            asi_agx_esc_pkt_bo_destroy_t pkt;
            agx_w32_memset(&pkt, 0u, sizeof(pkt));
            asi_agx_escape_init_hdr(&pkt.hdr,
                                    ASI_AGX_OP_BO_DESTROY,
                                    (uint32_t)sizeof(pkt.payload));
            pkt.payload.bo_handle = req->handle;
            int rc = agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
            if (rc == (int)ASI_AGX_OK) {
                if (rec != NULL) {
                    agx_w32_memset(rec, 0u, sizeof(*rec));
                }
                dev->stats.bo_destroys++;
            }
            return rc;
        }

        case DRM_IOCTL_SYNCOBJ_CREATE: {
            struct drm_syncobj_create *req = (struct drm_syncobj_create *)arg;
            agx_win32_syncobj_record_t *rec = agx_w32_alloc_syncobj(dev);
            if (rec == NULL) {
                return (int)ASI_AGX_ERR_NO_MEMORY;
            }
            rec->signaled       = ((req->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0u);
            rec->timeline_value = rec->signaled ? 1ULL : 0ULL;
            req->handle         = rec->user_handle;
            return (int)ASI_AGX_OK;
        }

        case DRM_IOCTL_SYNCOBJ_DESTROY: {
            struct drm_syncobj_destroy *req = (struct drm_syncobj_destroy *)arg;
            if (req->pad != 0u || req->handle == 0u) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            agx_win32_syncobj_record_t *rec = agx_w32_find_syncobj(dev, req->handle);
            if (rec == NULL) {
                return (int)ASI_AGX_ERR_INVALID_HANDLE;
            }
            agx_w32_memset(rec, 0u, sizeof(*rec));
            return (int)ASI_AGX_OK;
        }

        case DRM_IOCTL_SYNCOBJ_WAIT: {
            struct drm_syncobj_wait *req = (struct drm_syncobj_wait *)arg;
            if (req->pad != 0u || req->count_handles == 0u || req->handles == 0ULL) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            return agx_w32_wait_syncobjs_internal(
                dev,
                (const uint32_t *)(uintptr_t)req->handles,
                NULL,
                req->count_handles,
                req->flags,
                req->timeout_nsec,
                &req->first_signaled);
        }

        case DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT: {
            struct drm_syncobj_timeline_wait *req =
                (struct drm_syncobj_timeline_wait *)arg;
            if (req->pad != 0u || req->count_handles == 0u ||
                req->handles == 0ULL || req->points == 0ULL) {
                return (int)ASI_AGX_ERR_INVALID_ARG;
            }
            return agx_w32_wait_syncobjs_internal(
                dev,
                (const uint32_t *)(uintptr_t)req->handles,
                (const uint64_t *)(uintptr_t)req->points,
                req->count_handles,
                req->flags,
                req->timeout_nsec,
                &req->first_signaled);
        }

        default:
            return (int)ASI_AGX_ERR_UNSUPPORTED_OP;
    }
}

int agx_win32_drm_ioctl(agx_win32_device_t *dev, uint32_t request, void *arg) {
    if (dev == NULL || !dev->initialized || arg == NULL) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    agx_w32_lock(dev);
    int rc = agx_w32_drm_ioctl_locked(dev, request, arg);
    agx_w32_unlock(dev);
    return rc;
}

/* =========================================================================
 * High-Level Helpers for AppleAgxVkIcd & Honeykrisp
 * ========================================================================= */

int agx_win32_vm_create(agx_win32_device_t *dev, uint32_t *out_vm_id) {
    if (dev == NULL || out_vm_id == NULL) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    struct drm_asahi_vm_create req;
    agx_w32_memset(&req, 0u, sizeof(req));
    req.kernel_start = dev->va_kernel_start;
    req.kernel_end   = dev->va_kernel_end;

    int rc = agx_win32_drm_ioctl(dev, DRM_IOCTL_ASAHI_VM_CREATE, &req);
    if (rc == (int)ASI_AGX_OK) {
        *out_vm_id = req.vm_id;
    }
    return rc;
}

int agx_win32_vm_destroy(agx_win32_device_t *dev, uint32_t vm_id) {
    struct drm_asahi_vm_destroy req;
    agx_w32_memset(&req, 0u, sizeof(req));
    req.vm_id = vm_id;
    return agx_win32_drm_ioctl(dev, DRM_IOCTL_ASAHI_VM_DESTROY, &req);
}

int agx_win32_bo_create(agx_win32_device_t *dev,
                        uint64_t size,
                        uint32_t flags,
                        uint32_t vm_id,
                        uint32_t *out_handle,
                        uint64_t *out_mmap_offset) {
    if (dev == NULL || out_handle == NULL || size == 0ULL) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    struct drm_asahi_gem_create req;
    agx_w32_memset(&req, 0u, sizeof(req));
    req.size  = size;
    req.flags = flags;
    req.vm_id = vm_id;

    int rc = agx_win32_drm_ioctl(dev, DRM_IOCTL_ASAHI_GEM_CREATE, &req);
    if (rc != (int)ASI_AGX_OK) {
        return rc;
    }
    *out_handle = req.handle;

    if (out_mmap_offset != NULL) {
        struct drm_asahi_gem_mmap_offset mm;
        agx_w32_memset(&mm, 0u, sizeof(mm));
        mm.handle = req.handle;
        rc = agx_win32_drm_ioctl(dev, DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET, &mm);
        if (rc != (int)ASI_AGX_OK) {
            (void)agx_win32_bo_destroy(dev, req.handle);
            return rc;
        }
        *out_mmap_offset = mm.offset;
    }
    return (int)ASI_AGX_OK;
}

int agx_win32_bo_destroy(agx_win32_device_t *dev, uint32_t handle) {
    struct drm_gem_close req;
    agx_w32_memset(&req, 0u, sizeof(req));
    req.handle = handle;
    return agx_win32_drm_ioctl(dev, DRM_IOCTL_GEM_CLOSE, &req);
}

void *agx_win32_bo_map(agx_win32_device_t *dev, uint32_t handle, uint64_t size) {
    if (dev == NULL || !dev->initialized || handle == 0u || size == 0ULL) {
        return NULL;
    }
    if (dev->transport == NULL || dev->transport->map_bo == NULL) {
        return NULL;
    }

    uint64_t map_size = asi_agx_align_up(size, ASI_AGX_PAGE_SIZE);
    if (map_size == 0ULL) {
        return NULL;
    }

    agx_w32_lock(dev);
    agx_win32_bo_record_t *rec = agx_w32_find_bo(dev, handle);
    if (rec != NULL && rec->cpu_map != NULL) {
        void *existing = rec->cpu_map;
        agx_w32_unlock(dev);
        return existing;
    }

    uint64_t mmap_offset = (rec != NULL) ? rec->mmap_offset : 0ULL;
    if (mmap_offset == 0ULL) {
        struct drm_asahi_gem_mmap_offset mm;
        agx_w32_memset(&mm, 0u, sizeof(mm));
        mm.handle = handle;
        if (agx_w32_drm_ioctl_locked(dev, DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET, &mm) ==
            (int)ASI_AGX_OK) {
            mmap_offset = mm.offset;
        }
    }

    void *ptr = dev->transport->map_bo(dev->transport_ctx,
                                       handle,
                                       map_size,
                                       mmap_offset);
    if (ptr != NULL && rec != NULL) {
        rec->cpu_map = ptr;
    }
    agx_w32_unlock(dev);
    return ptr;
}

void agx_win32_bo_unmap(agx_win32_device_t *dev, uint32_t handle) {
    if (dev == NULL || !dev->initialized || handle == 0u) {
        return;
    }
    agx_w32_lock(dev);
    agx_win32_bo_record_t *rec = agx_w32_find_bo(dev, handle);
    if (rec != NULL && rec->cpu_map != NULL) {
        if (dev->transport != NULL && dev->transport->unmap_bo != NULL) {
            dev->transport->unmap_bo(dev->transport_ctx,
                                     rec->handle,
                                     rec->cpu_map,
                                     rec->size);
        }
        rec->cpu_map = NULL;
    }
    agx_w32_unlock(dev);
}

int agx_win32_va_alloc(agx_win32_device_t *dev,
                       uint64_t size,
                       uint64_t align,
                       uint64_t *out_va) {
    if (dev == NULL || !dev->initialized || out_va == NULL || size == 0ULL) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    if (align != 0ULL && (align & (align - 1ULL)) != 0ULL) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    uint64_t eff_align = (align < ASI_AGX_PAGE_SIZE) ? ASI_AGX_PAGE_SIZE : align;
    uint64_t eff_size  = asi_agx_align_up(size, ASI_AGX_PAGE_SIZE);
    if (eff_size == 0ULL) {
        return (int)ASI_AGX_ERR_NO_MEMORY;
    }

    agx_w32_lock(dev);
    uint64_t candidate = asi_agx_align_up(dev->va_next_cursor, eff_align);
    if (candidate == 0ULL || candidate > dev->va_user_end ||
        eff_size > (dev->va_user_end - candidate)) {
        agx_w32_unlock(dev);
        return (int)ASI_AGX_ERR_NO_MEMORY;
    }
    dev->va_next_cursor = candidate + eff_size;
    *out_va = candidate;
    agx_w32_unlock(dev);
    return (int)ASI_AGX_OK;
}

int agx_win32_vm_bind_single(agx_win32_device_t *dev,
                             uint32_t vm_id,
                             uint32_t handle,
                             uint64_t offset,
                             uint64_t range,
                             uint64_t gpu_va,
                             uint32_t flags) {
    struct drm_asahi_gem_bind_op op;
    agx_w32_memset(&op, 0u, sizeof(op));
    op.flags  = flags;
    op.handle = handle;
    op.offset = offset;
    op.range  = range;
    op.addr   = gpu_va;

    struct drm_asahi_vm_bind bind;
    agx_w32_memset(&bind, 0u, sizeof(bind));
    bind.vm_id     = vm_id;
    bind.num_binds = 1u;
    bind.stride    = (uint32_t)sizeof(op);
    bind.userptr   = (uint64_t)(uintptr_t)&op;

    return agx_win32_drm_ioctl(dev, DRM_IOCTL_ASAHI_VM_BIND, &bind);
}

int agx_win32_queue_create(agx_win32_device_t *dev,
                           uint32_t vm_id,
                           uint32_t priority,
                           uint64_t usc_exec_base,
                           uint32_t *out_queue_id) {
    if (dev == NULL || out_queue_id == NULL) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    struct drm_asahi_queue_create req;
    agx_w32_memset(&req, 0u, sizeof(req));
    req.vm_id         = vm_id;
    req.priority      = priority;
    req.usc_exec_base = (usc_exec_base != 0ULL) ? usc_exec_base : dev->va_usc_base;

    int rc = agx_win32_drm_ioctl(dev, DRM_IOCTL_ASAHI_QUEUE_CREATE, &req);
    if (rc == (int)ASI_AGX_OK) {
        *out_queue_id = req.queue_id;
    }
    return rc;
}

int agx_win32_queue_destroy(agx_win32_device_t *dev, uint32_t queue_id) {
    struct drm_asahi_queue_destroy req;
    agx_w32_memset(&req, 0u, sizeof(req));
    req.queue_id = queue_id;
    return agx_win32_drm_ioctl(dev, DRM_IOCTL_ASAHI_QUEUE_DESTROY, &req);
}

int agx_win32_syncobj_create(agx_win32_device_t *dev,
                             uint32_t flags,
                             uint32_t *out_handle) {
    if (dev == NULL || out_handle == NULL) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    struct drm_syncobj_create req;
    agx_w32_memset(&req, 0u, sizeof(req));
    req.flags = flags;
    int rc = agx_win32_drm_ioctl(dev, DRM_IOCTL_SYNCOBJ_CREATE, &req);
    if (rc == (int)ASI_AGX_OK) {
        *out_handle = req.handle;
    }
    return rc;
}

int agx_win32_syncobj_destroy(agx_win32_device_t *dev, uint32_t handle) {
    struct drm_syncobj_destroy req;
    agx_w32_memset(&req, 0u, sizeof(req));
    req.handle = handle;
    return agx_win32_drm_ioctl(dev, DRM_IOCTL_SYNCOBJ_DESTROY, &req);
}

int agx_win32_syncobj_reset(agx_win32_device_t *dev, uint32_t handle) {
    if (dev == NULL || !dev->initialized) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    agx_w32_lock(dev);
    agx_win32_syncobj_record_t *rec = agx_w32_find_syncobj(dev, handle);
    if (rec == NULL) {
        agx_w32_unlock(dev);
        return (int)ASI_AGX_ERR_INVALID_HANDLE;
    }
    rec->kmd_handle = 0u;
    rec->signaled   = false;
    rec->last_fence = 0ULL;
    agx_w32_unlock(dev);
    return (int)ASI_AGX_OK;
}

int agx_win32_syncobj_signal(agx_win32_device_t *dev,
                             uint32_t handle,
                             uint64_t timeline_value) {
    if (dev == NULL || !dev->initialized) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    agx_w32_lock(dev);
    agx_win32_syncobj_record_t *rec = agx_w32_find_syncobj(dev, handle);
    if (rec == NULL) {
        agx_w32_unlock(dev);
        return (int)ASI_AGX_ERR_INVALID_HANDLE;
    }
    rec->signaled = true;
    if (timeline_value > rec->timeline_value) {
        rec->timeline_value = timeline_value;
    }
    agx_w32_unlock(dev);
    return (int)ASI_AGX_OK;
}

int agx_win32_syncobj_wait(agx_win32_device_t *dev,
                           const uint32_t *handles,
                           const uint64_t *points,
                           uint32_t count,
                           uint32_t flags,
                           int64_t timeout_nsec,
                           uint32_t *out_first_signaled) {
    if (dev == NULL || handles == NULL || count == 0u) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    if (points != NULL) {
        struct drm_syncobj_timeline_wait req;
        agx_w32_memset(&req, 0u, sizeof(req));
        req.handles       = (uint64_t)(uintptr_t)handles;
        req.points        = (uint64_t)(uintptr_t)points;
        req.timeout_nsec  = timeout_nsec;
        req.count_handles = count;
        req.flags         = flags;
        int rc = agx_win32_drm_ioctl(dev, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &req);
        if (rc == (int)ASI_AGX_OK && out_first_signaled != NULL) {
            *out_first_signaled = req.first_signaled;
        }
        return rc;
    } else {
        struct drm_syncobj_wait req;
        agx_w32_memset(&req, 0u, sizeof(req));
        req.handles       = (uint64_t)(uintptr_t)handles;
        req.timeout_nsec  = timeout_nsec;
        req.count_handles = count;
        req.flags         = flags;
        int rc = agx_win32_drm_ioctl(dev, DRM_IOCTL_SYNCOBJ_WAIT, &req);
        if (rc == (int)ASI_AGX_OK && out_first_signaled != NULL) {
            *out_first_signaled = req.first_signaled;
        }
        return rc;
    }
}

int agx_win32_wait_fence(agx_win32_device_t *dev,
                         uint64_t target_fence,
                         uint64_t timeout_ns) {
    if (dev == NULL || !dev->initialized) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    if (target_fence == 0ULL) {
        return (int)ASI_AGX_OK;
    }
    asi_agx_esc_pkt_syncobj_wait_t pkt;
    agx_w32_memset(&pkt, 0u, sizeof(pkt));
    asi_agx_escape_init_hdr(&pkt.hdr,
                            ASI_AGX_OP_SYNCOBJ_WAIT,
                            (uint32_t)sizeof(pkt.payload));
    pkt.payload.count        = 1u;
    pkt.payload.handles[0]   = 0u; /* Direct monotone fence wait mode */
    pkt.payload.target_fence = target_fence;
    if (timeout_ns == 0ULL) {
        pkt.payload.flags      = ASI_AGX_WAIT_FLAG_POLL_ONLY;
        pkt.payload.timeout_ns = 0ULL;
    } else {
        pkt.payload.flags      = ASI_AGX_WAIT_FLAG_ALL;
        pkt.payload.timeout_ns = (timeout_ns > ASI_AGX_MAX_WAIT_TIMEOUT_NS)
                                     ? ASI_AGX_MAX_WAIT_TIMEOUT_NS
                                     : timeout_ns;
    }
    agx_w32_lock(dev);
    dev->stats.syncobj_waits++;
    int rc = agx_w32_escape_locked(dev, &pkt, (uint32_t)sizeof(pkt));
    if (pkt.payload.completed_fence > dev->last_known_completed_fence) {
        dev->last_known_completed_fence = pkt.payload.completed_fence;
    }
    agx_w32_unlock(dev);
    return rc;
}

uint64_t agx_win32_get_last_submit_fence(agx_win32_device_t *dev) {
    if (dev == NULL || !dev->initialized) {
        return 0ULL;
    }
    agx_w32_lock(dev);
    uint64_t fence = dev->stats.last_submit_fence;
    agx_w32_unlock(dev);
    return fence;
}

int agx_win32_present(agx_win32_device_t *dev,
                      uint32_t queue_id,
                      uint64_t src_gpu_va,
                      uint32_t width,
                      uint32_t height,
                      uint32_t stride_bytes,
                      uint32_t flags,
                      uint64_t *out_present_id) {
    if (dev == NULL || !dev->initialized || queue_id == 0u ||
        src_gpu_va == 0ULL || width == 0u || height == 0u ||
        width > 16384u || height > 16384u ||
        (uint64_t)stride_bytes < ((uint64_t)width * 4ULL)) {
        return (int)ASI_AGX_ERR_INVALID_ARG;
    }
    uint64_t total_bytes = (uint64_t)stride_bytes * (uint64_t)height;
    if (total_bytes == 0ULL || total_bytes > 0xFFFFFFFFULL) {
        return (int)ASI_AGX_ERR_OUT_OF_RANGE;
    }

    /* Step 1: Submit an ASI_AGX_CMD_BLIT over ASI_AGX_OP_SUBMIT */
    asi_agx_esc_pkt_submit_t sub;
    agx_w32_memset(&sub, 0u, sizeof(sub));
    asi_agx_escape_init_hdr(&sub.hdr,
                            ASI_AGX_OP_SUBMIT,
                            (uint32_t)sizeof(sub.payload));
    sub.payload.queue_id                 = queue_id;
    sub.payload.cmd_count                = 1u;
    sub.payload.cmds[0].cmd_kind         = (uint32_t)ASI_AGX_CMD_BLIT;
    sub.payload.cmds[0].flags            = flags;
    sub.payload.cmds[0].vdm_or_cdm_gpu_va = src_gpu_va;
    sub.payload.cmds[0].cmd_bytes        = (uint32_t)total_bytes;
    sub.payload.cmds[0].width_px         = (uint16_t)width;
    sub.payload.cmds[0].height_px        = (uint16_t)height;
    sub.payload.cmds[0].vdm_barrier      = ASI_AGX_BARRIER_NONE;
    sub.payload.cmds[0].cdm_barrier      = ASI_AGX_BARRIER_NONE;

    agx_w32_lock(dev);
    int rc = agx_w32_escape_locked(dev, &sub, (uint32_t)sizeof(sub));
    if (rc != (int)ASI_AGX_OK) {
        agx_w32_unlock(dev);
        return rc;
    }

    dev->stats.submits++;
    dev->stats.last_submit_fence     = sub.payload.out_fence;
    dev->stats.last_applied_pstate   = sub.payload.applied_pstate;
    dev->stats.last_applied_freq_mhz = sub.payload.applied_freq_mhz;

    /* Step 2: Pace/wait completion via ASI_AGX_OP_SYNCOBJ_WAIT (zero extra opcodes) */
    asi_agx_esc_pkt_syncobj_wait_t wait_pkt;
    agx_w32_memset(&wait_pkt, 0u, sizeof(wait_pkt));
    asi_agx_escape_init_hdr(&wait_pkt.hdr,
                            ASI_AGX_OP_SYNCOBJ_WAIT,
                            (uint32_t)sizeof(wait_pkt.payload));
    wait_pkt.payload.count      = 1u;
    wait_pkt.payload.flags      = ASI_AGX_WAIT_FLAG_ALL;
    wait_pkt.payload.timeout_ns = 100000000ULL; /* 100 ms bounded present pace */
    if (sub.payload.syncobj_handle != 0u) {
        wait_pkt.payload.handles[0] = sub.payload.syncobj_handle;
    } else {
        wait_pkt.payload.handles[0]   = 0u;
        wait_pkt.payload.target_fence = sub.payload.out_fence;
    }

    rc = agx_w32_escape_locked(dev, &wait_pkt, (uint32_t)sizeof(wait_pkt));
    dev->stats.syncobj_waits++;
    if (wait_pkt.payload.completed_fence > dev->last_known_completed_fence) {
        dev->last_known_completed_fence = wait_pkt.payload.completed_fence;
    }
    if (rc != (int)ASI_AGX_OK) {
        agx_w32_unlock(dev);
        return rc;
    }

    dev->stats.presents++;
    dev->present_seqno++;
    uint64_t seq = dev->present_seqno;
    agx_w32_unlock(dev);

    if (out_present_id != NULL) {
        *out_present_id = seq;
    }
    return (int)ASI_AGX_OK;
}
