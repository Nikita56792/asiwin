/*
 * Minimal freestanding Windows 11 ARM64 Kernel Driver (.sys) PE/COFF cross-compile probe.
 *
 * Verifies Tier 1 macOS LLVM toolchain (`clang --target=aarch64-pc-windows-msvc` + `lld-link`)
 * without requiring WDK headers on macOS.
 *
 * ABI matches Windows ARM64 (AAPCS64, 64-bit pointers, 32-bit long NTSTATUS).
 */
#include <stdint.h>

typedef int32_t NTSTATUS;
typedef uint16_t USHORT;
typedef uint32_t ULONG;
typedef void *PVOID;

#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000DL)

typedef struct _UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    uint16_t *Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

struct _DRIVER_OBJECT;
typedef void (*PDRIVER_UNLOAD)(struct _DRIVER_OBJECT *DriverObject);

/*
 * Minimal prefix of ntddk.h DRIVER_OBJECT layout on 64-bit Windows (ARM64/x64):
 *   0x00: CSHORT Type; CSHORT Size; (4B) + 4B pad
 *   0x08: PDEVICE_OBJECT DeviceObject
 *   0x10: ULONG Flags + 4B pad
 *   0x18: PVOID DriverStart
 *   0x20: ULONG DriverSize + 4B pad
 *   0x28: PVOID DriverSection
 *   0x30: PDRIVER_EXTENSION DriverExtension
 *   0x38: UNICODE_STRING DriverName (16B)
 *   0x48: PUNICODE_STRING HardwareDatabase
 *   0x50: PFAST_IO_DISPATCH FastIoDispatch
 *   0x58: PDRIVER_INITIALIZE DriverInit
 *   0x60: PDRIVER_STARTIO DriverStartIo
 *   0x68: PDRIVER_UNLOAD DriverUnload
 */
typedef struct _DRIVER_OBJECT {
    uint8_t ReservedPrefix[0x68];
    PDRIVER_UNLOAD DriverUnload;
} DRIVER_OBJECT, *PDRIVER_OBJECT;

static const char g_probe_banner[] = "ASI_W11_ARM64_WDK_PROBE_v1";
static volatile uint64_t g_unload_count = 0;

static void DriverUnload(PDRIVER_OBJECT DriverObject) {
    (void)DriverObject;
    g_unload_count += 1;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    (void)RegistryPath;
    if (DriverObject == (PDRIVER_OBJECT)0) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Reference read-only banner so .rdata survives /OPT:REF for header verification */
    if (g_probe_banner[0] != 'A') {
        return STATUS_INVALID_PARAMETER;
    }
    DriverObject->DriverUnload = DriverUnload;
    return STATUS_SUCCESS;
}
