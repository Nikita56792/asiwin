/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Minimal freestanding Windows 11 ARM64 Kernel DriverEntry shim for Tier A
 * macOS PE32+ ARM64 cross-compilation (`clang --target=aarch64-pc-windows-msvc`
 * + `lld-link /MACHINE:ARM64 /SUBSYSTEM:NATIVE /DRIVER /NODEFAULTLIB`).
 *
 * Provides:
 *   - Windows ARM64 AAPCS64 DriverEntry / DriverUnload entrypoints
 *   - Driver identity banner in .rdata
 *   - Freestanding memcpy/memset/memmove/memcmp (compiled with -fno-builtin)
 *   - MSVC _fltused symbol for any driver core using FP/NEON registers
 *
 * NOTE: This shim links portable C11 driver core translation units into a
 * verified PE32+ ARM64 IMAGE_SUBSYSTEM_NATIVE `.sys` core module on macOS.
 * Full WDM/KMDF/StorPort/KMDOD/NetAdapterCx WDK imports are linked by Tier B
 * (`build_wdk_parallels.py` + `AsiWinDrivers.sln`) under WDK 10.0.28000.
 */

#include <stddef.h>
#include <stdint.h>

#ifndef ASI_DRIVER_NAME
#define ASI_DRIVER_NAME "AsiWinCore"
#endif

typedef int32_t  NTSTATUS;
typedef uint16_t USHORT;
typedef uint32_t ULONG;
typedef void    *PVOID;

#define STATUS_SUCCESS           ((NTSTATUS)0x00000000L)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000DL)

typedef struct _UNICODE_STRING {
    USHORT    Length;
    USHORT    MaximumLength;
    uint16_t *Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

struct _DRIVER_OBJECT;
typedef void (*PDRIVER_UNLOAD)(struct _DRIVER_OBJECT *DriverObject);

/*
 * Standard 64-bit Windows (ARM64/x64) DRIVER_OBJECT prefix up to DriverUnload
 * at offset 0x68 (matches ntddk.h / WDK 10.0.28000).
 */
typedef struct _DRIVER_OBJECT {
    uint8_t        ReservedPrefix[0x68];
    PDRIVER_UNLOAD DriverUnload;
} DRIVER_OBJECT, *PDRIVER_OBJECT;

/* MSVC ABI marker required whenever any linked .obj references FP state. */
int _fltused = 0;

static const char g_asi_driver_banner[] =
    "ASI_W11_ARM64_CORE_SYS:" ASI_DRIVER_NAME;
static volatile uint64_t g_asi_unload_counter = 0;

/*
 * Freestanding memory intrinsics for -O2 codegen under /NODEFAULTLIB.
 * Must be compiled with -fno-builtin so LLVM never turns loops into self-calls.
 */
void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t       *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) {
        d[i] = s[i];
    }
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    uint8_t       *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d == s || n == 0) {
        return dst;
    }
    if (d < s) {
        for (size_t i = 0; i < n; ++i) {
            d[i] = s[i];
        }
    } else {
        for (size_t i = n; i > 0; --i) {
            d[i - 1] = s[i - 1];
        }
    }
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    uint8_t  v = (uint8_t)c;
    for (size_t i = 0; i < n; ++i) {
        d[i] = v;
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) {
            return (int)pa[i] - (int)pb[i];
        }
    }
    return 0;
}

static void AsiCoreDriverUnload(PDRIVER_OBJECT DriverObject)
{
    (void)DriverObject;
    g_asi_unload_counter += 1;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    (void)RegistryPath;
    if (DriverObject == (PDRIVER_OBJECT)0) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Anchor .rdata banner so it is preserved in PE32+ image */
    if (g_asi_driver_banner[0] != 'A') {
        return STATUS_INVALID_PARAMETER;
    }
    DriverObject->DriverUnload = AsiCoreDriverUnload;
    return STATUS_SUCCESS;
}
