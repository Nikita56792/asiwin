/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_ane_ep.c - AppleAne (NPU) Userspace ONNX Runtime Execution Provider &
 *                  MCDM ComputeAccelerator Bridge (`AppleAneEp.dll`)
 *
 * Userspace-only implementation under `drivers/apple-ane/umd/`:
 *   - Direct `IOCTL_APPLE_ANE_*` transport over Win32 `DeviceIoControl` or
 *     injected mock `ane_ep_transport_ops_t` for host ASan/UBSan testing.
 *   - 64-byte ANE SRAM row padding/unpadding and IEEE-754 FP32 <-> FP16 helpers.
 *   - FP16 / INT8 / BF16 (M4 H16) 1x1 Conv, MatMul, and Elementwise graph
 *     lowering into 64-byte-aligned `apple_ane_td_t` / `apple_ane_h16_td_ext_t`
 *     streams uploaded via `IOCTL_APPLE_ANE_WRITE_SURFACE`.
 *   - Clean ONNX Runtime C ABI (`OrtSessionOptionsAppendExecutionProvider_AppleAne`)
 *     with deterministic `STUB_ACPI` / `HW_GATED` fallback reporting.
 */

#include "apple_ane_ep.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <pthread.h>
#endif

/* ==========================================================================
 * Internal Constants & Data Structures
 * ========================================================================== */

#define ANE_EP_MAX_ORT_BINDINGS 32u

struct OrtStatus {
    apple_ane_status_t code;
    char               message[192];
};

typedef struct ane_ep_tracked_surface {
    bool             in_use;
    ane_ep_surface_t info;
} ane_ep_tracked_surface_t;

struct ane_ep_session {
    ane_ep_transport_ops_t         transport;
    void                          *dev_handle;
    char                           device_path[64];
    apple_ane_get_caps_t           caps;
    const apple_ane_soc_profile_t *soc;
    ane_ep_tracked_surface_t       surfaces[APPLE_ANE_MAX_SURFACES];

    /* Cached internal program surface for ane_ep_submit_graph() */
    uint32_t                       prog_surface_handle;
    uint64_t                       prog_surface_size;
    uint64_t                       prog_surface_iova;
    uint32_t                       next_td_tag;
};

typedef struct ane_ep_ort_slot {
    bool                      in_use;
    const OrtSessionOptions  *key;
    ane_ep_ort_binding_info_t info;
} ane_ep_ort_slot_t;

static ane_ep_ort_slot_t g_ort_bindings[ANE_EP_MAX_ORT_BINDINGS];
#if defined(_WIN32)
static SRWLOCK g_ort_bindings_lock = SRWLOCK_INIT;
static void ane_ep_ort_lock(void)   { AcquireSRWLockExclusive(&g_ort_bindings_lock); }
static void ane_ep_ort_unlock(void) { ReleaseSRWLockExclusive(&g_ort_bindings_lock); }
#else
static pthread_mutex_t g_ort_bindings_lock = PTHREAD_MUTEX_INITIALIZER;
static void ane_ep_ort_lock(void)   { (void)pthread_mutex_lock(&g_ort_bindings_lock); }
static void ane_ep_ort_unlock(void) { (void)pthread_mutex_unlock(&g_ort_bindings_lock); }
#endif

/* ==========================================================================
 * Overflow-Safe Arithmetic & Bounded String Helpers
 * ========================================================================== */

static bool ane_ep_mul_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0ULL && b > (UINT64_MAX / a)) {
        return false;
    }
    *out = a * b;
    return true;
}

static bool ane_ep_align_up_u64(uint64_t val, uint64_t align, uint64_t *out)
{
    uint64_t mask;
    if (align == 0ULL || (align & (align - 1ULL)) != 0ULL) {
        return false;
    }
    mask = align - 1ULL;
    if (val > (UINT64_MAX - mask)) {
        return false;
    }
    *out = (val + mask) & ~mask;
    return true;
}

static void ane_ep_copy_str(char *dst, size_t dst_cap, const char *src)
{
    size_t i = 0u;
    if (dst == NULL || dst_cap == 0u) {
        return;
    }
    if (src != NULL) {
        while (i + 1u < dst_cap && src[i] != '\0') {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void ane_ep_init_ioctl_hdr(apple_ane_ioctl_hdr_t *hdr, size_t struct_size)
{
    memset(hdr, 0, sizeof(*hdr));
    hdr->magic       = APPLE_ANE_IOCTL_MAGIC;
    hdr->abi_version = APPLE_ANE_ABI_VERSION;
    hdr->struct_size = (uint32_t)struct_size;
}

static bool ane_ep_hw_state_is_active(uint32_t hw_state)
{
    return (hw_state == (uint32_t)APPLE_ANE_STATE_RUNNING ||
            hw_state == (uint32_t)APPLE_ANE_STATE_IDLE_D3);
}

static apple_ane_status_t ane_ep_check_session_hw_ready(const ane_ep_session_t *session)
{
    if (session == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (session->caps.hw_state == (uint32_t)APPLE_ANE_STATE_STUB_ACPI ||
        session->caps.hw_state == (uint32_t)APPLE_ANE_STATE_HW_GATED) {
        return APPLE_ANE_ERR_HW_GATED;
    }
    if (session->caps.hw_state == (uint32_t)APPLE_ANE_STATE_FAULTED) {
        return APPLE_ANE_ERR_HW_FAULT;
    }
    if (!ane_ep_hw_state_is_active(session->caps.hw_state)) {
        return APPLE_ANE_ERR_STATE;
    }
    return APPLE_ANE_OK;
}

/* ==========================================================================
 * Default Platform Transport (Win32 DeviceIoControl / Non-Win32 Stub)
 * ========================================================================== */

#if defined(_WIN32)
static apple_ane_status_t ane_ep_win32_err_to_status(DWORD err)
{
    switch (err) {
    case ERROR_SUCCESS:            return APPLE_ANE_OK;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_DEV_NOT_EXIST:      return APPLE_ANE_ERR_NO_HW;
    case ERROR_NOT_READY:          return APPLE_ANE_ERR_HW_GATED;
    case ERROR_INVALID_HANDLE:     return APPLE_ANE_ERR_INVALID_HANDLE;
    case ERROR_INVALID_PARAMETER:  return APPLE_ANE_ERR_INVALID_ARG;
    case ERROR_INSUFFICIENT_BUFFER:
    case ERROR_MORE_DATA:          return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
    case ERROR_NOT_SUPPORTED:      return APPLE_ANE_ERR_UNSUPPORTED;
    case ERROR_BUSY:               return APPLE_ANE_ERR_BUSY;
    case ERROR_SEM_TIMEOUT:
    case ERROR_COUNTER_TIMEOUT:    return APPLE_ANE_ERR_TIMEOUT;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:        return APPLE_ANE_ERR_NO_MEMORY;
    case ERROR_NOACCESS:           return APPLE_ANE_ERR_DART_FAULT;
    default:                       return APPLE_ANE_ERR_HW_FAULT;
    }
}

static apple_ane_status_t ane_ep_win32_open(void *ctx, const char *device_path, void **handle_out)
{
    HANDLE h;
    const char *path = (device_path != NULL && device_path[0] != '\0')
                           ? device_path
                           : APPLE_ANE_WIN32_DEVICE_PATH;
    (void)ctx;
    if (handle_out == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    h = CreateFileA(path,
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL,
                    OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL,
                    NULL);
    if (h == INVALID_HANDLE_VALUE) {
        *handle_out = NULL;
        return ane_ep_win32_err_to_status(GetLastError());
    }
    *handle_out = (void *)h;
    return APPLE_ANE_OK;
}

static void ane_ep_win32_close(void *ctx, void *handle)
{
    (void)ctx;
    if (handle != NULL && handle != (void *)INVALID_HANDLE_VALUE) {
        CloseHandle((HANDLE)handle);
    }
}

static apple_ane_status_t ane_ep_win32_ioctl(void *ctx,
                                             void *handle,
                                             uint32_t ioctl_code,
                                             const void *in_buf,
                                             size_t in_size,
                                             void *out_buf,
                                             size_t out_size,
                                             size_t *bytes_returned_out)
{
    DWORD returned = 0u;
    BOOL ok;
    (void)ctx;

    if (handle == NULL || in_size > (size_t)MAXDWORD || out_size > (size_t)MAXDWORD) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    ok = DeviceIoControl((HANDLE)handle,
                         (DWORD)ioctl_code,
                         (LPVOID)(uintptr_t)in_buf,
                         (DWORD)in_size,
                         out_buf,
                         (DWORD)out_size,
                         &returned,
                         NULL);
    if (bytes_returned_out != NULL) {
        *bytes_returned_out = (size_t)returned;
    }
    if (out_buf != NULL && returned >= (DWORD)sizeof(apple_ane_ioctl_hdr_t)) {
        const apple_ane_ioctl_hdr_t *hdr = (const apple_ane_ioctl_hdr_t *)out_buf;
        if (hdr->status != (int32_t)APPLE_ANE_OK) {
            return (apple_ane_status_t)hdr->status;
        }
    }
    if (!ok) {
        return ane_ep_win32_err_to_status(GetLastError());
    }
    return APPLE_ANE_OK;
}
#else
static apple_ane_status_t ane_ep_host_noop_open(void *ctx,
                                                const char *device_path,
                                                void **handle_out)
{
    (void)ctx;
    (void)device_path;
    if (handle_out != NULL) {
        *handle_out = NULL;
    }
    return APPLE_ANE_ERR_NO_HW;
}

static void ane_ep_host_noop_close(void *ctx, void *handle)
{
    (void)ctx;
    (void)handle;
}

static apple_ane_status_t ane_ep_host_noop_ioctl(void *ctx,
                                                 void *handle,
                                                 uint32_t ioctl_code,
                                                 const void *in_buf,
                                                 size_t in_size,
                                                 void *out_buf,
                                                 size_t out_size,
                                                 size_t *bytes_returned_out)
{
    (void)ctx;
    (void)handle;
    (void)ioctl_code;
    (void)in_buf;
    (void)in_size;
    (void)out_buf;
    (void)out_size;
    if (bytes_returned_out != NULL) {
        *bytes_returned_out = 0u;
    }
    return APPLE_ANE_ERR_NO_HW;
}
#endif

static ane_ep_transport_ops_t ane_ep_default_transport(void)
{
    ane_ep_transport_ops_t ops;
    memset(&ops, 0, sizeof(ops));
#if defined(_WIN32)
    ops.open  = ane_ep_win32_open;
    ops.close = ane_ep_win32_close;
    ops.ioctl = ane_ep_win32_ioctl;
#else
    ops.open  = ane_ep_host_noop_open;
    ops.close = ane_ep_host_noop_close;
    ops.ioctl = ane_ep_host_noop_ioctl;
#endif
    return ops;
}

/* ==========================================================================
 * Tensor Alignment (64-Byte ANE SRAM Row Padding) & IEEE-754 FP16 Utilities
 * ========================================================================== */

ANE_EP_API uint32_t ANE_EP_CALL ane_ep_dtype_bytes(apple_ane_dtype_t dtype)
{
    switch (dtype) {
    case APPLE_ANE_DTYPE_RAW:
    case APPLE_ANE_DTYPE_INT8:
    case APPLE_ANE_DTYPE_UINT8:
        return 1u;
    case APPLE_ANE_DTYPE_FP16:
    case APPLE_ANE_DTYPE_INT16:
    case APPLE_ANE_DTYPE_BF16:
        return 2u;
    default:
        return 0u;
    }
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_calc_tensor_layout(
    uint32_t n,
    uint32_t c,
    uint32_t h,
    uint32_t w,
    apple_ane_dtype_t dtype,
    ane_ep_tensor_layout_t *out_layout)
{
    uint32_t elem_bytes;
    uint64_t row_unpadded;
    uint64_t row_stride;
    uint64_t plane_stride;
    uint64_t batch_stride;
    uint64_t padded_total;
    uint64_t unpadded_plane;
    uint64_t unpadded_batch;
    uint64_t unpadded_total;
    uint64_t alloc_bytes;

    if (out_layout == NULL || n == 0u || c == 0u || h == 0u || w == 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    elem_bytes = ane_ep_dtype_bytes(dtype);
    if (elem_bytes == 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }

    if (!ane_ep_mul_u64((uint64_t)w, (uint64_t)elem_bytes, &row_unpadded) ||
        row_unpadded > 0xFFFFFFFFULL) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    if (!ane_ep_align_up_u64(row_unpadded, (uint64_t)ANE_EP_ROW_ALIGN, &row_stride) ||
        row_stride > 0xFFFFFFFFULL) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    if (!ane_ep_mul_u64(row_stride, (uint64_t)h, &plane_stride) ||
        !ane_ep_mul_u64(plane_stride, (uint64_t)c, &batch_stride) ||
        !ane_ep_mul_u64(batch_stride, (uint64_t)n, &padded_total)) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    if (!ane_ep_mul_u64(row_unpadded, (uint64_t)h, &unpadded_plane) ||
        !ane_ep_mul_u64(unpadded_plane, (uint64_t)c, &unpadded_batch) ||
        !ane_ep_mul_u64(unpadded_batch, (uint64_t)n, &unpadded_total)) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    if (!ane_ep_align_up_u64(padded_total, (uint64_t)APPLE_ANE_PAGE_SIZE, &alloc_bytes)) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }

    memset(out_layout, 0, sizeof(*out_layout));
    out_layout->n                    = n;
    out_layout->c                    = c;
    out_layout->h                    = h;
    out_layout->w                    = w;
    out_layout->dtype                = dtype;
    out_layout->elem_bytes           = elem_bytes;
    out_layout->row_bytes_unpadded   = (uint32_t)row_unpadded;
    out_layout->row_stride_bytes     = (uint32_t)row_stride;
    out_layout->plane_stride_bytes   = plane_stride;
    out_layout->batch_stride_bytes   = batch_stride;
    out_layout->unpadded_total_bytes = unpadded_total;
    out_layout->padded_total_bytes   = padded_total;
    out_layout->surface_alloc_bytes  = alloc_bytes;
    return APPLE_ANE_OK;
}

static apple_ane_status_t ane_ep_validate_layout_struct(const ane_ep_tensor_layout_t *layout,
                                                        uint64_t *total_rows_out)
{
    ane_ep_tensor_layout_t recomputed;
    apple_ane_status_t st;
    uint64_t nc;
    uint64_t nch;

    if (layout == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    st = ane_ep_calc_tensor_layout(layout->n, layout->c, layout->h, layout->w,
                                   layout->dtype, &recomputed);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    if (layout->row_bytes_unpadded != recomputed.row_bytes_unpadded ||
        layout->row_stride_bytes != recomputed.row_stride_bytes ||
        layout->unpadded_total_bytes != recomputed.unpadded_total_bytes ||
        layout->padded_total_bytes != recomputed.padded_total_bytes) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (!ane_ep_mul_u64((uint64_t)layout->n, (uint64_t)layout->c, &nc) ||
        !ane_ep_mul_u64(nc, (uint64_t)layout->h, &nch)) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    *total_rows_out = nch;
    return APPLE_ANE_OK;
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_pack_tensor_64b(
    const ane_ep_tensor_layout_t *layout,
    const void *src_unpadded,
    size_t src_bytes,
    void *dst_padded,
    size_t dst_bytes)
{
    uint64_t total_rows = 0ULL;
    apple_ane_status_t st;
    const uint8_t *src = (const uint8_t *)src_unpadded;
    uint8_t *dst = (uint8_t *)dst_padded;
    size_t row_unpad;
    size_t row_stride;
    size_t pad_tail;

    if (src_unpadded == NULL || dst_padded == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    st = ane_ep_validate_layout_struct(layout, &total_rows);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    if ((uint64_t)src_bytes < layout->unpadded_total_bytes ||
        (uint64_t)dst_bytes < layout->padded_total_bytes) {
        return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
    }

    row_unpad  = (size_t)layout->row_bytes_unpadded;
    row_stride = (size_t)layout->row_stride_bytes;
    pad_tail   = row_stride - row_unpad;

    for (uint64_t r = 0ULL; r < total_rows; ++r) {
        const uint8_t *srow = src + (size_t)(r * (uint64_t)row_unpad);
        uint8_t       *drow = dst + (size_t)(r * (uint64_t)row_stride);
        memcpy(drow, srow, row_unpad);
        if (pad_tail > 0u) {
            memset(drow + row_unpad, 0, pad_tail);
        }
    }
    return APPLE_ANE_OK;
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_unpack_tensor_64b(
    const ane_ep_tensor_layout_t *layout,
    const void *src_padded,
    size_t src_bytes,
    void *dst_unpadded,
    size_t dst_bytes)
{
    uint64_t total_rows = 0ULL;
    apple_ane_status_t st;
    const uint8_t *src = (const uint8_t *)src_padded;
    uint8_t *dst = (uint8_t *)dst_unpadded;
    size_t row_unpad;
    size_t row_stride;

    if (src_padded == NULL || dst_unpadded == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    st = ane_ep_validate_layout_struct(layout, &total_rows);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    if ((uint64_t)src_bytes < layout->padded_total_bytes ||
        (uint64_t)dst_bytes < layout->unpadded_total_bytes) {
        return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
    }

    row_unpad  = (size_t)layout->row_bytes_unpadded;
    row_stride = (size_t)layout->row_stride_bytes;

    for (uint64_t r = 0ULL; r < total_rows; ++r) {
        const uint8_t *srow = src + (size_t)(r * (uint64_t)row_stride);
        uint8_t       *drow = dst + (size_t)(r * (uint64_t)row_unpad);
        memcpy(drow, srow, row_unpad);
    }
    return APPLE_ANE_OK;
}

ANE_EP_API uint16_t ANE_EP_CALL ane_ep_fp32_to_fp16(float value)
{
    uint32_t bits = 0u;
    uint32_t sign;
    uint32_t exp;
    uint32_t mant;
    int32_t  unbiased_exp;

    memcpy(&bits, &value, sizeof(bits));
    sign = (bits >> 16u) & 0x8000u;
    exp  = (bits >> 23u) & 0xFFu;
    mant = bits & 0x007FFFFFu;

    if (exp == 0xFFu) {
        /* Inf or NaN */
        if (mant == 0u) {
            return (uint16_t)(sign | 0x7C00u);
        }
        return (uint16_t)(sign | 0x7E00u | ((mant >> 13u) & 0x03FFu));
    }

    unbiased_exp = (int32_t)exp - 127;
    if (unbiased_exp > 15) {
        /* Overflow -> signed Inf */
        return (uint16_t)(sign | 0x7C00u);
    }
    if (unbiased_exp < -24) {
        /* Underflow -> signed zero */
        return (uint16_t)sign;
    }
    if (unbiased_exp < -14) {
        /* Subnormal FP16 with round-to-nearest-even */
        uint32_t shift = (uint32_t)(-14 - unbiased_exp);
        uint32_t sig = mant | 0x00800000u;
        uint32_t rshift = shift + 13u;
        uint32_t half_bit = 1u << (rshift - 1u);
        uint32_t rem_mask = (1u << rshift) - 1u;
        uint32_t frac = sig >> rshift;
        uint32_t rem = sig & rem_mask;
        if (rem > half_bit || (rem == half_bit && (frac & 1u) != 0u)) {
            frac++;
        }
        return (uint16_t)(sign | frac);
    }

    /* Normal FP16 with round-to-nearest-even */
    {
        uint32_t h_exp = (uint32_t)(unbiased_exp + 15);
        uint32_t frac = mant >> 13u;
        uint32_t rem = mant & 0x1FFFu;
        if (rem > 0x1000u || (rem == 0x1000u && (frac & 1u) != 0u)) {
            frac++;
            if (frac == 0x0400u) {
                frac = 0u;
                h_exp++;
                if (h_exp >= 31u) {
                    return (uint16_t)(sign | 0x7C00u);
                }
            }
        }
        return (uint16_t)(sign | (h_exp << 10u) | frac);
    }
}

ANE_EP_API float ANE_EP_CALL ane_ep_fp16_to_fp32(uint16_t bits)
{
    uint32_t sign = ((uint32_t)(bits & 0x8000u)) << 16u;
    uint32_t exp  = ((uint32_t)bits >> 10u) & 0x1Fu;
    uint32_t mant = (uint32_t)(bits & 0x03FFu);
    uint32_t out_bits;
    float    out_val = 0.0f;

    if (exp == 0u) {
        if (mant == 0u) {
            out_bits = sign;
        } else {
            uint32_t f_exp = 113u; /* 127 - 14 */
            while ((mant & 0x0400u) == 0u) {
                mant <<= 1u;
                f_exp--;
            }
            mant &= 0x03FFu;
            out_bits = sign | (f_exp << 23u) | (mant << 13u);
        }
    } else if (exp == 31u) {
        if (mant == 0u) {
            out_bits = sign | 0x7F800000u;
        } else {
            out_bits = sign | 0x7FC00000u | (mant << 13u);
        }
    } else {
        uint32_t f_exp = exp + (127u - 15u);
        out_bits = sign | (f_exp << 23u) | (mant << 13u);
    }

    memcpy(&out_val, &out_bits, sizeof(out_val));
    return out_val;
}

ANE_EP_API const char * ANE_EP_CALL ane_ep_status_string(apple_ane_status_t status)
{
    switch (status) {
    case APPLE_ANE_OK:                   return "APPLE_ANE_OK";
    case APPLE_ANE_ERR_INVALID_ARG:      return "APPLE_ANE_ERR_INVALID_ARG";
    case APPLE_ANE_ERR_BAD_MAGIC:        return "APPLE_ANE_ERR_BAD_MAGIC";
    case APPLE_ANE_ERR_BAD_VERSION:      return "APPLE_ANE_ERR_BAD_VERSION";
    case APPLE_ANE_ERR_BUFFER_TOO_SMALL: return "APPLE_ANE_ERR_BUFFER_TOO_SMALL";
    case APPLE_ANE_ERR_UNSUPPORTED:      return "APPLE_ANE_ERR_UNSUPPORTED";
    case APPLE_ANE_ERR_INVALID_HANDLE:   return "APPLE_ANE_ERR_INVALID_HANDLE";
    case APPLE_ANE_ERR_NO_MEMORY:        return "APPLE_ANE_ERR_NO_MEMORY";
    case APPLE_ANE_ERR_OUT_OF_RANGE:     return "APPLE_ANE_ERR_OUT_OF_RANGE";
    case APPLE_ANE_ERR_MISALIGNED:       return "APPLE_ANE_ERR_MISALIGNED";
    case APPLE_ANE_ERR_BUSY:             return "APPLE_ANE_ERR_BUSY";
    case APPLE_ANE_ERR_TIMEOUT:          return "APPLE_ANE_ERR_TIMEOUT";
    case APPLE_ANE_ERR_STATE:            return "APPLE_ANE_ERR_STATE";
    case APPLE_ANE_ERR_HW_FAULT:         return "APPLE_ANE_ERR_HW_FAULT";
    case APPLE_ANE_ERR_HW_GATED:         return "APPLE_ANE_ERR_HW_GATED";
    case APPLE_ANE_ERR_NO_HW:            return "APPLE_ANE_ERR_NO_HW";
    case APPLE_ANE_ERR_DART_FAULT:       return "APPLE_ANE_ERR_DART_FAULT";
    default:                             return "APPLE_ANE_ERR_UNKNOWN";
    }
}

/* ==========================================================================
 * Internal Surface Table & IOCTL Dispatch Helpers
 * ========================================================================== */

static ane_ep_tracked_surface_t *ane_ep_find_surface_mut(ane_ep_session_t *session,
                                                         uint32_t handle)
{
    if (session == NULL || handle == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < APPLE_ANE_MAX_SURFACES; ++i) {
        if (session->surfaces[i].in_use && session->surfaces[i].info.handle == handle) {
            return &session->surfaces[i];
        }
    }
    return NULL;
}

static const ane_ep_tracked_surface_t *ane_ep_find_surface_const(const ane_ep_session_t *session,
                                                                 uint32_t handle)
{
    if (session == NULL || handle == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < APPLE_ANE_MAX_SURFACES; ++i) {
        if (session->surfaces[i].in_use && session->surfaces[i].info.handle == handle) {
            return &session->surfaces[i];
        }
    }
    return NULL;
}

static apple_ane_status_t ane_ep_do_ioctl(ane_ep_session_t *session,
                                          uint32_t ioctl_code,
                                          const void *in_buf,
                                          size_t in_size,
                                          void *out_buf,
                                          size_t out_size,
                                          size_t *bytes_returned_out)
{
    size_t returned = 0u;
    apple_ane_status_t st;

    if (session == NULL || session->transport.ioctl == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    st = session->transport.ioctl(session->transport.ctx,
                                  session->dev_handle,
                                  ioctl_code,
                                  in_buf,
                                  in_size,
                                  out_buf,
                                  out_size,
                                  &returned);
    if (bytes_returned_out != NULL) {
        *bytes_returned_out = returned;
    }
    if (out_buf != NULL && returned >= sizeof(apple_ane_ioctl_hdr_t)) {
        const apple_ane_ioctl_hdr_t *hdr = (const apple_ane_ioctl_hdr_t *)out_buf;
        if (hdr->status != (int32_t)APPLE_ANE_OK) {
            return (apple_ane_status_t)hdr->status;
        }
    }
    return st;
}

/* ==========================================================================
 * Direct Session C ABI: Open / Close / Caps / Stats / MCDM Info
 * ========================================================================== */

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_open(
    const char *device_path,
    ane_ep_session_t **out_session)
{
    return ane_ep_open_with_transport(device_path, NULL, out_session);
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_open_with_transport(
    const char *device_path,
    const ane_ep_transport_ops_t *transport,
    ane_ep_session_t **out_session)
{
    ane_ep_session_t *sess;
    ane_ep_transport_ops_t ops;
    apple_ane_status_t st;
    const char *path = (device_path != NULL && device_path[0] != '\0')
                           ? device_path
                           : APPLE_ANE_WIN32_DEVICE_PATH;

    if (out_session == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    *out_session = NULL;

    if (transport != NULL) {
        if (transport->open == NULL || transport->close == NULL || transport->ioctl == NULL) {
            return APPLE_ANE_ERR_INVALID_ARG;
        }
        ops = *transport;
    } else {
        ops = ane_ep_default_transport();
    }

    sess = (ane_ep_session_t *)calloc(1u, sizeof(*sess));
    if (sess == NULL) {
        return APPLE_ANE_ERR_NO_MEMORY;
    }
    sess->transport   = ops;
    sess->next_td_tag = 1u;
    ane_ep_copy_str(sess->device_path, sizeof(sess->device_path), path);

    st = sess->transport.open(sess->transport.ctx, sess->device_path, &sess->dev_handle);
    if (st != APPLE_ANE_OK) {
        free(sess);
        return st;
    }

    st = ane_ep_query_caps(sess, &sess->caps);
    if (st != APPLE_ANE_OK) {
        sess->transport.close(sess->transport.ctx, sess->dev_handle);
        free(sess);
        return st;
    }
    sess->soc = apple_ane_soc_find_by_id((apple_ane_soc_id_t)sess->caps.soc_id);

    *out_session = sess;
    return APPLE_ANE_OK;
}

ANE_EP_API void ANE_EP_CALL ane_ep_close(ane_ep_session_t *session)
{
    if (session == NULL) {
        return;
    }
    if (session->prog_surface_handle != 0u) {
        (void)ane_ep_free_surface(session, session->prog_surface_handle);
        session->prog_surface_handle = 0u;
        session->prog_surface_size   = 0ULL;
        session->prog_surface_iova   = 0ULL;
    }
    if (session->transport.close != NULL) {
        session->transport.close(session->transport.ctx, session->dev_handle);
    }
    memset(session, 0, sizeof(*session));
    free(session);
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_query_caps(
    ane_ep_session_t *session,
    apple_ane_get_caps_t *out_caps)
{
    apple_ane_get_caps_t req;
    size_t returned = 0u;
    apple_ane_status_t st;

    if (session == NULL || out_caps == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }

    memset(&req, 0, sizeof(req));
    ane_ep_init_ioctl_hdr(&req.hdr, sizeof(req));

    st = ane_ep_do_ioctl(session, IOCTL_APPLE_ANE_GET_CAPS,
                         &req, sizeof(req), &req, sizeof(req), &returned);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    if (returned < sizeof(req)) {
        return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
    }
    session->caps = req;
    session->soc  = apple_ane_soc_find_by_id((apple_ane_soc_id_t)req.soc_id);
    *out_caps     = req;
    return APPLE_ANE_OK;
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_query_stats(
    ane_ep_session_t *session,
    apple_ane_stats_t *out_stats)
{
    apple_ane_stats_t req;
    size_t returned = 0u;
    apple_ane_status_t st;

    if (session == NULL || out_stats == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }

    memset(&req, 0, sizeof(req));
    ane_ep_init_ioctl_hdr(&req.hdr, sizeof(req));

    st = ane_ep_do_ioctl(session, IOCTL_APPLE_ANE_GET_STATS,
                         &req, sizeof(req), &req, sizeof(req), &returned);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    if (returned < sizeof(req)) {
        return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
    }
    *out_stats = req;
    return APPLE_ANE_OK;
}

static void ane_ep_describe_hw_state(const apple_ane_get_caps_t *caps,
                                     char *buf,
                                     size_t cap)
{
    if (caps->hw_state == (uint32_t)APPLE_ANE_STATE_STUB_ACPI) {
        ane_ep_copy_str(buf, cap,
                        "AppleAne is in STUB_ACPI mode (0 ANE BARs / legacy APPL8900); CPU fallback required");
    } else if (caps->hw_state == (uint32_t)APPLE_ANE_STATE_HW_GATED) {
        ane_ep_copy_str(buf, cap,
                        "AppleAne is in HW_GATED mode (EL2 HV_WIN_FLAG_ANE / PMGR inactive); CPU fallback required");
    } else if (caps->hw_state == (uint32_t)APPLE_ANE_STATE_FAULTED) {
        ane_ep_copy_str(buf, cap,
                        "AppleAne hardware is FAULTED (watchdog storm guard tripped); CPU fallback required");
    } else if (ane_ep_hw_state_is_active(caps->hw_state)) {
        (void)snprintf(buf, cap,
                       "AppleAne H%u NPU active (SoC 0x%04X, %u cores, %u.%u TOPS, %u KiB SRAM)",
                       caps->ane_gen,
                       caps->soc_id,
                       caps->core_count,
                       caps->peak_tops_x10 / 10u,
                       caps->peak_tops_x10 % 10u,
                       caps->sram_size_kib);
    } else {
        (void)snprintf(buf, cap,
                       "AppleAne hardware not ready (hw_state=%u); CPU fallback required",
                       caps->hw_state);
    }
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_get_mcdm_adapter_info(
    ane_ep_session_t *session,
    ane_ep_mcdm_adapter_info_t *out_info)
{
    apple_ane_get_caps_t caps;
    apple_ane_status_t st;

    if (session == NULL || out_info == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    st = ane_ep_query_caps(session, &caps);
    if (st != APPLE_ANE_OK) {
        return st;
    }

    memset(out_info, 0, sizeof(*out_info));
    out_info->soc_id        = caps.soc_id;
    out_info->ane_gen       = caps.ane_gen;
    out_info->ane_type      = caps.ane_type;
    out_info->core_count    = caps.core_count;
    out_info->peak_tops_x10 = caps.peak_tops_x10;
    out_info->sram_size_kib = caps.sram_size_kib;
    out_info->hw_state      = caps.hw_state;
    out_info->cap_flags     = caps.cap_flags;
    out_info->compute_only  = ((caps.cap_flags & APPLE_ANE_CAP_COMPUTE_ONLY) != 0ULL);
    out_info->rtkit_ready   = ((caps.cap_flags & APPLE_ANE_CAP_RTKIT_READY) != 0ULL);
    out_info->stub_mode     = ((caps.cap_flags & APPLE_ANE_CAP_STUB_MODE) != 0ULL) ||
                              (caps.hw_state == (uint32_t)APPLE_ANE_STATE_STUB_ACPI);
    out_info->el2_gated     = ((caps.cap_flags & APPLE_ANE_CAP_EL2_GATED) != 0ULL) ||
                              (caps.hw_state == (uint32_t)APPLE_ANE_STATE_HW_GATED);
    out_info->hw_ready      = ane_ep_hw_state_is_active(caps.hw_state) &&
                              ((caps.cap_flags & APPLE_ANE_CAP_HW_ACTIVE) != 0ULL);
    ane_ep_copy_str(out_info->device_path, sizeof(out_info->device_path), session->device_path);
    ane_ep_copy_str(out_info->ep_dll_name, sizeof(out_info->ep_dll_name), ANE_EP_EP_DLL_NAME);
    ane_ep_describe_hw_state(&caps, out_info->status_reason, sizeof(out_info->status_reason));
    return APPLE_ANE_OK;
}

/* ==========================================================================
 * Surface Allocation, Free, Tensor Upload & Readback (`IOCTL_APPLE_ANE_*`)
 * ========================================================================== */

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_alloc_surface(
    ane_ep_session_t *session,
    const ane_ep_surface_desc_t *desc,
    ane_ep_surface_t *out_surface)
{
    apple_ane_alloc_surface_t req;
    ane_ep_tensor_layout_t layout;
    bool has_layout = false;
    uint64_t alloc_size = 0ULL;
    size_t returned = 0u;
    apple_ane_status_t st;

    if (session == NULL || desc == NULL || out_surface == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    st = ane_ep_check_session_hw_ready(session);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    if ((desc->usage_flags & ~APPLE_ANE_SURF_FLAGS_MASK) != 0u ||
        desc->dtype > APPLE_ANE_DTYPE_BF16) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    if (desc->dtype == APPLE_ANE_DTYPE_BF16 &&
        (session->caps.cap_flags & APPLE_ANE_CAP_BF16) == 0ULL) {
        return APPLE_ANE_ERR_UNSUPPORTED;
    }

    memset(&layout, 0, sizeof(layout));
    if (desc->dim_c > 0u || desc->dim_h > 0u || desc->dim_w > 0u) {
        uint32_t n = (desc->dim_n == 0u) ? 1u : desc->dim_n;
        st = ane_ep_calc_tensor_layout(n, desc->dim_c, desc->dim_h, desc->dim_w,
                                       desc->dtype, &layout);
        if (st != APPLE_ANE_OK) {
            return st;
        }
        alloc_size = layout.padded_total_bytes;
        if (desc->size_bytes > alloc_size) {
            alloc_size = desc->size_bytes;
        }
        has_layout = true;
    } else {
        if (desc->size_bytes == 0ULL) {
            return APPLE_ANE_ERR_INVALID_ARG;
        }
        alloc_size = desc->size_bytes;
    }

    memset(&req, 0, sizeof(req));
    ane_ep_init_ioctl_hdr(&req.hdr, sizeof(req));
    req.usage_flags = desc->usage_flags;
    req.dtype       = (uint32_t)desc->dtype;
    req.size_bytes  = alloc_size;
    req.dim_n       = has_layout ? layout.n : desc->dim_n;
    req.dim_c       = has_layout ? layout.c : desc->dim_c;
    req.dim_h       = has_layout ? layout.h : desc->dim_h;
    req.dim_w       = has_layout ? layout.w : desc->dim_w;

    st = ane_ep_do_ioctl(session, IOCTL_APPLE_ANE_ALLOC_SURFACE,
                         &req, sizeof(req), &req, sizeof(req), &returned);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    if (returned < sizeof(req) || req.surface_handle == 0u) {
        return APPLE_ANE_ERR_HW_FAULT;
    }

    memset(out_surface, 0, sizeof(*out_surface));
    out_surface->handle      = req.surface_handle;
    out_surface->usage_flags = desc->usage_flags;
    out_surface->dtype       = desc->dtype;
    out_surface->dart_sid    = req.dart_sid;
    out_surface->actual_size = req.actual_size;
    out_surface->device_iova = req.device_iova;
    out_surface->layout      = layout;
    out_surface->has_layout  = has_layout;

    /* Track surface locally for bounds & IOVA resolution during graph lowering */
    for (uint32_t i = 0u; i < APPLE_ANE_MAX_SURFACES; ++i) {
        if (!session->surfaces[i].in_use) {
            session->surfaces[i].in_use = true;
            session->surfaces[i].info   = *out_surface;
            return APPLE_ANE_OK;
        }
    }

    /* Local table full -> release kernel allocation cleanly */
    {
        apple_ane_free_surface_t freq;
        memset(&freq, 0, sizeof(freq));
        ane_ep_init_ioctl_hdr(&freq.hdr, sizeof(freq));
        freq.surface_handle = req.surface_handle;
        (void)ane_ep_do_ioctl(session, IOCTL_APPLE_ANE_FREE_SURFACE,
                              &freq, sizeof(freq), &freq, sizeof(freq), NULL);
    }
    memset(out_surface, 0, sizeof(*out_surface));
    return APPLE_ANE_ERR_NO_MEMORY;
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_free_surface(
    ane_ep_session_t *session,
    uint32_t surface_handle)
{
    apple_ane_free_surface_t req;
    size_t returned = 0u;
    apple_ane_status_t st;
    ane_ep_tracked_surface_t *tracked;

    if (session == NULL || surface_handle == 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }

    memset(&req, 0, sizeof(req));
    ane_ep_init_ioctl_hdr(&req.hdr, sizeof(req));
    req.surface_handle = surface_handle;

    st = ane_ep_do_ioctl(session, IOCTL_APPLE_ANE_FREE_SURFACE,
                         &req, sizeof(req), &req, sizeof(req), &returned);
    if (st != APPLE_ANE_OK) {
        return st;
    }

    tracked = ane_ep_find_surface_mut(session, surface_handle);
    if (tracked != NULL) {
        memset(tracked, 0, sizeof(*tracked));
    }
    return APPLE_ANE_OK;
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_write_tensor(
    ane_ep_session_t *session,
    uint32_t surface_handle,
    uint64_t byte_offset,
    const void *src_data,
    size_t src_bytes,
    const ane_ep_tensor_layout_t *pad_layout_opt)
{
    apple_ane_status_t st;
    uint64_t payload_len;
    uint64_t total_in_u64;
    size_t total_in;
    uint8_t *wire_buf;
    apple_ane_surface_xfer_t out_hdr;
    size_t returned = 0u;

    if (session == NULL || surface_handle == 0u || src_data == NULL || src_bytes == 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    st = ane_ep_check_session_hw_ready(session);
    if (st != APPLE_ANE_OK) {
        return st;
    }

    if (pad_layout_opt != NULL) {
        uint64_t rows = 0ULL;
        st = ane_ep_validate_layout_struct(pad_layout_opt, &rows);
        if (st != APPLE_ANE_OK) {
            return st;
        }
        if ((uint64_t)src_bytes != pad_layout_opt->unpadded_total_bytes) {
            return APPLE_ANE_ERR_INVALID_ARG;
        }
        payload_len = pad_layout_opt->padded_total_bytes;
    } else {
        payload_len = (uint64_t)src_bytes;
    }

    if (payload_len == 0ULL ||
        payload_len > ((uint64_t)SIZE_MAX - (uint64_t)sizeof(apple_ane_surface_xfer_t))) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    total_in_u64 = (uint64_t)sizeof(apple_ane_surface_xfer_t) + payload_len;
    total_in = (size_t)total_in_u64;

    wire_buf = (uint8_t *)malloc(total_in);
    if (wire_buf == NULL) {
        return APPLE_ANE_ERR_NO_MEMORY;
    }

    {
        apple_ane_surface_xfer_t in_hdr;
        memset(&in_hdr, 0, sizeof(in_hdr));
        ane_ep_init_ioctl_hdr(&in_hdr.hdr, sizeof(in_hdr));
        in_hdr.surface_handle = surface_handle;
        in_hdr.offset         = byte_offset;
        in_hdr.length         = payload_len;
        memcpy(wire_buf, &in_hdr, sizeof(in_hdr));
    }

    if (pad_layout_opt != NULL) {
        st = ane_ep_pack_tensor_64b(pad_layout_opt, src_data, src_bytes,
                                    wire_buf + sizeof(apple_ane_surface_xfer_t),
                                    (size_t)payload_len);
        if (st != APPLE_ANE_OK) {
            free(wire_buf);
            return st;
        }
    } else {
        memcpy(wire_buf + sizeof(apple_ane_surface_xfer_t), src_data, (size_t)payload_len);
    }

    memset(&out_hdr, 0, sizeof(out_hdr));
    st = ane_ep_do_ioctl(session, IOCTL_APPLE_ANE_WRITE_SURFACE,
                         wire_buf, total_in, &out_hdr, sizeof(out_hdr), &returned);
    free(wire_buf);

    if (st != APPLE_ANE_OK) {
        return st;
    }
    if (returned < sizeof(out_hdr) || out_hdr.bytes_copied != payload_len) {
        return APPLE_ANE_ERR_HW_FAULT;
    }
    return APPLE_ANE_OK;
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_read_tensor(
    ane_ep_session_t *session,
    uint32_t surface_handle,
    uint64_t byte_offset,
    void *dst_data,
    size_t dst_bytes,
    const ane_ep_tensor_layout_t *pad_layout_opt)
{
    apple_ane_status_t st;
    uint64_t payload_len;
    size_t total_out;
    uint8_t *wire_buf;
    apple_ane_surface_xfer_t in_hdr;
    apple_ane_surface_xfer_t out_hdr;
    size_t returned = 0u;

    if (session == NULL || surface_handle == 0u || dst_data == NULL || dst_bytes == 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    st = ane_ep_check_session_hw_ready(session);
    if (st != APPLE_ANE_OK) {
        return st;
    }

    if (pad_layout_opt != NULL) {
        uint64_t rows = 0ULL;
        st = ane_ep_validate_layout_struct(pad_layout_opt, &rows);
        if (st != APPLE_ANE_OK) {
            return st;
        }
        if ((uint64_t)dst_bytes != pad_layout_opt->unpadded_total_bytes) {
            return APPLE_ANE_ERR_INVALID_ARG;
        }
        payload_len = pad_layout_opt->padded_total_bytes;
    } else {
        payload_len = (uint64_t)dst_bytes;
    }

    if (payload_len == 0ULL ||
        payload_len > ((uint64_t)SIZE_MAX - (uint64_t)sizeof(apple_ane_surface_xfer_t))) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    total_out = sizeof(apple_ane_surface_xfer_t) + (size_t)payload_len;

    wire_buf = (uint8_t *)malloc(total_out);
    if (wire_buf == NULL) {
        return APPLE_ANE_ERR_NO_MEMORY;
    }

    memset(&in_hdr, 0, sizeof(in_hdr));
    ane_ep_init_ioctl_hdr(&in_hdr.hdr, sizeof(in_hdr));
    in_hdr.surface_handle = surface_handle;
    in_hdr.offset         = byte_offset;
    in_hdr.length         = payload_len;

    st = ane_ep_do_ioctl(session, IOCTL_APPLE_ANE_READ_SURFACE,
                         &in_hdr, sizeof(in_hdr), wire_buf, total_out, &returned);
    if (st != APPLE_ANE_OK) {
        free(wire_buf);
        return st;
    }
    if (returned < total_out) {
        free(wire_buf);
        return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
    }

    memcpy(&out_hdr, wire_buf, sizeof(out_hdr));
    if (out_hdr.bytes_copied != payload_len) {
        free(wire_buf);
        return APPLE_ANE_ERR_HW_FAULT;
    }

    if (pad_layout_opt != NULL) {
        st = ane_ep_unpack_tensor_64b(pad_layout_opt,
                                      wire_buf + sizeof(apple_ane_surface_xfer_t),
                                      (size_t)payload_len,
                                      dst_data,
                                      dst_bytes);
    } else {
        memcpy(dst_data, wire_buf + sizeof(apple_ane_surface_xfer_t), (size_t)payload_len);
        st = APPLE_ANE_OK;
    }

    free(wire_buf);
    return st;
}

/* ==========================================================================
 * Graph Lowering (FP16/INT8/BF16 1x1 Conv, MatMul, Elementwise -> ANE TDs)
 * ========================================================================== */

static bool ane_ep_op_is_valid(ane_ep_op_type_t op)
{
    return (op >= ANE_EP_OP_CONV1X1 && op <= ANE_EP_OP_ELEMWISE_GELU);
}

static bool ane_ep_op_needs_weights(ane_ep_op_type_t op)
{
    return (op == ANE_EP_OP_CONV1X1 || op == ANE_EP_OP_MATMUL);
}

static bool ane_ep_op_is_binary(ane_ep_op_type_t op)
{
    return (op == ANE_EP_OP_ELEMWISE_ADD || op == ANE_EP_OP_ELEMWISE_MUL);
}

static apple_ane_status_t ane_ep_register_binding(
    uint32_t surface_handle,
    apple_ane_surface_binding_t bindings[APPLE_ANE_MAX_BIND_SURFACES],
    uint64_t binding_iovas[APPLE_ANE_MAX_BIND_SURFACES],
    uint32_t *binding_count,
    uint64_t surface_iova,
    uint8_t *slot_out)
{
    for (uint32_t i = 0u; i < *binding_count; ++i) {
        if (bindings[i].surface_handle == surface_handle && bindings[i].byte_offset == 0u) {
            *slot_out = (uint8_t)i;
            return APPLE_ANE_OK;
        }
    }
    if (*binding_count >= APPLE_ANE_MAX_BIND_SURFACES) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    {
        uint32_t idx = *binding_count;
        bindings[idx].surface_handle = surface_handle;
        bindings[idx].byte_offset    = 0u;
        binding_iovas[idx]           = surface_iova;
        *binding_count               = idx + 1u;
        *slot_out                    = (uint8_t)idx;
    }
    return APPLE_ANE_OK;
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_lower_graph(
    const ane_ep_session_t *session,
    const ane_ep_graph_desc_t *graph,
    uint32_t queue_id,
    uint32_t task_flags,
    uint64_t program_iova,
    ane_ep_lowered_program_t *out_program)
{
    const apple_ane_soc_profile_t *soc;
    uint32_t op_count;
    uint32_t td_offset;
    uint32_t total_bytes;
    uint8_t *blob;
    ane_ep_program_header_t hdr;
    apple_ane_surface_binding_t bindings[APPLE_ANE_MAX_BIND_SURFACES];
    uint64_t binding_iovas[APPLE_ANE_MAX_BIND_SURFACES];
    uint32_t binding_count = 0u;
    uint32_t primary_weights_handle = 0u;
    uint64_t primary_weights_iova = 0ULL;
    uint32_t dtype_mask = 0u;
    uint64_t peak_sram = 0ULL;
    uint64_t sram_limit;
    uint64_t effective_prog_iova;
    bool is_h16;

    if (session == NULL || graph == NULL || out_program == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    memset(out_program, 0, sizeof(*out_program));

    if (graph->nodes == NULL || graph->node_count == 0u ||
        graph->node_count > ANE_EP_MAX_GRAPH_OPS || graph->reserved != 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if (queue_id >= APPLE_ANE_MAX_QUEUES) {
        return APPLE_ANE_ERR_OUT_OF_RANGE;
    }
    if ((task_flags & ~APPLE_ANE_TASK_FLAGS_MASK) != 0u) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    if ((program_iova & ((uint64_t)ANE_EP_PROG_ALIGN - 1ULL)) != 0ULL) {
        return APPLE_ANE_ERR_MISALIGNED;
    }

    soc = session->soc;
    if (soc == NULL) {
        soc = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8112);
    }
    is_h16 = (session->caps.ane_gen == (uint32_t)APPLE_ANE_GEN_H16) &&
             (soc != NULL && soc->ane_gen == APPLE_ANE_GEN_H16);

    sram_limit = (session->caps.sram_size_kib > 0u)
                     ? ((uint64_t)session->caps.sram_size_kib * 1024ULL)
                     : (32ULL * 1024ULL * 1024ULL);

    op_count    = graph->node_count;
    td_offset   = (uint32_t)sizeof(ane_ep_program_header_t) +
                  (op_count * (uint32_t)sizeof(ane_ep_lowered_op_record_t));
    total_bytes = td_offset + (op_count * ANE_EP_PROG_ALIGN);

    blob = (uint8_t *)calloc(1u, (size_t)total_bytes);
    if (blob == NULL) {
        return APPLE_ANE_ERR_NO_MEMORY;
    }

    memset(bindings, 0, sizeof(bindings));
    memset(binding_iovas, 0, sizeof(binding_iovas));

    /* First pass: validate nodes, compute 64B-padded strides, build op records */
    for (uint32_t i = 0u; i < op_count; ++i) {
        const ane_ep_graph_node_t *node = &graph->nodes[i];
        const ane_ep_tracked_surface_t *in_surf;
        const ane_ep_tracked_surface_t *in2_surf = NULL;
        const ane_ep_tracked_surface_t *wt_surf = NULL;
        const ane_ep_tracked_surface_t *out_surf;
        ane_ep_tensor_layout_t in_layout;
        ane_ep_tensor_layout_t out_layout;
        ane_ep_tensor_layout_t wt_layout;
        ane_ep_lowered_op_record_t rec;
        uint8_t in_slot = ANE_EP_BINDING_NONE;
        uint8_t in2_slot = ANE_EP_BINDING_NONE;
        uint8_t out_slot = ANE_EP_BINDING_NONE;
        uint8_t wt_slot = ANE_EP_BINDING_NONE;
        uint64_t node_working_bytes = 0ULL;
        apple_ane_status_t st;

        if (!ane_ep_op_is_valid(node->op)) {
            free(blob);
            return APPLE_ANE_ERR_UNSUPPORTED;
        }
        if (node->dtype == APPLE_ANE_DTYPE_RAW || node->dtype > APPLE_ANE_DTYPE_BF16) {
            free(blob);
            return APPLE_ANE_ERR_INVALID_ARG;
        }
        if (node->dtype == APPLE_ANE_DTYPE_BF16 &&
            (session->caps.cap_flags & APPLE_ANE_CAP_BF16) == 0ULL) {
            free(blob);
            return APPLE_ANE_ERR_UNSUPPORTED;
        }
        if (node->n == 0u || node->c_in == 0u || node->c_out == 0u ||
            node->h == 0u || node->w == 0u) {
            free(blob);
            return APPLE_ANE_ERR_INVALID_ARG;
        }
        if (!ane_ep_op_needs_weights(node->op) && node->c_out != node->c_in) {
            free(blob);
            return APPLE_ANE_ERR_INVALID_ARG;
        }

        st = ane_ep_calc_tensor_layout(node->n, node->c_in, node->h, node->w,
                                       node->dtype, &in_layout);
        if (st != APPLE_ANE_OK) {
            free(blob);
            return st;
        }
        st = ane_ep_calc_tensor_layout(node->n, node->c_out, node->h, node->w,
                                       node->dtype, &out_layout);
        if (st != APPLE_ANE_OK) {
            free(blob);
            return st;
        }

        in_surf  = ane_ep_find_surface_const(session, node->input_surface);
        out_surf = ane_ep_find_surface_const(session, node->output_surface);
        if (in_surf == NULL || out_surf == NULL) {
            free(blob);
            return APPLE_ANE_ERR_INVALID_HANDLE;
        }
        if (in_surf->info.actual_size < in_layout.padded_total_bytes ||
            out_surf->info.actual_size < out_layout.padded_total_bytes) {
            free(blob);
            return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
        }

        st = ane_ep_register_binding(in_surf->info.handle, bindings, binding_iovas,
                                     &binding_count, in_surf->info.device_iova, &in_slot);
        if (st != APPLE_ANE_OK) {
            free(blob);
            return st;
        }

        if (ane_ep_op_is_binary(node->op)) {
            if (node->input2_surface == 0u) {
                free(blob);
                return APPLE_ANE_ERR_INVALID_ARG;
            }
            in2_surf = ane_ep_find_surface_const(session, node->input2_surface);
            if (in2_surf == NULL) {
                free(blob);
                return APPLE_ANE_ERR_INVALID_HANDLE;
            }
            if (in2_surf->info.actual_size < in_layout.padded_total_bytes) {
                free(blob);
                return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
            }
            st = ane_ep_register_binding(in2_surf->info.handle, bindings, binding_iovas,
                                         &binding_count, in2_surf->info.device_iova, &in2_slot);
            if (st != APPLE_ANE_OK) {
                free(blob);
                return st;
            }
        }

        st = ane_ep_register_binding(out_surf->info.handle, bindings, binding_iovas,
                                     &binding_count, out_surf->info.device_iova, &out_slot);
        if (st != APPLE_ANE_OK) {
            free(blob);
            return st;
        }

        memset(&wt_layout, 0, sizeof(wt_layout));
        if (ane_ep_op_needs_weights(node->op)) {
            if (node->weights_surface == 0u) {
                free(blob);
                return APPLE_ANE_ERR_INVALID_ARG;
            }
            wt_surf = ane_ep_find_surface_const(session, node->weights_surface);
            if (wt_surf == NULL) {
                free(blob);
                return APPLE_ANE_ERR_INVALID_HANDLE;
            }
            /* Weights stored as [1, 1, c_out, c_in] with 64-byte row padding */
            st = ane_ep_calc_tensor_layout(1u, 1u, node->c_out, node->c_in,
                                           node->dtype, &wt_layout);
            if (st != APPLE_ANE_OK) {
                free(blob);
                return st;
            }
            if (wt_surf->info.actual_size < wt_layout.padded_total_bytes) {
                free(blob);
                return APPLE_ANE_ERR_BUFFER_TOO_SMALL;
            }
            if (primary_weights_handle == 0u || primary_weights_handle == wt_surf->info.handle) {
                primary_weights_handle = wt_surf->info.handle;
                primary_weights_iova   = wt_surf->info.device_iova;
            } else {
                /* Multi-layer graph with distinct weights surface -> bind in BAR1 slot */
                st = ane_ep_register_binding(wt_surf->info.handle, bindings, binding_iovas,
                                             &binding_count, wt_surf->info.device_iova, &wt_slot);
                if (st != APPLE_ANE_OK) {
                    free(blob);
                    return st;
                }
            }
        }

        node_working_bytes = in_layout.padded_total_bytes + out_layout.padded_total_bytes +
                             wt_layout.padded_total_bytes;
        if (in2_surf != NULL) {
            node_working_bytes += in_layout.padded_total_bytes;
        }
        if (node_working_bytes > peak_sram) {
            peak_sram = node_working_bytes;
        }

        dtype_mask |= (1u << (uint32_t)node->dtype);

        memset(&rec, 0, sizeof(rec));
        rec.op_type             = (uint32_t)node->op;
        rec.dtype               = (uint32_t)node->dtype;
        rec.n                   = node->n;
        rec.c_in                = node->c_in;
        rec.c_out               = node->c_out;
        rec.h                   = node->h;
        rec.w                   = node->w;
        rec.in_row_stride       = in_layout.row_stride_bytes;
        rec.out_row_stride      = out_layout.row_stride_bytes;
        rec.weight_row_stride   = wt_layout.row_stride_bytes;
        rec.in_binding_idx      = in_slot;
        rec.in2_binding_idx     = in2_slot;
        rec.out_binding_idx     = out_slot;
        rec.weights_binding_idx = wt_slot;
        rec.quant_scale_q16     = (node->quant_scale_q16 != 0) ? node->quant_scale_q16 : 65536;
        rec.quant_zero_point    = node->quant_zero_point;
        rec.tile_k_chunks       = (uint32_t)((node_working_bytes + sram_limit - 1ULL) / sram_limit);
        if (rec.tile_k_chunks == 0u) {
            rec.tile_k_chunks = 1u;
        }

        memcpy(blob + sizeof(ane_ep_program_header_t) +
                   ((size_t)i * sizeof(ane_ep_lowered_op_record_t)),
               &rec, sizeof(rec));
    }

    /* Second pass: emit 64B-aligned hardware Task Descriptors (H14 256b or H16 512b ext) */
    effective_prog_iova = (program_iova != 0ULL) ? program_iova : (uint64_t)APPLE_ANE_PAGE_SIZE;

    for (uint32_t i = 0u; i < op_count; ++i) {
        const ane_ep_graph_node_t *node = &graph->nodes[i];
        apple_ane_task_params_t tp;
        apple_ane_status_t st;
        uint32_t tag = i + 1u;
        uint8_t *td_dst = blob + td_offset + ((size_t)i * ANE_EP_PROG_ALIGN);

        memset(&tp, 0, sizeof(tp));
        tp.queue_id      = queue_id;
        tp.task_flags    = task_flags;
        tp.program_iova  = effective_prog_iova + (uint64_t)td_offset +
                           ((uint64_t)i * (uint64_t)ANE_EP_PROG_ALIGN);
        tp.program_size  = ANE_EP_PROG_ALIGN;
        tp.weights_iova  = primary_weights_iova;
        tp.td_count      = 1u;
        tp.binding_count = binding_count;
        for (uint32_t b = 0u; b < binding_count; ++b) {
            tp.binding_iovas[b] = (binding_iovas[b] != 0ULL)
                                      ? binding_iovas[b]
                                      : ((uint64_t)(b + 2u) * (uint64_t)APPLE_ANE_PAGE_SIZE);
        }

        if (is_h16) {
            apple_ane_h16_td_ext_t ext;
            st = apple_ane_h16_td_ext_init(&ext, soc, &tp, node->dtype, tag);
            if (st != APPLE_ANE_OK) {
                free(blob);
                return st;
            }
            memcpy(td_dst, &ext, sizeof(ext));
        } else {
            apple_ane_td_t td;
            st = apple_ane_td_build_for_soc(&td, soc, &tp, node->dtype, tag);
            if (st != APPLE_ANE_OK) {
                free(blob);
                return st;
            }
            memcpy(td_dst, &td, sizeof(td));
        }
    }

    memset(&hdr, 0, sizeof(hdr));
    hdr.magic               = ANE_EP_LOWERED_PROG_MAGIC;
    hdr.version             = ANE_EP_LOWERED_PROG_VER;
    hdr.ane_gen             = session->caps.ane_gen;
    hdr.soc_id              = session->caps.soc_id;
    hdr.op_count            = op_count;
    hdr.td_count            = op_count;
    hdr.td_offset           = td_offset;
    hdr.td_stride           = ANE_EP_PROG_ALIGN;
    hdr.row_align_bytes     = ANE_EP_ROW_ALIGN;
    hdr.binding_count       = binding_count;
    hdr.dtype_mask          = dtype_mask;
    hdr.total_program_bytes = total_bytes;
    hdr.sram_estimate_bytes = peak_sram;
    memcpy(blob, &hdr, sizeof(hdr));

    out_program->program_bytes       = blob;
    out_program->program_size        = total_bytes;
    out_program->td_count            = op_count;
    out_program->weights_handle      = primary_weights_handle;
    out_program->binding_count       = binding_count;
    memcpy(out_program->bindings, bindings, sizeof(bindings));
    out_program->sram_estimate_bytes = peak_sram;
    out_program->is_h16_ext          = is_h16;
    return APPLE_ANE_OK;
}

ANE_EP_API void ANE_EP_CALL ane_ep_free_lowered_program(ane_ep_lowered_program_t *program)
{
    if (program == NULL) {
        return;
    }
    free(program->program_bytes);
    memset(program, 0, sizeof(*program));
}

/* ==========================================================================
 * Graph Submission & Fence Wait (`WRITE_SURFACE` + `SUBMIT_TASK` + `WAIT_FENCE`)
 * ========================================================================== */

static apple_ane_status_t ane_ep_ensure_program_surface(ane_ep_session_t *session,
                                                        uint64_t required_bytes)
{
    ane_ep_surface_desc_t desc;
    ane_ep_surface_t surf;
    apple_ane_status_t st;

    if (session->prog_surface_handle != 0u && session->prog_surface_size >= required_bytes) {
        return APPLE_ANE_OK;
    }
    if (session->prog_surface_handle != 0u) {
        (void)ane_ep_free_surface(session, session->prog_surface_handle);
        session->prog_surface_handle = 0u;
        session->prog_surface_size   = 0ULL;
        session->prog_surface_iova   = 0ULL;
    }

    memset(&desc, 0, sizeof(desc));
    desc.usage_flags = APPLE_ANE_SURF_PROGRAM_HWX;
    desc.dtype       = APPLE_ANE_DTYPE_RAW;
    desc.size_bytes  = required_bytes;

    st = ane_ep_alloc_surface(session, &desc, &surf);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    session->prog_surface_handle = surf.handle;
    session->prog_surface_size   = surf.actual_size;
    session->prog_surface_iova   = surf.device_iova;
    return APPLE_ANE_OK;
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_submit_graph(
    ane_ep_session_t *session,
    const ane_ep_graph_desc_t *graph,
    uint32_t queue_id,
    uint32_t task_flags,
    uint64_t *out_fence_value)
{
    apple_ane_status_t st;
    ane_ep_lowered_program_t lowered;
    apple_ane_submit_task_t req;
    size_t returned = 0u;
    uint64_t estimated_prog_bytes;

    if (session == NULL || graph == NULL || out_fence_value == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }
    *out_fence_value = 0ULL;

    st = ane_ep_check_session_hw_ready(session);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    if (graph->nodes == NULL || graph->node_count == 0u ||
        graph->node_count > ANE_EP_MAX_GRAPH_OPS) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }

    /* Pre-validate graph BEFORE allocating/resizing kernel program surface */
    memset(&lowered, 0, sizeof(lowered));
    st = ane_ep_lower_graph(session, graph, queue_id, task_flags, 0ULL, &lowered);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    estimated_prog_bytes = (uint64_t)lowered.program_size;
    ane_ep_free_lowered_program(&lowered);

    /* Ensure DART-mapped HWX program surface is allocated and re-lower with real IOVA */
    st = ane_ep_ensure_program_surface(session, estimated_prog_bytes);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    st = ane_ep_lower_graph(session, graph, queue_id, task_flags,
                            session->prog_surface_iova, &lowered);
    if (st != APPLE_ANE_OK) {
        return st;
    }

    /* Upload lowered program + TDs via IOCTL_APPLE_ANE_WRITE_SURFACE */
    st = ane_ep_write_tensor(session, session->prog_surface_handle, 0ULL,
                             lowered.program_bytes, (size_t)lowered.program_size, NULL);
    if (st != APPLE_ANE_OK) {
        ane_ep_free_lowered_program(&lowered);
        return st;
    }

    /* Submit task to ANE hardware TQ via IOCTL_APPLE_ANE_SUBMIT_TASK */
    memset(&req, 0, sizeof(req));
    ane_ep_init_ioctl_hdr(&req.hdr, sizeof(req));
    req.queue_id       = queue_id;
    req.task_flags     = task_flags;
    req.program_handle = session->prog_surface_handle;
    req.program_offset = 0u;
    req.program_size   = lowered.program_size;
    req.weights_handle = lowered.weights_handle;
    req.td_count       = lowered.td_count;
    req.binding_count  = lowered.binding_count;
    memcpy(req.bindings, lowered.bindings, sizeof(req.bindings));

    ane_ep_free_lowered_program(&lowered);

    st = ane_ep_do_ioctl(session, IOCTL_APPLE_ANE_SUBMIT_TASK,
                         &req, sizeof(req), &req, sizeof(req), &returned);
    if (st != APPLE_ANE_OK) {
        return st;
    }
    if (returned < sizeof(req) || req.out_fence_value == 0ULL) {
        return APPLE_ANE_ERR_HW_FAULT;
    }

    *out_fence_value = req.out_fence_value;
    return APPLE_ANE_OK;
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_wait_fence(
    ane_ep_session_t *session,
    uint64_t fence_value,
    uint32_t timeout_ms,
    bool *out_signaled)
{
    apple_ane_wait_fence_t req;
    size_t returned = 0u;
    apple_ane_status_t st;

    if (out_signaled != NULL) {
        *out_signaled = false;
    }
    if (session == NULL) {
        return APPLE_ANE_ERR_INVALID_ARG;
    }

    memset(&req, 0, sizeof(req));
    ane_ep_init_ioctl_hdr(&req.hdr, sizeof(req));
    req.timeout_ms  = (timeout_ms > APPLE_ANE_MAX_WAIT_TIMEOUT_MS)
                          ? APPLE_ANE_MAX_WAIT_TIMEOUT_MS
                          : timeout_ms;
    req.fence_value = fence_value;

    st = ane_ep_do_ioctl(session, IOCTL_APPLE_ANE_WAIT_FENCE,
                         &req, sizeof(req), &req, sizeof(req), &returned);
    if (out_signaled != NULL && returned >= sizeof(req)) {
        *out_signaled = (req.signaled != 0u);
    }
    return st;
}

/* ==========================================================================
 * ONNX Runtime C ABI (`OrtSessionOptionsAppendExecutionProvider_AppleAne`)
 * ========================================================================== */

static OrtStatus *ane_ep_make_ort_status(apple_ane_status_t code, const char *msg)
{
    OrtStatus *st = (OrtStatus *)calloc(1u, sizeof(*st));
    if (st == NULL) {
        return NULL;
    }
    st->code = code;
    ane_ep_copy_str(st->message, sizeof(st->message),
                    (msg != NULL) ? msg : ane_ep_status_string(code));
    return st;
}

static apple_ane_status_t ane_ep_ort_store_binding(const OrtSessionOptions *options,
                                                   const ane_ep_ort_binding_info_t *info)
{
    int32_t free_idx = -1;
    apple_ane_status_t st = APPLE_ANE_OK;

    ane_ep_ort_lock();
    for (uint32_t i = 0u; i < ANE_EP_MAX_ORT_BINDINGS; ++i) {
        if (g_ort_bindings[i].in_use && g_ort_bindings[i].key == options) {
            g_ort_bindings[i].info = *info;
            ane_ep_ort_unlock();
            return APPLE_ANE_OK;
        }
        if (!g_ort_bindings[i].in_use && free_idx < 0) {
            free_idx = (int32_t)i;
        }
    }
    if (free_idx < 0) {
        st = APPLE_ANE_ERR_NO_MEMORY;
    } else {
        g_ort_bindings[free_idx].in_use = true;
        g_ort_bindings[free_idx].key    = options;
        g_ort_bindings[free_idx].info   = *info;
    }
    ane_ep_ort_unlock();
    return st;
}

ANE_EP_API OrtStatus * ANE_EP_CALL OrtSessionOptionsAppendExecutionProvider_AppleAne_V2(
    OrtSessionOptions *options,
    const ane_ep_ort_options_t *ep_options)
{
    ane_ep_session_t *sess = NULL;
    ane_ep_mcdm_adapter_info_t mcdm;
    ane_ep_ort_binding_info_t binding;
    apple_ane_status_t st;
    uint32_t flags = ANE_EP_ORT_FLAG_USE_FP16 | ANE_EP_ORT_FLAG_USE_INT8;
    uint32_t qid = 0u;
    const char *path = NULL;
    const ane_ep_transport_ops_t *transport = NULL;

    if (options == NULL) {
        return ane_ep_make_ort_status(APPLE_ANE_ERR_INVALID_ARG,
                                      "OrtSessionOptions pointer is NULL");
    }

    if (ep_options != NULL) {
        if (ep_options->struct_size != (uint32_t)sizeof(*ep_options)) {
            return ane_ep_make_ort_status(APPLE_ANE_ERR_INVALID_ARG,
                                          "ane_ep_ort_options_t struct_size mismatch");
        }
        if ((ep_options->ane_flags & ~ANE_EP_ORT_FLAGS_MASK) != 0u) {
            return ane_ep_make_ort_status(APPLE_ANE_ERR_INVALID_ARG,
                                          "Unsupported ane_flags bit in AppleAne EP options");
        }
        if (ep_options->preferred_queue_id >= APPLE_ANE_MAX_QUEUES) {
            return ane_ep_make_ort_status(APPLE_ANE_ERR_OUT_OF_RANGE,
                                          "preferred_queue_id exceeds APPLE_ANE_MAX_QUEUES (8)");
        }
        flags     = ep_options->ane_flags;
        qid       = ep_options->preferred_queue_id;
        path      = ep_options->device_path;
        transport = ep_options->transport;
    }

    st = ane_ep_open_with_transport(path, transport, &sess);
    if (st != APPLE_ANE_OK) {
        if ((flags & ANE_EP_ORT_FLAG_ALLOW_CPU_FALLBACK) != 0u) {
            memset(&binding, 0, sizeof(binding));
            binding.attached            = true;
            binding.hw_ready            = false;
            binding.cpu_fallback_active = true;
            binding.preferred_queue_id  = qid;
            binding.ane_flags           = flags;
            ane_ep_copy_str(binding.fallback_reason, sizeof(binding.fallback_reason),
                            "AppleAne device unavailable; CPU fallback active");
            (void)ane_ep_ort_store_binding(options, &binding);
            return NULL;
        }
        return ane_ep_make_ort_status(st,
                                      "Failed to open \\\\.\\AppleAne ComputeAccelerator device");
    }

    memset(&mcdm, 0, sizeof(mcdm));
    st = ane_ep_get_mcdm_adapter_info(sess, &mcdm);
    if (st != APPLE_ANE_OK) {
        ane_ep_close(sess);
        return ane_ep_make_ort_status(st, "IOCTL_APPLE_ANE_GET_CAPS failed during EP attach");
    }

    memset(&binding, 0, sizeof(binding));
    binding.attached           = true;
    binding.preferred_queue_id = qid;
    binding.ane_flags          = flags;
    binding.caps               = sess->caps;
    ane_ep_copy_str(binding.fallback_reason, sizeof(binding.fallback_reason), mcdm.status_reason);

    if (!mcdm.hw_ready) {
        ane_ep_close(sess);
        if ((flags & ANE_EP_ORT_FLAG_ALLOW_CPU_FALLBACK) != 0u) {
            binding.hw_ready            = false;
            binding.cpu_fallback_active = true;
            st = ane_ep_ort_store_binding(options, &binding);
            if (st != APPLE_ANE_OK) {
                return ane_ep_make_ort_status(st, "AppleAne ORT binding table full");
            }
            return NULL;
        }
        return ane_ep_make_ort_status(
            (mcdm.hw_state == (uint32_t)APPLE_ANE_STATE_FAULTED)
                ? APPLE_ANE_ERR_HW_FAULT
                : APPLE_ANE_ERR_HW_GATED,
            mcdm.status_reason);
    }

    if ((flags & ANE_EP_ORT_FLAG_USE_BF16) != 0u &&
        (mcdm.cap_flags & APPLE_ANE_CAP_BF16) == 0ULL) {
        ane_ep_close(sess);
        return ane_ep_make_ort_status(APPLE_ANE_ERR_UNSUPPORTED,
                                      "BF16 requested on AppleAne hardware without H16 BF16 support");
    }

    binding.hw_ready            = true;
    binding.cpu_fallback_active = false;
    ane_ep_close(sess);

    st = ane_ep_ort_store_binding(options, &binding);
    if (st != APPLE_ANE_OK) {
        return ane_ep_make_ort_status(st, "AppleAne ORT binding table full");
    }
    return NULL;
}

ANE_EP_API OrtStatus * ANE_EP_CALL OrtSessionOptionsAppendExecutionProvider_AppleAne(
    OrtSessionOptions *options,
    uint32_t ane_flags)
{
    ane_ep_ort_options_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.struct_size        = (uint32_t)sizeof(opts);
    opts.device_id          = 0u;
    opts.preferred_queue_id = 0u;
    opts.ane_flags          = ane_flags;
    opts.device_path        = NULL;
    opts.transport          = NULL;
    return OrtSessionOptionsAppendExecutionProvider_AppleAne_V2(options, &opts);
}

ANE_EP_API bool ANE_EP_CALL ane_ep_ort_get_binding(
    const OrtSessionOptions *options,
    ane_ep_ort_binding_info_t *out_info)
{
    bool found = false;
    if (options == NULL || out_info == NULL) {
        return false;
    }
    ane_ep_ort_lock();
    for (uint32_t i = 0u; i < ANE_EP_MAX_ORT_BINDINGS; ++i) {
        if (g_ort_bindings[i].in_use && g_ort_bindings[i].key == options) {
            *out_info = g_ort_bindings[i].info;
            found = true;
            break;
        }
    }
    ane_ep_ort_unlock();
    return found;
}

ANE_EP_API void ANE_EP_CALL ane_ep_ort_detach(const OrtSessionOptions *options)
{
    if (options == NULL) {
        return;
    }
    ane_ep_ort_lock();
    for (uint32_t i = 0u; i < ANE_EP_MAX_ORT_BINDINGS; ++i) {
        if (g_ort_bindings[i].in_use && g_ort_bindings[i].key == options) {
            memset(&g_ort_bindings[i], 0, sizeof(g_ort_bindings[i]));
            break;
        }
    }
    ane_ep_ort_unlock();
}

ANE_EP_API void ANE_EP_CALL ane_ep_ort_release_status(OrtStatus *status)
{
    free(status);
}

ANE_EP_API const char * ANE_EP_CALL ane_ep_ort_status_message(const OrtStatus *status)
{
    if (status == NULL) {
        return "OK";
    }
    return status->message;
}

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_ort_status_code(const OrtStatus *status)
{
    if (status == NULL) {
        return APPLE_ANE_OK;
    }
    return status->code;
}
