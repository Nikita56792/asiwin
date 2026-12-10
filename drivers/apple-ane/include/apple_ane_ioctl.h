/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_ane_ioctl.h - Frozen Kernel <-> User-Mode IOCTL ABI for AppleAne (NPU)
 *
 * Transport: Windows KMDF device interface `\\.\AppleAne`
 *            (`\Device\AppleAne` / `\DosDevices\AppleAne`)
 *            Setup Class: `ComputeAccelerator`
 *            (`{f01a9d53-3ff6-48d2-9f97-c8a7004be10c}`)
 *
 * ABI Invariants (High-Assurance Contract):
 *   1. Fixed-width little-endian integer types only (`uint32_t`, `uint64_t`, `int32_t`).
 *      Zero `float` / `double` fields in kernel wire structs.
 *   2. Every wire struct is naturally 8-byte aligned with explicit padding
 *      fields that MUST be zeroed by callers and validated by AppleAne.sys.
 *   3. ZERO raw user pointers inside IOCTL structs — memory is referenced
 *      strictly by opaque kernel surface handles (`surface_handle`) allocated
 *      via `IOCTL_APPLE_ANE_ALLOC_SURFACE` and mapped through `dart-ane`.
 *   4. Universal compile-time size assertions (`AANE_STATIC_ASSERT`, MSVC C/C++
 *      and Clang/GCC C11 safe; zero bare static-assert keywords).
 */

#ifndef APPLE_ANE_IOCTL_H_
#define APPLE_ANE_IOCTL_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Universal compile-time assertion (MSVC /TC, C11, C++, Clang/GCC clean) */
#ifndef AANE_STATIC_ASSERT
#define AANE_STATIC_ASSERT(cond, name) \
    typedef char aane_static_assert_##name[(cond) ? 1 : -1]
#endif

/* Frozen ABI magic ("AANE" little-endian) & version */
#define APPLE_ANE_IOCTL_MAGIC          0x41414E45u /* 'A','A','N','E' */
#define APPLE_ANE_ABI_VERSION          1u

/* Windows device names & custom ComputeAccelerator FILE_DEVICE type */
#define APPLE_ANE_NT_DEVICE_NAME       L"\\Device\\AppleAne"
#define APPLE_ANE_DOS_DEVICE_NAME      L"\\DosDevices\\AppleAne"
#define APPLE_ANE_WIN32_DEVICE_PATH    "\\\\.\\AppleAne"
#define APPLE_ANE_FILE_DEVICE_TYPE     0x0000804Eu /* Custom AppleAne NPU class */

/*
 * Device Interface GUID (matches AppleAne.inf):
 *   {A4E1D220-6B47-4E91-9C2F-811241414E45}
 */
#define APPLE_ANE_DEVINTERFACE_GUID_STR "{A4E1D220-6B47-4E91-9C2F-811241414E45}"

#ifdef DEFINE_GUID
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_ANE,
            0xA4E1D220u, 0x6B47u, 0x4E91u,
            0x9Cu, 0x2Fu, 0x81u, 0x12u, 0x41u, 0x41u, 0x4Eu, 0x45u);
#endif

/*
 * Standard Windows CTL_CODE(DeviceType, Function, Method, Access) encoding:
 *   bits [31:16] = DeviceType (0x804E)
 *   bits [15:14] = Access     (FILE_READ_ACCESS=1 | FILE_WRITE_ACCESS=2 -> 3)
 *   bits [13:2]  = Function   (0x800..0x8FF)
 *   bits [1:0]   = Method     (METHOD_BUFFERED = 0)
 */
#define APPLE_ANE_CTL_CODE(fn) \
    ((uint32_t)(((APPLE_ANE_FILE_DEVICE_TYPE) << 16) | (3u << 14) | ((fn) << 2) | 0u))

#define IOCTL_APPLE_ANE_GET_CAPS        APPLE_ANE_CTL_CODE(0x800u)
#define IOCTL_APPLE_ANE_ALLOC_SURFACE   APPLE_ANE_CTL_CODE(0x801u)
#define IOCTL_APPLE_ANE_FREE_SURFACE    APPLE_ANE_CTL_CODE(0x802u)
#define IOCTL_APPLE_ANE_SUBMIT_TASK     APPLE_ANE_CTL_CODE(0x803u)
#define IOCTL_APPLE_ANE_WAIT_FENCE      APPLE_ANE_CTL_CODE(0x804u)
#define IOCTL_APPLE_ANE_GET_STATS       APPLE_ANE_CTL_CODE(0x805u)
#define IOCTL_APPLE_ANE_WRITE_SURFACE   APPLE_ANE_CTL_CODE(0x806u)
#define IOCTL_APPLE_ANE_READ_SURFACE    APPLE_ANE_CTL_CODE(0x807u)

/* Architectural limits enforced across KM <-> UM boundary */
#define APPLE_ANE_MAX_SURFACES          256u
#define APPLE_ANE_MAX_BIND_SURFACES     8u     /* Max tensor bindings per task submission */
#define APPLE_ANE_MAX_QUEUES            8u     /* H13/H14 8 hardware QoS task queues (TQ0..TQ7) */
#define APPLE_ANE_RING_DEPTH            32u    /* Submission ring slots per device */
#define APPLE_ANE_MAX_WAIT_TIMEOUT_MS   5000u  /* Bounded wait ceiling (5 seconds) */
#define APPLE_ANE_PAGE_SIZE             16384u /* Apple Silicon 16 KiB DART page */
#define APPLE_ANE_TD_ALIGN              64u    /* Hardware Task Descriptor alignment */

/* Status codes written to apple_ane_ioctl_hdr_t::status */
typedef enum apple_ane_status {
    APPLE_ANE_OK                   =  0,
    APPLE_ANE_ERR_INVALID_ARG      = -1,
    APPLE_ANE_ERR_BAD_MAGIC        = -2,
    APPLE_ANE_ERR_BAD_VERSION      = -3,
    APPLE_ANE_ERR_BUFFER_TOO_SMALL = -4,
    APPLE_ANE_ERR_UNSUPPORTED      = -5,
    APPLE_ANE_ERR_INVALID_HANDLE   = -6,
    APPLE_ANE_ERR_NO_MEMORY        = -7,
    APPLE_ANE_ERR_OUT_OF_RANGE     = -8,
    APPLE_ANE_ERR_MISALIGNED       = -9,
    APPLE_ANE_ERR_BUSY             = -10,
    APPLE_ANE_ERR_TIMEOUT          = -11,
    APPLE_ANE_ERR_STATE            = -12,
    APPLE_ANE_ERR_HW_FAULT         = -13,
    APPLE_ANE_ERR_HW_GATED         = -14, /* PMGR / EL2 gate or stub ACPI active */
    APPLE_ANE_ERR_NO_HW            = -15,
    APPLE_ANE_ERR_DART_FAULT       = -16
} apple_ane_status_t;

/* Apple Neural Engine architecture generation */
typedef enum apple_ane_gen {
    APPLE_ANE_GEN_UNKNOWN = 0u,
    APPLE_ANE_GEN_H13     = 13u, /* Apple M1 (T8103): 16-core, 11.0 TOPS, DART-T8020 */
    APPLE_ANE_GEN_H14     = 14u, /* Apple M2 / M2 Pro / M2 Max (T8112/T602x): 16-core, 15.8 TOPS */
    APPLE_ANE_GEN_H16     = 16u  /* Apple M4 / M4 Max (T8132/T6041): 16-core, 38.0 TOPS */
} apple_ane_gen_t;

/* Safe staged hardware bring-up / operational mode */
typedef enum apple_ane_hw_state {
    APPLE_ANE_STATE_UNINIT      = 0u, /* Software context zeroed / uninitialized */
    APPLE_ANE_STATE_STUB_ACPI   = 1u, /* 0 ANE BARs or legacy APPL8900 node (0 MMIO reads) */
    APPLE_ANE_STATE_BARS_MAPPED = 2u, /* ANE/DART/PMGR BARs mapped, pre-PMGR check */
    APPLE_ANE_STATE_PMGR_CHECK  = 3u, /* Verifying EL2 gate & PMGR power state */
    APPLE_ANE_STATE_HW_GATED    = 4u, /* PMGR off or EL2 HV_WIN_FLAG_ANE disabled (safe idle) */
    APPLE_ANE_STATE_DART_READY  = 5u, /* DART-T8110/T8020 2-level 16 KiB PT active */
    APPLE_ANE_STATE_TQ_READY    = 6u, /* Task Manager & TQ ring initialized */
    APPLE_ANE_STATE_RUNNING     = 7u, /* Powered D0 & accepting task submissions */
    APPLE_ANE_STATE_IDLE_D3     = 8u, /* Power-gated D3 (0 mW draw in idle / S0ix) */
    APPLE_ANE_STATE_FAULTED     = 9u  /* Watchdog storm / fatal hardware fault */
} apple_ane_hw_state_t;

/* Surface usage flags (IOCTL_APPLE_ANE_ALLOC_SURFACE) */
#define APPLE_ANE_SURF_INPUT_TENSOR   (1u << 0) /* Input activation tensor (DART read-only) */
#define APPLE_ANE_SURF_OUTPUT_TENSOR  (1u << 1) /* Output activation tensor (DART read/write) */
#define APPLE_ANE_SURF_WEIGHTS        (1u << 2) /* Compiled model weights / constants */
#define APPLE_ANE_SURF_PROGRAM_HWX    (1u << 3) /* Compiled ANE program / TD stream */
#define APPLE_ANE_SURF_INTERMEDIATE   (1u << 4) /* Scratchpad / intermediate activations */
#define APPLE_ANE_SURF_SHARED_GPU     (1u << 5) /* Phase-3 UMA zero-copy AGX shared surface */
#define APPLE_ANE_SURF_FLAGS_MASK     0x0000003Fu

/* Task submission flags (IOCTL_APPLE_ANE_SUBMIT_TASK) */
#define APPLE_ANE_TASK_FLAG_REALTIME  (1u << 0) /* High-priority QoS scheduling hint */
#define APPLE_ANE_TASK_FLAG_POWER_LOW (1u << 1) /* Background / efficiency scheduling hint */
#define APPLE_ANE_TASK_FLAG_FENCE_IRQ (1u << 2) /* Request hardware completion IRQ */
#define APPLE_ANE_TASK_FLAGS_MASK     0x00000007u

/* Tensor element data types (informational / descriptor validation) */
typedef enum apple_ane_dtype {
    APPLE_ANE_DTYPE_RAW   = 0u,
    APPLE_ANE_DTYPE_FP16  = 1u, /* IEEE 754 binary16 (native ANE FP16 tile MACs) */
    APPLE_ANE_DTYPE_INT8  = 2u, /* Signed 8-bit quantized tensor (native INT8 MACs) */
    APPLE_ANE_DTYPE_UINT8 = 3u, /* Unsigned 8-bit quantized tensor */
    APPLE_ANE_DTYPE_INT16 = 4u, /* Signed 16-bit integer tensor */
    APPLE_ANE_DTYPE_BF16  = 5u  /* BFloat16 (H16 / M4+ native) */
} apple_ane_dtype_t;

/* Hardware capability bitmask returned by IOCTL_APPLE_ANE_GET_CAPS */
#define APPLE_ANE_CAP_FP16            (1ULL << 0) /* Native FP16 neural tiles */
#define APPLE_ANE_CAP_INT8            (1ULL << 1) /* Native INT8 quantized neural tiles */
#define APPLE_ANE_CAP_BF16            (1ULL << 2) /* Native BF16 (M4 H16+) */
#define APPLE_ANE_CAP_DART_T8110      (1ULL << 3) /* 2-level 16 KiB DART-T8110 IOMMU */
#define APPLE_ANE_CAP_DART_T8020      (1ULL << 4) /* 2-level 16 KiB DART-T8020 IOMMU (M1) */
#define APPLE_ANE_CAP_TRIPLE_DART     (1ULL << 5) /* Separate DARTLLT + DARTBRD + DARTBWR */
#define APPLE_ANE_CAP_PRELOADED_FW    (1ULL << 6) /* iBoot pre-loaded __TEXT;__DATA firmware */
#define APPLE_ANE_CAP_IDLE_D3_GATING  (1ULL << 7) /* 0 mW D0 <-> D3 PMGR idle power gating */
#define APPLE_ANE_CAP_UMA_COHERENT    (1ULL << 8) /* ACPI _CCA=1 cache-coherent UMA */
#define APPLE_ANE_CAP_COMPUTE_ONLY    (1ULL << 9) /* ComputeAccelerator / MCDM ComputeOnly */
#define APPLE_ANE_CAP_RTKIT_READY     (1ULL << 10)/* RTKit / preloaded firmware handshake active */
#define APPLE_ANE_CAP_STUB_MODE       (1ULL << 16) /* Bound to stub/legacy ACPI (0 HW MMIO) */
#define APPLE_ANE_CAP_EL2_GATED       (1ULL << 17) /* Waiting for Wave 32 EL2 HV_WIN_FLAG_ANE */
#define APPLE_ANE_CAP_HW_ACTIVE       (1ULL << 18) /* Hardware DART + TQ ring live & ready */

/* ==========================================================================
 * Common 24-byte Wire Header (Present at offset 0 of every IOCTL payload)
 * ========================================================================== */

typedef struct apple_ane_ioctl_hdr {
    uint32_t magic;       /* Must be APPLE_ANE_IOCTL_MAGIC ('AANE') */
    uint32_t abi_version; /* Must be APPLE_ANE_ABI_VERSION (1) */
    uint32_t struct_size; /* Total sizeof(outer_struct) in bytes */
    int32_t  status;      /* Output: apple_ane_status_t (0 on success) */
    uint32_t flags;       /* Reserved request flags (must be 0 unless defined) */
    uint32_t reserved;    /* Must be 0 */
} apple_ane_ioctl_hdr_t;

AANE_STATIC_ASSERT(sizeof(apple_ane_ioctl_hdr_t) == 24u, ane_ioctl_hdr_24b);

/* ==========================================================================
 * 1. IOCTL_APPLE_ANE_GET_CAPS
 * ========================================================================== */

typedef struct apple_ane_get_caps {
    apple_ane_ioctl_hdr_t hdr;
    uint32_t soc_id;              /* e.g. 0x8112 (T8112 M2), 0x6041 (T6041 M4 Max) */
    uint32_t ane_gen;             /* apple_ane_gen_t (13=H13, 14=H14, 16=H16) */
    uint32_t ane_type;            /* Live ADT ane-type (0x80 on T8112, 0x100 on T8132, 0x110 on T6041) */
    uint32_t core_count;          /* Neural Engine core count (16 on M1/M2/M4) */
    uint32_t peak_tops_x10;       /* Integer TOPS * 10 (110=11.0, 158=15.8, 380=38.0) */
    uint32_t hw_state;            /* Current apple_ane_hw_state_t */
    uint64_t cap_flags;           /* APPLE_ANE_CAP_* bitmask */
    uint32_t dart_page_size;      /* 16384 */
    uint32_t max_queues;          /* 8 (TQ0..TQ7) */
    uint32_t max_surfaces;        /* APPLE_ANE_MAX_SURFACES (256) */
    uint32_t sram_size_kib;       /* On-die ANE SRAM size in KiB (e.g. 32768 = 32 MiB) */
    uint32_t remapped_spi;        /* Wave 32 EL2 GICv3 SPI (722) */
    uint32_t bars_mapped_mask;    /* Bitmask of mapped MMIO banks */
} apple_ane_get_caps_t;

AANE_STATIC_ASSERT(sizeof(apple_ane_get_caps_t) == 80u, ane_get_caps_80b);

/* ==========================================================================
 * 2. IOCTL_APPLE_ANE_ALLOC_SURFACE / FREE_SURFACE
 * ========================================================================== */

typedef struct apple_ane_alloc_surface {
    apple_ane_ioctl_hdr_t hdr;
    uint32_t usage_flags;         /* Input: APPLE_ANE_SURF_* bitmask */
    uint32_t dtype;               /* Input: apple_ane_dtype_t */
    uint64_t size_bytes;          /* Input: requested byte size (rounded up to 16 KiB) */
    uint32_t dim_n;               /* Input: optional tensor batch N (0 => 1) */
    uint32_t dim_c;               /* Input: optional channels C */
    uint32_t dim_h;               /* Input: optional height H */
    uint32_t dim_w;               /* Input: optional width W */
    uint32_t surface_handle;      /* Output: non-zero opaque surface handle */
    uint32_t dart_sid;            /* Output: assigned DART Stream ID (0) */
    uint64_t actual_size;         /* Output: 16 KiB-aligned allocated size */
    uint64_t device_iova;         /* Output: mapped DART IOVA (diagnostic only) */
} apple_ane_alloc_surface_t;

AANE_STATIC_ASSERT(sizeof(apple_ane_alloc_surface_t) == 80u, ane_alloc_surface_80b);

typedef struct apple_ane_free_surface {
    apple_ane_ioctl_hdr_t hdr;
    uint32_t surface_handle;      /* Input: surface handle to unmap & free */
    uint32_t reserved;            /* Must be 0 */
} apple_ane_free_surface_t;

AANE_STATIC_ASSERT(sizeof(apple_ane_free_surface_t) == 32u, ane_free_surface_32b);

/* ==========================================================================
 * 3. IOCTL_APPLE_ANE_SUBMIT_TASK
 * ========================================================================== */

typedef struct apple_ane_surface_binding {
    uint32_t surface_handle;      /* Opaque kernel surface handle (0 = unused slot) */
    uint32_t byte_offset;         /* 64-byte aligned offset inside surface */
} apple_ane_surface_binding_t;

AANE_STATIC_ASSERT(sizeof(apple_ane_surface_binding_t) == 8u, ane_surface_binding_8b);

typedef struct apple_ane_submit_task {
    apple_ane_ioctl_hdr_t hdr;
    uint32_t queue_id;            /* Input: hardware TQ index (0..APPLE_ANE_MAX_QUEUES-1) */
    uint32_t task_flags;          /* Input: APPLE_ANE_TASK_FLAG_* */
    uint32_t program_handle;      /* Input: compiled HWX / TD program surface handle */
    uint32_t program_offset;      /* Input: 64B-aligned byte offset within program surface */
    uint32_t program_size;        /* Input: valid TD/program stream size in bytes */
    uint32_t weights_handle;      /* Input: optional weights surface handle (0 if none) */
    uint32_t td_count;            /* Input: number of Task Descriptors in program (1..256) */
    uint32_t binding_count;       /* Input: active tensor bindings (1..APPLE_ANE_MAX_BIND_SURFACES) */
    apple_ane_surface_binding_t bindings[APPLE_ANE_MAX_BIND_SURFACES];
    uint64_t out_fence_value;     /* Output: monotonic 64-bit completion fence */
} apple_ane_submit_task_t;

AANE_STATIC_ASSERT(sizeof(apple_ane_submit_task_t) == 128u, ane_submit_task_128b);

/* ==========================================================================
 * 4. IOCTL_APPLE_ANE_WAIT_FENCE
 * ========================================================================== */

typedef struct apple_ane_wait_fence {
    apple_ane_ioctl_hdr_t hdr;
    uint32_t timeout_ms;          /* Input: clamped to APPLE_ANE_MAX_WAIT_TIMEOUT_MS */
    uint32_t reserved;            /* Must be 0 */
    uint64_t fence_value;         /* Input: target fence to await */
    uint64_t completed_fence;     /* Output: latest hardware-completed fence */
    uint32_t signaled;            /* Output: 1 if completed_fence >= fence_value, else 0 */
    uint32_t hw_state;            /* Output: current apple_ane_hw_state_t */
} apple_ane_wait_fence_t;

AANE_STATIC_ASSERT(sizeof(apple_ane_wait_fence_t) == 56u, ane_wait_fence_56b);

/* ==========================================================================
 * 5. IOCTL_APPLE_ANE_GET_STATS
 * ========================================================================== */

typedef struct apple_ane_stats {
    apple_ane_ioctl_hdr_t hdr;
    uint32_t hw_state;            /* Current apple_ane_hw_state_t */
    uint32_t active_surfaces;     /* Currently allocated DART-mapped surfaces */
    uint64_t tasks_submitted;     /* Total tasks enqueued to TQ */
    uint64_t tasks_completed;     /* Total tasks completed by IRQ */
    uint64_t tasks_failed;        /* Tasks failed / aborted on fault or timeout */
    uint64_t watchdog_resets;     /* Watchdog timeout self-healing resets */
    uint64_t dart_tlb_flushes;    /* Total DART-ANE TLB invalidations */
    uint64_t dart_faults;         /* DART translation/access faults observed */
    uint64_t irqs_serviced;       /* Total ANE completion/error IRQs serviced */
    uint64_t d3_idle_entries;     /* Count of 0 mW D3 idle power-gate transitions */
    uint64_t last_completed_fence;/* Latest completed monotonic fence */
    uint64_t mapped_bytes;        /* Total bytes currently mapped in DART-ANE */
} apple_ane_stats_t;

AANE_STATIC_ASSERT(sizeof(apple_ane_stats_t) == 112u, ane_stats_112b);

/* ==========================================================================
 * 6. IOCTL_APPLE_ANE_WRITE_SURFACE / READ_SURFACE (METHOD_BUFFERED)
 *
 * Wire layout in SystemBuffer (ZERO raw user pointers):
 *   [apple_ane_surface_xfer_t (56 bytes)] [inline tensor bytes (length)]
 *
 *   - WRITE_SURFACE: InputBufferLength  >= 56 + length,
 *                    OutputBufferLength >= 56.
 *   - READ_SURFACE:  InputBufferLength  >= 56,
 *                    OutputBufferLength >= 56 + length.
 * ========================================================================== */

typedef struct apple_ane_surface_xfer {
    apple_ane_ioctl_hdr_t hdr;
    uint32_t              surface_handle; /* Input: handle from ALLOC_SURFACE */
    uint32_t              reserved;       /* Input: must be 0 */
    uint64_t              offset;         /* Input: byte offset inside surface */
    uint64_t              length;         /* Input: byte length to copy (> 0) */
    uint64_t              bytes_copied;   /* Output: actual bytes transferred */
} apple_ane_surface_xfer_t;

AANE_STATIC_ASSERT(sizeof(apple_ane_surface_xfer_t) == 56u, ane_surface_xfer_56b);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ANE_IOCTL_H_ */
