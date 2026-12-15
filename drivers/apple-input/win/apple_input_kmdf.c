/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Multi-Transport Input Driver — Windows 11 ARM64 KMDF + VHF Shell
 *
 * Bridges Windows KMDF hardware resources and Virtual HID Framework (VHF) to
 * the portable freestanding core (Transport A SPI-HID & Transport B DockChannel MTP).
 */

#include "apple_input_kmdf.h"
#include <hidpddi.h>

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, AsiEvtDriverDeviceAdd)
#pragma alloc_text(PAGE, AsiEvtDevicePrepareHardware)
#pragma alloc_text(PAGE, AsiEvtDeviceReleaseHardware)
#endif

/* ==========================================================================
 * Helpers: MMIO Virtual Address Lookup & Scan Time
 * ========================================================================== */

static PVOID AsiFindMmioVa(PASI_DEVICE_CONTEXT Ctx, uint64_t PhysAddr,
                           uint64_t AccessSize)
{
    for (ULONG i = 0; i < Ctx->MmioCount; ++i) {
        uint64_t base = (uint64_t)Ctx->Mmio[i].PhysBase.QuadPart;
        uint64_t len  = (uint64_t)Ctx->Mmio[i].Length;
        uint64_t end  = base + len;
        if (Ctx->Mmio[i].VirtBase != NULL && end >= base &&
            PhysAddr >= base && (end - PhysAddr) >= AccessSize) {
            return (PUCHAR)Ctx->Mmio[i].VirtBase + (SIZE_T)(PhysAddr - base);
        }
    }
    return NULL;
}

static uint32_t AsiKmMmioRead32(void *Opaque, uint64_t Addr)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)Opaque;
    PVOID va = AsiFindMmioVa(ctx, Addr, sizeof(uint32_t));
    if (!va) {
        return 0u;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)va);
}

static void AsiKmMmioWrite32(void *Opaque, uint64_t Addr, uint32_t Val)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)Opaque;
    PVOID va = AsiFindMmioVa(ctx, Addr, sizeof(uint32_t));
    if (va) {
        WRITE_REGISTER_ULONG((volatile ULONG *)va, Val);
    }
}

static uint64_t AsiKmMmioRead64(void *Opaque, uint64_t Addr)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)Opaque;
    PVOID va = AsiFindMmioVa(ctx, Addr, sizeof(uint64_t));
    if (!va) {
        return 0u;
    }
    return READ_REGISTER_ULONG64((volatile ULONG64 *)va);
}

static void AsiKmMmioWrite64(void *Opaque, uint64_t Addr, uint64_t Val)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)Opaque;
    PVOID va = AsiFindMmioVa(ctx, Addr, sizeof(uint64_t));
    if (va) {
        WRITE_REGISTER_ULONG64((volatile ULONG64 *)va, Val);
    }
}

static uint16_t AsiComputeScanTime100us(PASI_DEVICE_CONTEXT Ctx)
{
    LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
    ULONGLONG ticks;
    ULONGLONG freq;

    if (Ctx->QpcFreq.QuadPart <= 0 || now.QuadPart <= Ctx->StartQpc.QuadPart) {
        return 0u;
    }
    ticks = (ULONGLONG)(now.QuadPart - Ctx->StartQpc.QuadPart);
    freq  = (ULONGLONG)Ctx->QpcFreq.QuadPart;
    return (uint16_t)((ticks / freq) * 10000ULL + ((ticks % freq) * 10000ULL) / freq);
}

static ULONGLONG AsiComputeTimeMs(PASI_DEVICE_CONTEXT Ctx)
{
    LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
    ULONGLONG ticks;
    ULONGLONG freq;

    if (Ctx->QpcFreq.QuadPart <= 0 || now.QuadPart <= Ctx->StartQpc.QuadPart) {
        return 0ULL;
    }
    ticks = (ULONGLONG)(now.QuadPart - Ctx->StartQpc.QuadPart);
    freq  = (ULONGLONG)Ctx->QpcFreq.QuadPart;
    return (ticks / freq) * 1000ULL + ((ticks % freq) * 1000ULL) / freq;
}

static NTSTATUS AsiStatusToNt(asi_status_t St)
{
    switch (St) {
    case ASI_OK:
    case ASI_COMPLETE:
        return STATUS_SUCCESS;
    case ASI_ERR_ARG:
        return STATUS_INVALID_PARAMETER;
    case ASI_ERR_LENGTH:
        return STATUS_INVALID_BUFFER_SIZE;
    case ASI_ERR_PROTO:
    case ASI_ERR_CRC:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    case ASI_ERR_TIMEOUT:
        return STATUS_IO_TIMEOUT;
    default:
        return STATUS_UNSUCCESSFUL;
    }
}

/* ==========================================================================
 * Hardware ID Detection (ACPI\APPL0001 vs ACPI\APPL0004)
 * ========================================================================== */

static asi_transport_kind_t AsiDetectTransportFromHardwareId(WDFDEVICE Device)
{
    WDFMEMORY hwid_mem = NULL;
    NTSTATUS status;
    PWSTR buf;
    SIZE_T buf_bytes = 0;
    asi_transport_kind_t kind = ASI_TRANSPORT_DOCKCHANNEL_MTP;

    status = WdfDeviceAllocAndQueryProperty(
        Device, DevicePropertyHardwareID, NonPagedPoolNx,
        WDF_NO_OBJECT_ATTRIBUTES, &hwid_mem);
    if (!NT_SUCCESS(status) || hwid_mem == NULL) {
        return kind;
    }

    buf = (PWSTR)WdfMemoryGetBuffer(hwid_mem, &buf_bytes);
    if (buf != NULL && buf_bytes >= sizeof(WCHAR) * 9u) {
        SIZE_T total_chars = buf_bytes / sizeof(WCHAR);
        SIZE_T pos = 0u;
        while (pos < total_chars && buf[pos] != L'\0') {
            SIZE_T end = pos;
            while (end < total_chars && buf[end] != L'\0') {
                end++;
            }
            if (end < total_chars) {
                if (wcsstr(buf + pos, L"APPL0001") != NULL) {
                    kind = ASI_TRANSPORT_SPI_HID;
                    break;
                }
                if (wcsstr(buf + pos, L"APPL0004") != NULL) {
                    kind = ASI_TRANSPORT_DOCKCHANNEL_MTP;
                    break;
                }
            }
            pos = end + 1u;
        }
    }

    WdfObjectDelete(hwid_mem);
    return kind;
}

/* ==========================================================================
 * Apple SPI Controller Minimal KMDF Bus Binding (Transport A — ACPI\APPL0001)
 * ========================================================================== */

#define ASI_APPLE_SPI_CTRL          0x0000u
#define ASI_APPLE_SPI_CFG           0x0004u
#define ASI_APPLE_SPI_STATUS        0x0008u
#define ASI_APPLE_SPI_PIN           0x000Cu
#define ASI_APPLE_SPI_TXDATA        0x0010u
#define ASI_APPLE_SPI_RXDATA        0x0020u
#define ASI_APPLE_SPI_FIFOSTAT      0x010Cu
#define ASI_APPLE_SPI_CTRL_RUN      (1u << 0)
#define ASI_APPLE_SPI_CTRL_TX_RST   (1u << 2)
#define ASI_APPLE_SPI_CTRL_RX_RST   (1u << 3)
#define ASI_APPLE_SPI_PIN_CS        (1u << 1)
#define ASI_SPI_XFER_TIMEOUT_MS     10ULL
#define ASI_SPI_MAX_CONSEC_ERRORS   3u

static asi_status_t AsiKmSpiXfer(void *Opaque, const uint8_t *Tx,
                                 uint8_t *Rx, size_t Len)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)Opaque;
    PUCHAR base;
    LARGE_INTEGER start_qpc;
    LONGLONG timeout_ticks = 0LL;

    if (!ctx || ctx->MmioCount < 1u || !ctx->Mmio[0].VirtBase ||
        ctx->Mmio[0].Length < (ASI_APPLE_SPI_FIFOSTAT + sizeof(ULONG))) {
        return ASI_ERR_NO_HW;
    }
    base = (PUCHAR)ctx->Mmio[0].VirtBase;
    start_qpc = KeQueryPerformanceCounter(NULL);
    if (ctx->QpcFreq.QuadPart > 0) {
        timeout_ticks = (ctx->QpcFreq.QuadPart * (LONGLONG)ASI_SPI_XFER_TIMEOUT_MS) / 1000LL;
        if (timeout_ticks < 1LL) {
            timeout_ticks = 1LL;
        }
    }

    /* Assert CS low */
    WRITE_REGISTER_ULONG((volatile ULONG *)(base + ASI_APPLE_SPI_PIN), 0u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(base + ASI_APPLE_SPI_CTRL),
                         ASI_APPLE_SPI_CTRL_TX_RST | ASI_APPLE_SPI_CTRL_RX_RST);

    for (size_t i = 0u; i < Len; ++i) {
        uint8_t out_b = Tx ? Tx[i] : 0u;
        ULONG guard = 0u;

        WRITE_REGISTER_ULONG((volatile ULONG *)(base + ASI_APPLE_SPI_TXDATA), out_b);
        WRITE_REGISTER_ULONG((volatile ULONG *)(base + ASI_APPLE_SPI_CTRL),
                             ASI_APPLE_SPI_CTRL_RUN);

        while (((READ_REGISTER_ULONG((volatile ULONG *)(base + ASI_APPLE_SPI_FIFOSTAT)) >> 8) & 0xFFu) == 0u) {
            if (timeout_ticks > 0LL) {
                LARGE_INTEGER now_qpc = KeQueryPerformanceCounter(NULL);
                if ((now_qpc.QuadPart - start_qpc.QuadPart) >= timeout_ticks) {
                    WRITE_REGISTER_ULONG((volatile ULONG *)(base + ASI_APPLE_SPI_PIN),
                                         ASI_APPLE_SPI_PIN_CS);
                    return ASI_ERR_TIMEOUT;
                }
            }
            if (++guard > 10000u) {
                WRITE_REGISTER_ULONG((volatile ULONG *)(base + ASI_APPLE_SPI_PIN),
                                     ASI_APPLE_SPI_PIN_CS);
                return ASI_ERR_TIMEOUT;
            }
            KeStallExecutionProcessor(1);
        }

        {
            uint8_t in_b = (uint8_t)(READ_REGISTER_ULONG(
                (volatile ULONG *)(base + ASI_APPLE_SPI_RXDATA)) & 0xFFu);
            if (Rx) {
                Rx[i] = in_b;
            }
        }
    }

    /* Deassert CS high */
    WRITE_REGISTER_ULONG((volatile ULONG *)(base + ASI_APPLE_SPI_PIN),
                         ASI_APPLE_SPI_PIN_CS);
    return ASI_OK;
}

static void AsiKmSpiCsReset(void *Opaque)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)Opaque;
    if (ctx && ctx->MmioCount >= 1u && ctx->Mmio[0].VirtBase &&
        ctx->Mmio[0].Length >= (ASI_APPLE_SPI_PIN + sizeof(ULONG))) {
        PUCHAR base = (PUCHAR)ctx->Mmio[0].VirtBase;
        WRITE_REGISTER_ULONG((volatile ULONG *)(base + ASI_APPLE_SPI_PIN),
                             ASI_APPLE_SPI_PIN_CS);
        WRITE_REGISTER_ULONG((volatile ULONG *)(base + ASI_APPLE_SPI_CTRL),
                             ASI_APPLE_SPI_CTRL_TX_RST | ASI_APPLE_SPI_CTRL_RX_RST);
    }
}

/* ==========================================================================
 * EL2 Sensor MMIO Read Helper & Real DockChannel MTP LED TX Helper
 * ========================================================================== */

#define ASI_DC_LED_ACK_TIMEOUT_MS         100ULL
#define ASI_DC_LED_RETRY_BACKOFF_MS       100ULL
#define ASI_DC_LED_RETRY_MAX_BACKOFF_MS   5000ULL
#define ASI_DC_LED_STUB_BACKOFF_MS        5000ULL
#define ASI_DC_ACTUATOR_ACK_TIMEOUT_MS    100ULL

static ULONG AsiDcRead32(PASI_DEVICE_CONTEXT Ctx, ULONG BankIdx, ULONG Offset);
static VOID  AsiDcWrite32(PASI_DEVICE_CONTEXT Ctx, ULONG BankIdx, ULONG Offset, ULONG Val);

static uint32_t AsiDcBank2Read32(void *Opaque, uint64_t Addr)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)Opaque;
    return (uint32_t)AsiDcRead32(ctx, 2u, (ULONG)Addr);
}

static void AsiDcBank2Write32(void *Opaque, uint64_t Addr, uint32_t Val)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)Opaque;
    AsiDcWrite32(ctx, 2u, (ULONG)Addr, (ULONG)Val);
}

static VOID AsiAssignDiagRegUlong(WDFKEY Key, PCWSTR Name, ULONG Value)
{
    UNICODE_STRING u_name;
    RtlInitUnicodeString(&u_name, Name);
    (VOID)WdfRegistryAssignULong(Key, &u_name, Value);
}

static VOID AsiAssignDiagRegStringAscii(WDFKEY Key, PCWSTR Name, const char *Ascii)
{
    UNICODE_STRING u_name;
    UNICODE_STRING u_val;
    WCHAR wbuf[64];
    size_t len = 0u;

    if (!Key || !Name) {
        return;
    }
    RtlZeroMemory(wbuf, sizeof(wbuf));
    if (Ascii != NULL) {
        while (Ascii[len] != '\0' &&
               len < ((sizeof(wbuf) / sizeof(wbuf[0])) - 1u)) {
            UCHAR ch = (UCHAR)Ascii[len];
            wbuf[len] = (ch >= 0x20u && ch <= 0x7Eu) ? (WCHAR)ch : L'?';
            len++;
        }
    }
    wbuf[len] = L'\0';
    RtlInitUnicodeString(&u_name, Name);
    u_val.Buffer        = wbuf;
    u_val.Length        = (USHORT)(len * sizeof(WCHAR));
    u_val.MaximumLength = (USHORT)((len + 1u) * sizeof(WCHAR));
    (VOID)WdfRegistryAssignUnicodeString(Key, &u_name, &u_val);
}

static BOOLEAN AsiQueryRegUlongOptional(WDFKEY Key, PCWSTR Name, PULONG OutVal)
{
    UNICODE_STRING u_name;
    ULONG val = 0u;

    if (!Key || !Name || !OutVal) {
        return FALSE;
    }
    RtlInitUnicodeString(&u_name, Name);
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &u_name, &val))) {
        *OutVal = val;
        return TRUE;
    }
    return FALSE;
}

static VOID AsiPersistServiceParamUlong(WDFDEVICE Device, PCWSTR Name, ULONG Value)
{
    WDFDRIVER driver;
    WDFKEY params_key = NULL;
    NTSTATUS status;

    if (!Device || !Name || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    driver = WdfDeviceGetDriver(Device);
    if (!driver) {
        return;
    }

    status = WdfDriverOpenParametersRegistryKey(driver,
                                                KEY_SET_VALUE,
                                                WDF_NO_OBJECT_ATTRIBUTES,
                                                &params_key);
    if (!NT_SUCCESS(status) || params_key == NULL) {
        PCWSTR svc_path = WdfDriverGetRegistryPath(driver);
        if (svc_path != NULL) {
            UNICODE_STRING u_svc;
            WDFKEY svc_key = NULL;

            RtlInitUnicodeString(&u_svc, svc_path);
            status = WdfRegistryOpenKey(NULL,
                                        &u_svc,
                                        KEY_CREATE_SUB_KEY,
                                        WDF_NO_OBJECT_ATTRIBUTES,
                                        &svc_key);
            if (NT_SUCCESS(status) && svc_key != NULL) {
                DECLARE_CONST_UNICODE_STRING(u_params, L"Parameters");
                status = WdfRegistryCreateKey(svc_key,
                                              &u_params,
                                              KEY_SET_VALUE,
                                              REG_OPTION_NON_VOLATILE,
                                              NULL,
                                              WDF_NO_OBJECT_ATTRIBUTES,
                                              &params_key);
                WdfRegistryClose(svc_key);
            }
        }
    }

    if (NT_SUCCESS(status) && params_key != NULL) {
        AsiAssignDiagRegUlong(params_key, Name, Value);
        WdfRegistryClose(params_key);
    }
}

/*
 * Load optional Block 2 UX REG_DWORD settings at PrepareHardware (PASSIVE_LEVEL):
 *   - FnMode            (default 1 = Mac media-first; 0 = standard F1-F12)
 *   - GlobeLayoutSwitch (default 1 = standalone Globe/Fn tap -> Win+Space)
 * Checks both device hardware Parameters (PLUGPLAY_REGKEY_DEVICE) and service
 * Parameters (HKLM\SYSTEM\CurrentControlSet\Services\AppleInput\Parameters),
 * with service Parameters taking priority so `AsiWinAgent --fn-mode` and
 * live Fn+Esc persistence override device defaults cleanly.
 */
static VOID AsiLoadKbdRegistryConfig(WDFDEVICE Device, PASI_DEVICE_CONTEXT Ctx)
{
    ULONG fn_mode        = ASI_FN_MODE_DEFAULT;
    ULONG globe_switch   = ASI_GLOBE_LAYOUT_SWITCH_DEFAULT;
    ULONG allow_d9       = 0u;
    ULONG disable_led_tx = 0u;
    ULONG val            = 0u;
    WDFKEY dev_key       = NULL;
    WDFKEY svc_key       = NULL;
    NTSTATUS status;

    if (!Device || !Ctx || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    status = WdfDeviceOpenRegistryKey(Device,
                                      PLUGPLAY_REGKEY_DEVICE,
                                      KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES,
                                      &dev_key);
    if (NT_SUCCESS(status) && dev_key != NULL) {
        if (AsiQueryRegUlongOptional(dev_key, L"FnMode", &val)) {
            fn_mode = (val != 0u) ? ASI_FN_MODE_MAC_MEDIA : ASI_FN_MODE_STANDARD;
        }
        if (AsiQueryRegUlongOptional(dev_key, L"GlobeLayoutSwitch", &val)) {
            globe_switch = (val != 0u) ? 1u : 0u;
        }
        if (AsiQueryRegUlongOptional(dev_key, L"AllowD9Query", &val)) {
            allow_d9 = (val != 0u) ? 1u : 0u;
        }
        if (AsiQueryRegUlongOptional(dev_key, L"DisableLedTx", &val)) {
            disable_led_tx = (val != 0u) ? 1u : 0u;
        }
        WdfRegistryClose(dev_key);
    }

    status = WdfDriverOpenParametersRegistryKey(WdfDeviceGetDriver(Device),
                                                KEY_READ,
                                                WDF_NO_OBJECT_ATTRIBUTES,
                                                &svc_key);
    if (NT_SUCCESS(status) && svc_key != NULL) {
        if (AsiQueryRegUlongOptional(svc_key, L"FnMode", &val)) {
            fn_mode = (val != 0u) ? ASI_FN_MODE_MAC_MEDIA : ASI_FN_MODE_STANDARD;
        }
        if (AsiQueryRegUlongOptional(svc_key, L"GlobeLayoutSwitch", &val)) {
            globe_switch = (val != 0u) ? 1u : 0u;
        }
        if (AsiQueryRegUlongOptional(svc_key, L"AllowD9Query", &val)) {
            allow_d9 = (val != 0u) ? 1u : 0u;
        }
        if (AsiQueryRegUlongOptional(svc_key, L"DisableLedTx", &val)) {
            disable_led_tx = (val != 0u) ? 1u : 0u;
        }
        WdfRegistryClose(svc_key);
    }

    asi_kbd_set_fn_mode(&Ctx->KbdState, fn_mode);
    asi_kbd_set_globe_layout_switch(&Ctx->KbdState, globe_switch != 0u);
    Ctx->InputFnMode            = fn_mode;
    Ctx->InputGlobeLayoutSwitch = globe_switch;
    Ctx->AllowD9Query           = (allow_d9 != 0u) ? TRUE : FALSE;
    Ctx->DisableLedTx           = (disable_led_tx != 0u) ? TRUE : FALSE;
    Ctx->InputFnToggleCount     = 0u;
    Ctx->InputGlobeTapCount     = 0u;
    Ctx->PendingPersistFnMode   = FALSE;

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleInput: FnMode=%lu (%s) GlobeLayoutSwitch=%lu AllowD9=%lu DisableLedTx=%lu\n",
               fn_mode,
               (fn_mode != 0u) ? "mac-media" : "standard",
               globe_switch,
               allow_d9,
               disable_led_tx);
}

static BOOLEAN AsiQueryRegStringAsciiOptional(
    WDFKEY  Key,
    PCWSTR  Name,
    char   *OutAscii,
    size_t  OutCap)
{
    UNICODE_STRING u_name;
    UNICODE_STRING u_val;
    WCHAR wbuf[64];
    char tmp[64];
    USHORT byte_len = 0u;
    size_t wchars;
    size_t i;

    if (!Key || !Name || !OutAscii || OutCap < 2u) {
        return FALSE;
    }

    RtlZeroMemory(wbuf, sizeof(wbuf));
    RtlZeroMemory(tmp, sizeof(tmp));
    RtlInitUnicodeString(&u_name, Name);
    u_val.Buffer        = wbuf;
    u_val.Length        = 0u;
    u_val.MaximumLength = (USHORT)(sizeof(wbuf) - sizeof(WCHAR));

    if (!NT_SUCCESS(WdfRegistryQueryUnicodeString(Key, &u_name, &byte_len, &u_val))) {
        return FALSE;
    }

    wchars = (size_t)(u_val.Length / sizeof(WCHAR));
    if (wchars >= (sizeof(wbuf) / sizeof(WCHAR))) {
        wchars = (sizeof(wbuf) / sizeof(WCHAR)) - 1u;
    }
    if (wchars >= sizeof(tmp)) {
        wchars = sizeof(tmp) - 1u;
    }
    if (wchars >= OutCap) {
        wchars = OutCap - 1u;
    }
    for (i = 0u; i < wchars; ++i) {
        WCHAR ch = wbuf[i];
        tmp[i] = (ch >= 0x20 && ch <= 0x7E) ? (char)ch : '\0';
        if (tmp[i] == '\0') {
            break;
        }
    }
    tmp[i] = '\0';
    if (tmp[0] == '\0') {
        return FALSE;
    }
    RtlCopyMemory(OutAscii, tmp, i + 1u);
    return TRUE;
}

static const asi_input_board_profile_t *AsiResolveBoardProfile(
    WDFDEVICE            Device,
    PASI_DEVICE_CONTEXT  Ctx,
    uint64_t            *OutAscMboxOffset)
{
    char sys_sku[64];
    char sys_sku_num[64];
    char sys_ver[64];
    char sys_prod[64];
    char board_override[64];
    char soc_name[64];
    ULONG reg_mbox_off = 0u;
    uint64_t asc_mbox_override = 0ULL;
    uint32_t midr_part = 0u;
    uint32_t cpu_count = 0u;
    uint64_t mmio0_base = 0ULL;
    WDFKEY bios_key = NULL;
    WDFKEY dev_key  = NULL;
    WDFKEY svc_key  = NULL;
    NTSTATUS status;
    const asi_input_board_profile_t *prof;

    sys_sku[0]        = '\0';
    sys_sku_num[0]    = '\0';
    sys_ver[0]        = '\0';
    sys_prod[0]       = '\0';
    board_override[0] = '\0';
    soc_name[0]       = '\0';

    if (Ctx != NULL && Ctx->MmioCount >= 1u) {
        mmio0_base = (uint64_t)Ctx->Mmio[0].PhysBase.QuadPart;
    }

    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        DECLARE_CONST_UNICODE_STRING(
            u_bios_path,
            L"\\Registry\\Machine\\HARDWARE\\DESCRIPTION\\System\\BIOS");

        status = WdfRegistryOpenKey(NULL,
                                    &u_bios_path,
                                    KEY_READ,
                                    WDF_NO_OBJECT_ATTRIBUTES,
                                    &bios_key);
        if (NT_SUCCESS(status) && bios_key != NULL) {
            /* Windows stores SMBIOS Type 1 SKU in SystemSKU and model in SystemVersion
             * on UEFI builds; query both primary and fallback names without clobbering. */
            (VOID)AsiQueryRegStringAsciiOptional(bios_key, L"SystemSKU",
                                                 sys_sku, sizeof(sys_sku));
            (VOID)AsiQueryRegStringAsciiOptional(bios_key, L"SystemSkuNumber",
                                                 sys_sku_num, sizeof(sys_sku_num));
            (VOID)AsiQueryRegStringAsciiOptional(bios_key, L"SystemVersion",
                                                 sys_ver, sizeof(sys_ver));
            (VOID)AsiQueryRegStringAsciiOptional(bios_key, L"SystemProductName",
                                                 sys_prod, sizeof(sys_prod));
            (VOID)AsiQueryRegStringAsciiOptional(bios_key, L"BaseBoardProduct",
                                                 soc_name, sizeof(soc_name));
            WdfRegistryClose(bios_key);
        }

        if (Device != NULL) {
            status = WdfDeviceOpenRegistryKey(Device,
                                              PLUGPLAY_REGKEY_DEVICE,
                                              KEY_READ,
                                              WDF_NO_OBJECT_ATTRIBUTES,
                                              &dev_key);
            if (NT_SUCCESS(status) && dev_key != NULL) {
                (VOID)AsiQueryRegStringAsciiOptional(dev_key, L"BoardId",
                                                     board_override, sizeof(board_override));
                (VOID)AsiQueryRegStringAsciiOptional(dev_key, L"SocId",
                                                     soc_name, sizeof(soc_name));
                if (AsiQueryRegUlongOptional(dev_key, L"AscMboxOffset", &reg_mbox_off) &&
                    reg_mbox_off != 0u) {
                    asc_mbox_override = (uint64_t)reg_mbox_off;
                }
                WdfRegistryClose(dev_key);
            }

            status = WdfDriverOpenParametersRegistryKey(WdfDeviceGetDriver(Device),
                                                        KEY_READ,
                                                        WDF_NO_OBJECT_ATTRIBUTES,
                                                        &svc_key);
            if (NT_SUCCESS(status) && svc_key != NULL) {
                (VOID)AsiQueryRegStringAsciiOptional(svc_key, L"BoardId",
                                                     board_override, sizeof(board_override));
                (VOID)AsiQueryRegStringAsciiOptional(svc_key, L"SocId",
                                                     soc_name, sizeof(soc_name));
                if (AsiQueryRegUlongOptional(svc_key, L"AscMboxOffset", &reg_mbox_off) &&
                    reg_mbox_off != 0u) {
                    asc_mbox_override = (uint64_t)reg_mbox_off;
                }
                WdfRegistryClose(svc_key);
            }
        }
    }

#if defined(_M_ARM64) && defined(ARM64_SYSREG)
    {
        uint64_t midr = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 0, 0));
        midr_part = (uint32_t)((midr >> 4) & 0xFFFu);
    }
#endif
    cpu_count = (uint32_t)KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);

    prof = asi_input_resolve_board_profile_smbios(
        sys_sku, sys_sku_num, sys_ver, sys_prod,
        board_override, soc_name, midr_part, cpu_count, mmio0_base);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleInput: board=%s (sku='%s'/'%s' ver='%s' prod='%s' ovr='%s' soc='%s')\n",
               (prof && prof->board_id) ? prof->board_id : "unknown",
               sys_sku, sys_sku_num, sys_ver, sys_prod, board_override, soc_name);
    if (OutAscMboxOffset != NULL) {
        if (asc_mbox_override != 0ULL) {
            *OutAscMboxOffset = asc_mbox_override;
        } else if (prof != NULL && prof->asc_mbox_offset != 0ULL) {
            *OutAscMboxOffset = prof->asc_mbox_offset;
        } else {
            *OutAscMboxOffset = ASI_ASC_MBOX_OFFSET_DEFAULT;
        }
    }
    return prof;
}

VOID AsiEvtDiagRegWorkItem(WDFWORKITEM WorkItem)
{
    PASI_DEVICE_CONTEXT ctx = AsiGetDeviceContext((WDFDEVICE)WdfWorkItemGetParentObject(WorkItem));
    WDFKEY hkey = NULL;
    NTSTATUS status;
    KIRQL old_irql;
    ULONG writes;
    ULONG state;
    ULONG errors;
    ULONG acks;
    ULONG last_retcode;
    ULONG led_mask;
    ULONG kbd_writes;
    ULONG fn_mode;
    ULONG globe_switch;
    ULONG fn_toggles;
    ULONG globe_taps;
    BOOLEAN persist_fn;
    char tp_board_id[32];
    BOOLEAN tp_dims_from_d9;
    BOOLEAN tp_d9_deferred_sent;
    ULONG tp_width_hmm;
    ULONG tp_height_hmm;
    int32_t tp_min_x;
    int32_t tp_max_x;
    int32_t tp_min_y;
    int32_t tp_max_y;
    BOOLEAN tp_obs_valid;
    int32_t tp_obs_min_x;
    int32_t tp_obs_max_x;
    int32_t tp_obs_min_y;
    int32_t tp_obs_max_y;

    if (!ctx || !ctx->Device || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    KeAcquireSpinLock(&ctx->KbdLedLock, &old_irql);
    writes       = ctx->InputCapsLedWrites;
    state        = ctx->InputCapsLedState;
    errors       = ctx->InputCapsLedErrors;
    acks         = ctx->DcLedAckCount;
    last_retcode = ctx->DcLedLastRetcode;
    led_mask     = (ULONG)ctx->KbdState.led_state;
    fn_mode      = ctx->InputFnMode;
    globe_switch = ctx->InputGlobeLayoutSwitch;
    fn_toggles   = ctx->InputFnToggleCount;
    globe_taps   = ctx->InputGlobeTapCount;
    persist_fn   = ctx->PendingPersistFnMode;
    ctx->PendingPersistFnMode = FALSE;
    KeReleaseSpinLock(&ctx->KbdLedLock, old_irql);

    KeAcquireSpinLock(&ctx->DcLock, &old_irql);
    RtlCopyMemory(tp_board_id, ctx->TrackpadBoardId, sizeof(tp_board_id));
    tp_board_id[sizeof(tp_board_id) - 1u] = '\0';
    tp_dims_from_d9     = ctx->TrackpadDimsFromD9;
    tp_d9_deferred_sent = ctx->D9DeferredSent;
    tp_width_hmm        = (ULONG)ctx->TrackpadDims.width_hundredths_mm;
    tp_height_hmm       = (ULONG)ctx->TrackpadDims.height_hundredths_mm;
    tp_min_x            = ctx->TrackpadAxes.x.logical_min;
    tp_max_x            = ctx->TrackpadAxes.x.logical_max;
    tp_min_y            = ctx->TrackpadAxes.y.logical_min;
    tp_max_y            = ctx->TrackpadAxes.y.logical_max;
    tp_obs_valid        = ctx->TpObsValid;
    tp_obs_min_x        = ctx->TpObsMinX;
    tp_obs_max_x        = ctx->TpObsMaxX;
    tp_obs_min_y        = ctx->TpObsMinY;
    tp_obs_max_y        = ctx->TpObsMaxY;
    KeReleaseSpinLock(&ctx->DcLock, old_irql);

    kbd_writes = (ULONG)InterlockedCompareExchange(
        (volatile LONG *)&ctx->KbdWriteReportCount, 0, 0);

    if (persist_fn) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                   "AppleInput: Fn+Esc Fn-Lock toggled -> FnMode=%lu (%s) toggles=%lu\n",
                   fn_mode,
                   (fn_mode != 0u) ? "mac-media" : "standard",
                   fn_toggles);
        AsiPersistServiceParamUlong(ctx->Device, L"FnMode", fn_mode);
    }

    status = WdfDeviceOpenRegistryKey(ctx->Device,
                                      PLUGPLAY_REGKEY_DEVICE,
                                      KEY_SET_VALUE,
                                      WDF_NO_OBJECT_ATTRIBUTES,
                                      &hkey);
    if (!NT_SUCCESS(status) || hkey == NULL) {
        return;
    }

    AsiAssignDiagRegUlong(hkey, L"InputCapsLedWrites",      writes);
    AsiAssignDiagRegUlong(hkey, L"InputCapsLedState",       state);
    AsiAssignDiagRegUlong(hkey, L"InputCapsLedErrors",      errors);
    AsiAssignDiagRegUlong(hkey, L"InputCapsLedAcks",        acks);
    AsiAssignDiagRegUlong(hkey, L"InputCapsLedLastRetcode", last_retcode);
    AsiAssignDiagRegUlong(hkey, L"InputKbdLedMask",         led_mask);
    AsiAssignDiagRegUlong(hkey, L"InputKbdWriteReports",    kbd_writes);
    AsiAssignDiagRegUlong(hkey, L"InputFnMode",             fn_mode);
    AsiAssignDiagRegUlong(hkey, L"InputGlobeLayoutSwitch",  globe_switch);
    AsiAssignDiagRegUlong(hkey, L"InputFnToggleCount",      fn_toggles);
    AsiAssignDiagRegUlong(hkey, L"InputGlobeTapCount",      globe_taps);
    AsiAssignDiagRegStringAscii(hkey, L"TrackpadBoardId",   tp_board_id);
    AsiAssignDiagRegUlong(hkey, L"TrackpadDimsFromD9",      tp_dims_from_d9 ? 1u : 0u);
    AsiAssignDiagRegUlong(hkey, L"TrackpadD9DeferredSent",  tp_d9_deferred_sent ? 1u : 0u);
    AsiAssignDiagRegUlong(hkey, L"TpWidthHmm",              tp_width_hmm);
    AsiAssignDiagRegUlong(hkey, L"TpHeightHmm",             tp_height_hmm);
    AsiAssignDiagRegUlong(hkey, L"TpMinX",                  (ULONG)tp_min_x);
    AsiAssignDiagRegUlong(hkey, L"TpMaxX",                  (ULONG)tp_max_x);
    AsiAssignDiagRegUlong(hkey, L"TpMinY",                  (ULONG)tp_min_y);
    AsiAssignDiagRegUlong(hkey, L"TpMaxY",                  (ULONG)tp_max_y);
    AsiAssignDiagRegUlong(hkey, L"TpObsMinX",               tp_obs_valid ? (ULONG)tp_obs_min_x : 0u);
    AsiAssignDiagRegUlong(hkey, L"TpObsMaxX",               tp_obs_valid ? (ULONG)tp_obs_max_x : 0u);
    AsiAssignDiagRegUlong(hkey, L"TpObsMinY",               tp_obs_valid ? (ULONG)tp_obs_min_y : 0u);
    AsiAssignDiagRegUlong(hkey, L"TpObsMaxY",               tp_obs_valid ? (ULONG)tp_obs_max_y : 0u);
    WdfRegistryClose(hkey);
}

static VOID AsiScheduleDiagRegPublish(PASI_DEVICE_CONTEXT Ctx)
{
    if (Ctx && Ctx->DiagRegWorkItem) {
        WdfWorkItemEnqueue(Ctx->DiagRegWorkItem);
    }
}

static uint32_t AsiReadEl2SensorReg(PASI_DEVICE_CONTEXT Ctx, ULONG Offset)
{
    if (!Ctx || !Ctx->SensorMmioValid || !Ctx->SensorMmioVa ||
        Offset > (APPLE_EL2_SENSOR_MMIO_SIZE - sizeof(ULONG))) {
        return ASI_SENSOR_VALUE_INVALID;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Ctx->SensorMmioVa + Offset));
}

/* Non-paged helper so PAGE-annotated AsiEvtDeviceReleaseHardware never raises IRQL */
static PVOID AsiDetachSensorMmioVa(PASI_DEVICE_CONTEXT Ctx)
{
    KIRQL old_irql;
    PVOID sensor_va;

    KeAcquireSpinLock(&Ctx->SensorLock, &old_irql);
    sensor_va            = Ctx->SensorMmioVa;
    Ctx->SensorMmioVa    = NULL;
    Ctx->SensorMmioValid = FALSE;
    Ctx->ActiveSensorMask = ASI_SENSOR_MASK_NONE;
    KeReleaseSpinLock(&Ctx->SensorLock, old_irql);
    return sensor_va;
}

/*
 * Step EL2 Keyboard Backlight MMIO register (0xF4008000+0x04, BLKB, 0..255 PWM)
 * by +/-10% in [0..100%] when Fn+F5 (dim) or Fn+F6 (bright) is pressed.
 * Safe at <= DISPATCH_LEVEL; serialized with AsiDetachSensorMmioVa via SensorLock.
 */
static VOID AsiStepKbdBacklight(PASI_DEVICE_CONTEXT Ctx, int8_t StepDir)
{
    KIRQL old_irql;
    uint32_t cur_raw;
    uint32_t next_raw;

    if (!Ctx || StepDir == ASI_KBD_BL_STEP_NONE) {
        return;
    }

    KeAcquireSpinLock(&Ctx->SensorLock, &old_irql);
    if (Ctx->SensorMmioValid && Ctx->SensorMmioVa != NULL) {
        volatile ULONG *reg = (volatile ULONG *)((PUCHAR)Ctx->SensorMmioVa +
                                                 APPLE_EL2_SENSOR_OFF_KBD_BL);
        cur_raw = READ_REGISTER_ULONG(reg);
        if (cur_raw != ASI_SENSOR_VALUE_INVALID) {
            next_raw = asi_kbd_backlight_step_level255(cur_raw, StepDir);
            if (next_raw != cur_raw) {
                WRITE_REGISTER_ULONG(reg, next_raw);
            }
        }
    }
    KeReleaseSpinLock(&Ctx->SensorLock, old_irql);
}

/* Drain accumulated keyboard backlight steps OUTSIDE DcLock so EL2 MMIO traps
 * never stall DockChannel DPC or input polling. */
static VOID AsiFlushPendingKbdBacklight(PASI_DEVICE_CONTEXT Ctx, LONG Delta)
{
    while (Delta > 0) {
        AsiStepKbdBacklight(Ctx, ASI_KBD_BL_STEP_UP);
        Delta--;
    }
    while (Delta < 0) {
        AsiStepKbdBacklight(Ctx, ASI_KBD_BL_STEP_DOWN);
        Delta++;
    }
}

/*
 * Safe best-effort Caps Lock / Keyboard LED TX over real Apple DockChannel MTP
 * (ACPI\APPL0004). Caller holds KbdLedLock at <= DISPATCH_LEVEL. Never blocks,
 * spins, or faults even if FIFO is full or device is in D3/S0ix.
 *
 * Wire format (verified against Asahi Linux dockchannel-hid.c dchid_set_report):
 *   24-byte CMD packet on channel 0x11, iface 2 (keyboard), monotonic tx_seq,
 *   sub_flags=0x40 ((HID_OUTPUT_REPORT=1 << 6) | REQ_SET_REPORT=0), sub_len=2,
 *   payload={0x01, caps_on ? 0x02 : 0x00, 0, 0}, trailing ones'-complement LE32 sum.
 */
static BOOLEAN asi_dock_mtp_send_led(PASI_DEVICE_CONTEXT Ctx,
                                     uint8_t LedMask,
                                     ULONGLONG NowMs,
                                     PBOOLEAN OutDiagChanged)
{
    uint8_t pkt[ASI_REAL_DCHID_LED_PKT_SIZE];
    asi_mmio_ops_t mmio;
    uint8_t iface_id;
    uint8_t seq;
    uint8_t wire_mask;
    ULONG tx_free;
    ULONG rx_cnt;
    asi_status_t st;

    if (OutDiagChanged) {
        *OutDiagChanged = FALSE;
    }

    if (!Ctx || !Ctx->LedTxEnabled ||
        Ctx->TransportKind != ASI_TRANSPORT_DOCKCHANNEL_MTP ||
        Ctx->MmioCount < 3u || !Ctx->Mmio[2].VirtBase ||
        Ctx->Mmio[2].Length < (ASI_REAL_DC_DATA_TX_FREE + sizeof(ULONG))) {
        return FALSE;
    }

    tx_free = AsiDcRead32(Ctx, 2u, ASI_REAL_DC_DATA_TX_FREE);
    rx_cnt  = (Ctx->Mmio[2].Length >= (ASI_REAL_DC_DATA_RX_COUNT + sizeof(ULONG)))
                  ? AsiDcRead32(Ctx, 2u, ASI_REAL_DC_DATA_RX_COUNT)
                  : 0u;
    if (asi_real_dc_is_unready_stub((uint32_t)tx_free, (uint32_t)rx_cnt,
                                    (uint32_t)Ctx->DcPacketsRx,
                                    (uint32_t)Ctx->DcLedTxCount)) {
        /* MTP=0 zero-stub / unready DockChannel: suppress InputCapsLedErrors and
         * DiagRegWorkItem registry-write churn, re-probing slowly at 0.2 Hz. */
        Ctx->DcLedStubActive   = TRUE;
        Ctx->DcLedRetryAfterMs = NowMs + ASI_DC_LED_STUB_BACKOFF_MS;
        return FALSE;
    }
    Ctx->DcLedStubActive = FALSE;

    iface_id  = (uint8_t)((Ctx->DcKbdIface < ASI_REAL_DCHID_MAX_IFACES)
                              ? Ctx->DcKbdIface
                              : ASI_REAL_DCHID_IF_KBD);
    seq       = Ctx->DcKbdTxSeq;
    wire_mask = (uint8_t)(LedMask & ASI_HID_LED_CAPS_LOCK);

    if (asi_dchid_build_real_led_packet_ex(iface_id, seq, wire_mask, pkt) != ASI_OK) {
        Ctx->InputCapsLedErrors++;
        Ctx->DcLedConsecErrors++;
        Ctx->DcLedRetryAfterMs = NowMs + asi_real_dc_led_retry_backoff_ms(
            (uint32_t)Ctx->DcLedConsecErrors,
            ASI_DC_LED_RETRY_BACKOFF_MS,
            ASI_DC_LED_RETRY_MAX_BACKOFF_MS);
        if (OutDiagChanged && Ctx->DcLedConsecErrors == 1u) {
            *OutDiagChanged = TRUE;
        }
        return FALSE;
    }

    mmio.read32  = AsiDcBank2Read32;
    mmio.write32 = AsiDcBank2Write32;
    mmio.read64  = NULL;
    mmio.write64 = NULL;
    mmio.ctx     = Ctx;

    {
        KIRQL tx_irql;
        KeAcquireSpinLock(&Ctx->DcTxLock, &tx_irql);
        st = asi_real_dc_tx_write_packet(&mmio, 0u, pkt, sizeof(pkt));
        KeReleaseSpinLock(&Ctx->DcTxLock, tx_irql);
    }
    if (st != ASI_OK) {
        Ctx->InputCapsLedErrors++;
        Ctx->DcLedConsecErrors++;
        Ctx->DcLedRetryAfterMs = NowMs + asi_real_dc_led_retry_backoff_ms(
            (uint32_t)Ctx->DcLedConsecErrors,
            ASI_DC_LED_RETRY_BACKOFF_MS,
            ASI_DC_LED_RETRY_MAX_BACKOFF_MS);
        if (OutDiagChanged && Ctx->DcLedConsecErrors == 1u) {
            *OutDiagChanged = TRUE;
        }
        return FALSE;
    }

    Ctx->DcKbdTxSeq          = (uint8_t)(seq + 1u);
    Ctx->DcLedAckPending     = TRUE;
    Ctx->DcLedAckSeq         = seq;
    Ctx->DcLedPendingMask    = wire_mask;
    Ctx->DcLedAckDeadlineMs  = NowMs + ASI_DC_LED_ACK_TIMEOUT_MS;
    Ctx->DcLedRetryAfterMs   = 0ULL;
    Ctx->DcLedConsecErrors   = 0u;
    Ctx->DcLedStubActive     = FALSE;
    Ctx->DcLedTxCount++;
    Ctx->InputCapsLedWrites++;
    Ctx->InputCapsLedState   = (wire_mask != 0u) ? 1u : 0u;
    if (OutDiagChanged) {
        *OutDiagChanged = TRUE;
    }
    return TRUE;
}

/*
 * Synchronize hardware Caps Lock LED to Ctx->KbdState.led_state if out of sync.
 * Caller holds KbdLedLock at <= DISPATCH_LEVEL. Returns TRUE only when TX or a
 * first-in-streak error updated diagnostic telemetry requiring registry publish
 * (returns FALSE on zero-stub/unready MTP=0 or rate-limited retry streaks).
 */
static BOOLEAN asi_dock_mtp_try_sync_led_locked(PASI_DEVICE_CONTEXT Ctx,
                                                ULONGLONG NowMs,
                                                BOOLEAN ForceImmediate)
{
    uint8_t desired;
    BOOLEAN diag_changed = FALSE;

    if (!Ctx || !Ctx->LedTxEnabled || Ctx->DisableLedTx ||
        !Ctx->PostWakeRxSeen ||
        Ctx->TransportKind != ASI_TRANSPORT_DOCKCHANNEL_MTP) {
        return FALSE;
    }

    if (Ctx->DcLedAckPending) {
        if (!ForceImmediate && NowMs < Ctx->DcLedAckDeadlineMs) {
            return FALSE;
        }
        Ctx->DcLedAckPending = FALSE;
        if (!ForceImmediate) {
            Ctx->DcLedAckTimeouts++;
            Ctx->DcLedConsecErrors++;
            Ctx->DcLedRetryAfterMs = NowMs + asi_real_dc_led_retry_backoff_ms(
                (uint32_t)Ctx->DcLedConsecErrors,
                ASI_DC_LED_RETRY_BACKOFF_MS,
                ASI_DC_LED_RETRY_MAX_BACKOFF_MS);
            if (Ctx->DcLedAckTimeouts >= 3u) {
                /* Stop retrying the same mask after 3 consecutive unacked TXs so
                 * a silent LED endpoint can never flood the shared DockChannel TX FIFO. */
                Ctx->HwLedState = Ctx->DcLedPendingMask;
                Ctx->HwLedKnown = TRUE;
            }
            return FALSE;
        }
    }

    if (!ForceImmediate && Ctx->DcLedRetryAfterMs != 0ULL &&
        NowMs < Ctx->DcLedRetryAfterMs) {
        return FALSE;
    }

    desired = (uint8_t)(Ctx->KbdState.led_state & ASI_HID_LED_CAPS_LOCK);
    if (Ctx->HwLedKnown && Ctx->HwLedState == desired) {
        return FALSE;
    }

    (VOID)asi_dock_mtp_send_led(Ctx, desired, NowMs, &diag_changed);
    return diag_changed;
}

/*
 * Non-blocking Force Touch / Taptic Engine Actuator TX over DockChannel MTP
 * (ASI_REAL_DCHID_IF_ACTUATOR = 4). Caller holds ActuatorLock at <= DISPATCH_LEVEL.
 */
static BOOLEAN AsiSendActuatorMtpLocked(PASI_DEVICE_CONTEXT Ctx,
                                        const asi_actuator_cmd_t *Cmd)
{
    uint8_t mrep[ASI_ACTUATOR_MTP_OUTPUT_SIZE];
    uint8_t pkt[ASI_REAL_DCHID_ACTUATOR_PKT_SIZE];
    asi_mmio_ops_t mmio;
    uint8_t iface_id;
    uint8_t seq;
    asi_status_t st;

    if (!Ctx || !Cmd || !Ctx->ActuatorState.enabled) {
        return FALSE;
    }

    if (asi_actuator_encode_mtp_report(Cmd, Ctx->ActuatorState.gain_pct, mrep) != ASI_OK) {
        Ctx->ActuatorState.err_count++;
        return FALSE;
    }

    if (Ctx->TransportKind != ASI_TRANSPORT_DOCKCHANNEL_MTP ||
        !Ctx->ActuatorTxEnabled || !Ctx->Mtp75Seen ||
        Ctx->MmioCount < 3u || !Ctx->Mmio[2].VirtBase ||
        Ctx->Mmio[2].Length < (ASI_REAL_DC_DATA_TX_FREE + sizeof(ULONG))) {
        Ctx->ActuatorState.last_waveform      = Cmd->waveform;
        Ctx->ActuatorState.last_intensity_pct = Cmd->intensity_pct;
        return FALSE;
    }

    iface_id = (Ctx->DcActuatorIface < ASI_REAL_DCHID_MAX_IFACES)
                   ? Ctx->DcActuatorIface
                   : ASI_REAL_DCHID_IF_ACTUATOR;
    seq      = Ctx->DcActuatorTxSeq;

    if (asi_dchid_build_real_actuator_packet_ex(iface_id, seq, mrep, pkt) != ASI_OK) {
        Ctx->ActuatorState.err_count++;
        return FALSE;
    }

    mmio.read32  = AsiDcBank2Read32;
    mmio.write32 = AsiDcBank2Write32;
    mmio.read64  = NULL;
    mmio.write64 = NULL;
    mmio.ctx     = Ctx;

    {
        KIRQL tx_irql;
        KeAcquireSpinLock(&Ctx->DcTxLock, &tx_irql);
        st = asi_real_dc_tx_write_packet(&mmio, 0u, pkt, sizeof(pkt));
        KeReleaseSpinLock(&Ctx->DcTxLock, tx_irql);
    }
    if (st != ASI_OK) {
        Ctx->ActuatorState.err_count++;
        return FALSE;
    }

    Ctx->DcActuatorTxSeq                  = (uint8_t)(seq + 1u);
    Ctx->ActuatorState.trigger_count++;
    Ctx->ActuatorState.last_waveform      = Cmd->waveform;
    Ctx->ActuatorState.last_intensity_pct = Cmd->intensity_pct;
    return TRUE;
}

/* ==========================================================================
 * VHF Callbacks: Keyboard LED Output, HID Sensors & Precision Touchpad
 * ========================================================================== */

VOID AsiKbdVhfWriteReport(PVOID VhfClientContext,
                          VHFOPERATIONHANDLE VhfOperationHandle,
                          PVOID VhfOperationContext,
                          PHID_XFER_PACKET HidTransferPacket)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)VhfClientContext;
    uint8_t leds = 0u;
    BOOLEAN publish_diag = FALSE;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    /* Runs at <= DISPATCH_LEVEL and may be called while !LedTxEnabled during S0ix/D3
     * because KeyboardVhf stays alive across power transitions. Never acquire
     * TransportLock or touch powered-down hardware here — update led_state under
     * KbdLedLock and (when LedTxEnabled on APPL0004) perform a non-blocking
     * DockChannel CMD SET_REPORT(Output) TX. */
    if (ctx && HidTransferPacket) {
        (VOID)InterlockedIncrement((volatile LONG *)&ctx->KbdWriteReportCount);
        ctx->LastKbdWriteLen = HidTransferPacket->reportBufferLen;
        if (HidTransferPacket->reportBuffer && HidTransferPacket->reportBufferLen > 0u) {
            asi_kbd_state_t tmp_state;
            asi_status_t parse_st;

            asi_kbd_state_init(&tmp_state);
            parse_st = asi_hid_kbd_parse_leds_with_id(
                &tmp_state,
                HidTransferPacket->reportId,
                HidTransferPacket->reportBuffer,
                HidTransferPacket->reportBufferLen,
                &leds);
            if (parse_st == ASI_OK) {
                KIRQL old_irql;
                ULONGLONG now_ms = AsiComputeTimeMs(ctx);

                KeAcquireSpinLock(&ctx->KbdLedLock, &old_irql);
                {
                    uint8_t prev_leds = ctx->KbdState.led_state;
                    ctx->KbdState.led_state = leds;
                    if (asi_dock_mtp_try_sync_led_locked(ctx, now_ms, FALSE) ||
                        prev_leds != leds) {
                        publish_diag = TRUE;
                    }
                }
                KeReleaseSpinLock(&ctx->KbdLedLock, old_irql);
            } else if (parse_st == ASI_ERR_LENGTH) {
                KIRQL old_irql;
                KeAcquireSpinLock(&ctx->KbdLedLock, &old_irql);
                ctx->InputCapsLedErrors++;
                KeReleaseSpinLock(&ctx->KbdLedLock, old_irql);
                publish_diag = TRUE;
            }
        }
    }

    if (publish_diag) {
        AsiScheduleDiagRegPublish(ctx);
    }

    /* Always complete LED output reports with STATUS_SUCCESS so kbdhid.sys never
     * aborts open/indicator initialization or stalls S0ix power transitions. */
    (VOID)VhfAsyncOperationComplete(VhfOperationHandle, STATUS_SUCCESS);
}

VOID AsiSensorVhfGetFeature(PVOID VhfClientContext,
                            VHFOPERATIONHANDLE VhfOperationHandle,
                            PVOID VhfOperationContext,
                            PHID_XFER_PACKET HidTransferPacket)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    size_t produced = 0u;
    KIRQL old_irql;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (!ctx || !HidTransferPacket || !HidTransferPacket->reportBuffer) {
        status = STATUS_INVALID_PARAMETER;
        goto Done;
    }

    if (HidTransferPacket->reportId == ASI_SENSOR_ALS_REPORT_ID) {
        KeAcquireSpinLock(&ctx->SensorLock, &old_irql);
        if ((ctx->ActiveSensorMask & ASI_SENSOR_MASK_ALS) != 0u) {
            uint32_t raw_lux = AsiReadEl2SensorReg(ctx, APPLE_EL2_SENSOR_OFF_ALS_LUX);
            ctx->SensorState.als_sensor_state =
                (raw_lux == ASI_SENSOR_VALUE_INVALID)
                    ? ASI_SENSOR_STATE_NOT_AVAILABLE
                    : ASI_SENSOR_STATE_READY;
            status = AsiStatusToNt(asi_sensor_get_feature(
                &ctx->SensorState, ASI_SENSOR_ALS_REPORT_ID,
                HidTransferPacket->reportBuffer, HidTransferPacket->reportBufferLen,
                &produced));
        }
        KeReleaseSpinLock(&ctx->SensorLock, old_irql);
        if (NT_SUCCESS(status)) {
            HidTransferPacket->reportBufferLen = (ULONG)produced;
        }
    } else if (HidTransferPacket->reportId == ASI_SENSOR_HINGE_REPORT_ID) {
        KeAcquireSpinLock(&ctx->SensorLock, &old_irql);
        if ((ctx->ActiveSensorMask & ASI_SENSOR_MASK_HINGE) != 0u) {
            uint32_t raw_ddeg = AsiReadEl2SensorReg(ctx, APPLE_EL2_SENSOR_OFF_HINGE_DDEG);
            ctx->SensorState.hinge_sensor_state =
                (raw_ddeg == ASI_SENSOR_VALUE_INVALID)
                    ? ASI_SENSOR_STATE_NOT_AVAILABLE
                    : ASI_SENSOR_STATE_READY;
            status = AsiStatusToNt(asi_sensor_get_feature(
                &ctx->SensorState, ASI_SENSOR_HINGE_REPORT_ID,
                HidTransferPacket->reportBuffer, HidTransferPacket->reportBufferLen,
                &produced));
        }
        KeReleaseSpinLock(&ctx->SensorLock, old_irql);
        if (NT_SUCCESS(status)) {
            HidTransferPacket->reportBufferLen = (ULONG)produced;
        }
    } else if (HidTransferPacket->reportId == ASI_MOTION_ACCEL_REPORT_ID ||
               HidTransferPacket->reportId == ASI_MOTION_GYRO_REPORT_ID) {
        KeAcquireSpinLock(&ctx->MotionLock, &old_irql);
        status = AsiStatusToNt(asi_motion_get_feature(
            &ctx->MotionState, HidTransferPacket->reportId,
            HidTransferPacket->reportBuffer, HidTransferPacket->reportBufferLen,
            &produced));
        KeReleaseSpinLock(&ctx->MotionLock, old_irql);
        if (NT_SUCCESS(status)) {
            HidTransferPacket->reportBufferLen = (ULONG)produced;
        }
    }

Done:
    (VOID)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

VOID AsiSensorVhfSetFeature(PVOID VhfClientContext,
                            VHFOPERATIONHANDLE VhfOperationHandle,
                            PVOID VhfOperationContext,
                            PHID_XFER_PACKET HidTransferPacket)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    KIRQL old_irql;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (!ctx || !HidTransferPacket || !HidTransferPacket->reportBuffer) {
        status = STATUS_INVALID_PARAMETER;
        goto Done;
    }

    if (HidTransferPacket->reportId == ASI_SENSOR_ALS_REPORT_ID ||
        HidTransferPacket->reportId == ASI_SENSOR_HINGE_REPORT_ID) {
        uint8_t local_buf[ASI_SENSOR_FEATURE_REPORT_SIZE];
        uint32_t req_bit = (HidTransferPacket->reportId == ASI_SENSOR_ALS_REPORT_ID)
                               ? ASI_SENSOR_MASK_ALS
                               : ASI_SENSOR_MASK_HINGE;
        if (HidTransferPacket->reportBufferLen < ASI_SENSOR_FEATURE_REPORT_SIZE) {
            status = STATUS_INVALID_BUFFER_SIZE;
            goto Done;
        }
        RtlCopyMemory(local_buf, HidTransferPacket->reportBuffer, sizeof(local_buf));
        if (local_buf[0] == 0u) {
            local_buf[0] = HidTransferPacket->reportId;
        }

        KeAcquireSpinLock(&ctx->SensorLock, &old_irql);
        if ((ctx->ActiveSensorMask & req_bit) != 0u) {
            status = AsiStatusToNt(asi_sensor_set_feature(
                &ctx->SensorState, HidTransferPacket->reportId,
                local_buf, sizeof(local_buf)));
        }
        KeReleaseSpinLock(&ctx->SensorLock, old_irql);
    } else if (HidTransferPacket->reportId == ASI_MOTION_ACCEL_REPORT_ID ||
               HidTransferPacket->reportId == ASI_MOTION_GYRO_REPORT_ID) {
        uint8_t local_buf[ASI_MOTION_FEATURE_REPORT_SIZE];
        if (HidTransferPacket->reportBufferLen < ASI_MOTION_FEATURE_REPORT_SIZE) {
            status = STATUS_INVALID_BUFFER_SIZE;
            goto Done;
        }
        RtlCopyMemory(local_buf, HidTransferPacket->reportBuffer, sizeof(local_buf));
        if (local_buf[0] == 0u) {
            local_buf[0] = HidTransferPacket->reportId;
        }
        KeAcquireSpinLock(&ctx->MotionLock, &old_irql);
        status = AsiStatusToNt(asi_motion_set_feature(
            &ctx->MotionState, HidTransferPacket->reportId,
            local_buf, sizeof(local_buf)));
        KeReleaseSpinLock(&ctx->MotionLock, old_irql);
    }

Done:
    (VOID)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

VOID AsiSensorVhfGetInputReport(PVOID VhfClientContext,
                                VHFOPERATIONHANDLE VhfOperationHandle,
                                PVOID VhfOperationContext,
                                PHID_XFER_PACKET HidTransferPacket)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    KIRQL old_irql;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (!ctx || !HidTransferPacket || !HidTransferPacket->reportBuffer) {
        status = STATUS_INVALID_PARAMETER;
        goto Done;
    }

    if (HidTransferPacket->reportId == ASI_SENSOR_ALS_REPORT_ID) {
        uint8_t als_rep[ASI_SENSOR_ALS_INPUT_REPORT_SIZE];
        size_t produced = 0u;

        if (HidTransferPacket->reportBufferLen < ASI_SENSOR_ALS_INPUT_REPORT_SIZE) {
            status = STATUS_BUFFER_TOO_SMALL;
            goto Done;
        }
        KeAcquireSpinLock(&ctx->SensorLock, &old_irql);
        if ((ctx->ActiveSensorMask & ASI_SENSOR_MASK_ALS) != 0u) {
            uint32_t raw_lux = AsiReadEl2SensorReg(ctx, APPLE_EL2_SENSOR_OFF_ALS_LUX);
            status = AsiStatusToNt(asi_sensor_build_als_input(
                &ctx->SensorState, raw_lux, ASI_SENSOR_EVENT_POLL_RESPONSE,
                als_rep, &produced));
        }
        KeReleaseSpinLock(&ctx->SensorLock, old_irql);
        if (NT_SUCCESS(status)) {
            RtlCopyMemory(HidTransferPacket->reportBuffer, als_rep, produced);
            HidTransferPacket->reportBufferLen = (ULONG)produced;
        }
    } else if (HidTransferPacket->reportId == ASI_SENSOR_HINGE_REPORT_ID) {
        uint8_t hinge_rep[ASI_SENSOR_ALS_INPUT_REPORT_SIZE];
        size_t produced = 0u;
        size_t max_in_len = 0u;

        RtlZeroMemory(hinge_rep, sizeof(hinge_rep));
        if (HidTransferPacket->reportBufferLen < ASI_SENSOR_HINGE_INPUT_REPORT_SIZE) {
            status = STATUS_BUFFER_TOO_SMALL;
            goto Done;
        }
        KeAcquireSpinLock(&ctx->SensorLock, &old_irql);
        if ((ctx->ActiveSensorMask & ASI_SENSOR_MASK_HINGE) != 0u) {
            uint32_t raw_ddeg = AsiReadEl2SensorReg(ctx, APPLE_EL2_SENSOR_OFF_HINGE_DDEG);
            max_in_len = asi_sensor_input_report_max_size(ctx->ActiveSensorMask);
            status = AsiStatusToNt(asi_sensor_build_hinge_input(
                &ctx->SensorState, raw_ddeg, ASI_SENSOR_EVENT_POLL_RESPONSE,
                hinge_rep, &produced));
        }
        KeReleaseSpinLock(&ctx->SensorLock, old_irql);
        if (NT_SUCCESS(status)) {
            size_t out_len = (max_in_len >= produced &&
                              max_in_len <= sizeof(hinge_rep) &&
                              max_in_len <= HidTransferPacket->reportBufferLen)
                                 ? max_in_len
                                 : produced;
            RtlCopyMemory(HidTransferPacket->reportBuffer, hinge_rep, out_len);
            HidTransferPacket->reportBufferLen = (ULONG)out_len;
        }
    } else if (HidTransferPacket->reportId == ASI_MOTION_ACCEL_REPORT_ID) {
        uint8_t accel_rep[ASI_MOTION_ACCEL_INPUT_REPORT_SIZE];
        size_t produced = 0u;
        if (HidTransferPacket->reportBufferLen < ASI_MOTION_ACCEL_INPUT_REPORT_SIZE) {
            status = STATUS_BUFFER_TOO_SMALL;
            goto Done;
        }
        KeAcquireSpinLock(&ctx->MotionLock, &old_irql);
        status = AsiStatusToNt(asi_motion_build_accel_input(
            &ctx->MotionState, ctx->MotionState.accel_last_mg,
            ctx->MotionState.accel_have_sample, ASI_SENSOR_EVENT_POLL_RESPONSE,
            accel_rep, &produced));
        KeReleaseSpinLock(&ctx->MotionLock, old_irql);
        if (NT_SUCCESS(status)) {
            RtlCopyMemory(HidTransferPacket->reportBuffer, accel_rep, produced);
            HidTransferPacket->reportBufferLen = (ULONG)produced;
        }
    } else if (HidTransferPacket->reportId == ASI_MOTION_GYRO_REPORT_ID) {
        uint8_t gyro_rep[ASI_MOTION_GYRO_INPUT_REPORT_SIZE];
        size_t produced = 0u;
        if (HidTransferPacket->reportBufferLen < ASI_MOTION_GYRO_INPUT_REPORT_SIZE) {
            status = STATUS_BUFFER_TOO_SMALL;
            goto Done;
        }
        KeAcquireSpinLock(&ctx->MotionLock, &old_irql);
        status = AsiStatusToNt(asi_motion_build_gyro_input(
            &ctx->MotionState, ctx->MotionState.gyro_last_mdps,
            ctx->MotionState.gyro_have_sample, ASI_SENSOR_EVENT_POLL_RESPONSE,
            gyro_rep, &produced));
        KeReleaseSpinLock(&ctx->MotionLock, old_irql);
        if (NT_SUCCESS(status)) {
            RtlCopyMemory(HidTransferPacket->reportBuffer, gyro_rep, produced);
            HidTransferPacket->reportBufferLen = (ULONG)produced;
        }
    }

Done:
    (VOID)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

VOID AsiActuatorVhfWriteReport(PVOID VhfClientContext,
                               VHFOPERATIONHANDLE VhfOperationHandle,
                               PVOID VhfOperationContext,
                               PHID_XFER_PACKET HidTransferPacket)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (ctx && HidTransferPacket && HidTransferPacket->reportBuffer) {
        asi_actuator_cmd_t cmd;
        KIRQL old_irql;
        uint8_t in_rep[ASI_ACTUATOR_MTP_INPUT_SIZE];
        size_t in_len = 0u;
        VHFHANDLE act_vhf = NULL;
        BOOLEAN emit_in = FALSE;

        KeAcquireSpinLock(&ctx->ActuatorLock, &old_irql);
        status = AsiStatusToNt(asi_actuator_parse_hid_output(
            &ctx->ActuatorState, HidTransferPacket->reportId,
            HidTransferPacket->reportBuffer, HidTransferPacket->reportBufferLen, &cmd));
        if (NT_SUCCESS(status)) {
            (VOID)AsiSendActuatorMtpLocked(ctx, &cmd);
            if (ctx->ActuatorRunning && ctx->ActuatorVhf &&
                asi_actuator_build_input_report(&ctx->ActuatorState, in_rep, &in_len) == ASI_OK) {
                act_vhf = ctx->ActuatorVhf;
                emit_in = TRUE;
            }
        }
        KeReleaseSpinLock(&ctx->ActuatorLock, old_irql);

        if (emit_in && act_vhf) {
            HID_XFER_PACKET pkt;
            RtlZeroMemory(&pkt, sizeof(pkt));
            pkt.reportBuffer    = in_rep;
            pkt.reportBufferLen = (ULONG)in_len;
            pkt.reportId        = ASI_ACTUATOR_REPORT_ID_INPUT;
            (VOID)VhfReadReportSubmit(act_vhf, &pkt);
        }
    }

    (VOID)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

VOID AsiActuatorVhfGetFeature(PVOID VhfClientContext,
                              VHFOPERATIONHANDLE VhfOperationHandle,
                              PVOID VhfOperationContext,
                              PHID_XFER_PACKET HidTransferPacket)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    size_t produced = 0u;
    KIRQL old_irql;
    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (ctx && HidTransferPacket && HidTransferPacket->reportBuffer) {
        KeAcquireSpinLock(&ctx->ActuatorLock, &old_irql);
        status = AsiStatusToNt(asi_actuator_get_feature(
            &ctx->ActuatorState, HidTransferPacket->reportId,
            HidTransferPacket->reportBuffer, HidTransferPacket->reportBufferLen, &produced));
        KeReleaseSpinLock(&ctx->ActuatorLock, old_irql);
        if (NT_SUCCESS(status)) {
            HidTransferPacket->reportBufferLen = (ULONG)produced;
        }
    }

    (VOID)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

VOID AsiActuatorVhfSetFeature(PVOID VhfClientContext,
                              VHFOPERATIONHANDLE VhfOperationHandle,
                              PVOID VhfOperationContext,
                              PHID_XFER_PACKET HidTransferPacket)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    KIRQL old_irql;
    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (ctx && HidTransferPacket && HidTransferPacket->reportBuffer) {
        uint8_t local_buf[ASI_ACTUATOR_HID_FEATURE_SIZE];
        if (HidTransferPacket->reportBufferLen < ASI_ACTUATOR_HID_FEATURE_SIZE) {
            status = STATUS_INVALID_BUFFER_SIZE;
        } else {
            RtlCopyMemory(local_buf, HidTransferPacket->reportBuffer, sizeof(local_buf));
            if (local_buf[0] == 0u) {
                local_buf[0] = HidTransferPacket->reportId;
            }
            KeAcquireSpinLock(&ctx->ActuatorLock, &old_irql);
            status = AsiStatusToNt(asi_actuator_set_feature(
                &ctx->ActuatorState, HidTransferPacket->reportId,
                local_buf, sizeof(local_buf)));
            KeReleaseSpinLock(&ctx->ActuatorLock, old_irql);
        }
    }

    (VOID)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

VOID AsiActuatorVhfGetInputReport(PVOID VhfClientContext,
                                  VHFOPERATIONHANDLE VhfOperationHandle,
                                  PVOID VhfOperationContext,
                                  PHID_XFER_PACKET HidTransferPacket)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    KIRQL old_irql;
    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (ctx && HidTransferPacket && HidTransferPacket->reportBuffer) {
        uint8_t rep[ASI_ACTUATOR_MTP_INPUT_SIZE];
        size_t produced = 0u;
        if (HidTransferPacket->reportBufferLen < ASI_ACTUATOR_MTP_INPUT_SIZE) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            KeAcquireSpinLock(&ctx->ActuatorLock, &old_irql);
            status = AsiStatusToNt(asi_actuator_build_input_report(
                &ctx->ActuatorState, rep, &produced));
            KeReleaseSpinLock(&ctx->ActuatorLock, old_irql);
            if (NT_SUCCESS(status)) {
                RtlCopyMemory(HidTransferPacket->reportBuffer, rep, produced);
                HidTransferPacket->reportBufferLen = (ULONG)produced;
            }
        }
    }

    (VOID)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

VOID AsiMotionVhfGetFeature(PVOID VhfClientContext,
                            VHFOPERATIONHANDLE VhfOperationHandle,
                            PVOID VhfOperationContext,
                            PHID_XFER_PACKET HidTransferPacket)
{
    AsiSensorVhfGetFeature(VhfClientContext, VhfOperationHandle, VhfOperationContext, HidTransferPacket);
}

VOID AsiMotionVhfSetFeature(PVOID VhfClientContext,
                            VHFOPERATIONHANDLE VhfOperationHandle,
                            PVOID VhfOperationContext,
                            PHID_XFER_PACKET HidTransferPacket)
{
    AsiSensorVhfSetFeature(VhfClientContext, VhfOperationHandle, VhfOperationContext, HidTransferPacket);
}

VOID AsiMotionVhfGetInputReport(PVOID VhfClientContext,
                                VHFOPERATIONHANDLE VhfOperationHandle,
                                PVOID VhfOperationContext,
                                PHID_XFER_PACKET HidTransferPacket)
{
    AsiSensorVhfGetInputReport(VhfClientContext, VhfOperationHandle, VhfOperationContext, HidTransferPacket);
}

VOID AsiPtpVhfGetFeature(PVOID VhfClientContext,
                         VHFOPERATIONHANDLE VhfOperationHandle,
                         PVOID VhfOperationContext,
                         PHID_XFER_PACKET HidTransferPacket)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)VhfClientContext;
    asi_ptp_feature_state_t snapshot;
    size_t produced = 0u;
    KIRQL old_irql;
    NTSTATUS status = STATUS_INVALID_PARAMETER;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (!ctx || !HidTransferPacket || !HidTransferPacket->reportBuffer) {
        goto Done;
    }

    KeAcquireSpinLock(&ctx->PtpFeatureLock, &old_irql);
    snapshot = ctx->PtpFeatures;
    KeReleaseSpinLock(&ctx->PtpFeatureLock, old_irql);

    status = AsiStatusToNt(asi_ptp_get_feature(
        &snapshot, HidTransferPacket->reportId,
        HidTransferPacket->reportBuffer, HidTransferPacket->reportBufferLen,
        &produced));
    if (NT_SUCCESS(status)) {
        HidTransferPacket->reportBufferLen = (ULONG)produced;
    }

Done:
    (VOID)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

VOID AsiPtpVhfSetFeature(PVOID VhfClientContext,
                         VHFOPERATIONHANDLE VhfOperationHandle,
                         PVOID VhfOperationContext,
                         PHID_XFER_PACKET HidTransferPacket)
{
    PASI_DEVICE_CONTEXT ctx = (PASI_DEVICE_CONTEXT)VhfClientContext;
    uint8_t local_buf[2];
    bool neutral_req = false;
    KIRQL old_irql;
    NTSTATUS status = STATUS_INVALID_PARAMETER;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (!ctx || !HidTransferPacket || !HidTransferPacket->reportBuffer) {
        goto Done;
    }

    if (HidTransferPacket->reportBufferLen == 1u) {
        local_buf[0] = HidTransferPacket->reportId;
        local_buf[1] = HidTransferPacket->reportBuffer[0];
    } else if (HidTransferPacket->reportBufferLen >= 2u) {
        local_buf[0] = HidTransferPacket->reportBuffer[0];
        local_buf[1] = HidTransferPacket->reportBuffer[1];
        if (local_buf[0] == 0u) {
            local_buf[0] = HidTransferPacket->reportId;
        }
    } else {
        status = STATUS_INVALID_BUFFER_SIZE;
        goto Done;
    }

    KeAcquireSpinLock(&ctx->PtpFeatureLock, &old_irql);
    status = AsiStatusToNt(asi_ptp_set_feature(
        &ctx->PtpFeatures, HidTransferPacket->reportId,
        local_buf, sizeof(local_buf),
        ctx->ContactsActive ? true : false, &neutral_req));
    if (NT_SUCCESS(status) && neutral_req) {
        ctx->NeutralRequired = TRUE;
    }
    KeReleaseSpinLock(&ctx->PtpFeatureLock, old_irql);

Done:
    (VOID)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

/* ==========================================================================
 * Real Apple DockChannel-HID (M2/M3/M4 MTP — ACPI\APPL0004)
 * Verified against real MacBook Air M2 (J413 / T8112) live hardware capture:
 *   - Mmio[0] = IRQ  (0x24EB14000): MASK=0x00, FLAG=0x04, TX=BIT(2), RX=BIT(3)
 *   - Mmio[1] = CFG  (0x24EB30000): TX_THRESH=0x00, RX_THRESH=0x04
 *   - Mmio[2] = DATA (0x24EB34000): RX8=0x1C, RX32=0x28, RX_COUNT=0x2C
 *   - Keyboard iface=2 (Report ID 0x01: 10B USB HID Kbd, 0x52: 2B hw -> 3B Consumer)
 *   - Trackpad iface=1 (Report ID 0x02: 8B Mouse + 3 Buttons + Wheel/AC Pan, 0x75: MTP)
 * ========================================================================== */

#define ASI_REAL_DC_IRQ_MASK      0x00u
#define ASI_REAL_DC_IRQ_FLAG      0x04u
#define ASI_REAL_DC_IRQ_RX_BIT    (1u << 3)
#define ASI_REAL_DC_CFG_RX_THRESH 0x04u

#define ASI_DC_POLL_ACTIVE_MS     4u
#define ASI_DC_POLL_IDLE_MS       8u
#define ASI_DC_POLL_WATCHDOG_MS   64u
#define ASI_DC_RX_THRESH_IDLE     20u
#define ASI_DC_IDLE_THRESH_MS     2000ULL
#define ASI_KBD_BL_REPEAT_POLL_MS 20u
#define ASI_GLOBE_TAP_RELEASE_MS  20ULL
#define ASI_DC_MAX_DRAIN_BYTES    8192u
#define ASI_DC_D9_POLL_MAX_MS     300u
#define ASI_DC_TP_DIAG_FLUSH_MS   500ULL

static VOID AsiSubmitMouseReport(PASI_DEVICE_CONTEXT Ctx,
                                 UCHAR Report[ASI_MTP75_MOUSE_REPORT_SIZE])
{
    HID_XFER_PACKET pkt;

    if (!Ctx->KeyboardRunning || !Ctx->KeyboardVhf) {
        return;
    }
    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.reportBuffer    = Report;
    pkt.reportBufferLen = ASI_MTP75_MOUSE_REPORT_SIZE;
    pkt.reportId        = ASI_MTP75_MOUSE_REPORT_ID;
    (VOID)VhfReadReportSubmit(Ctx->KeyboardVhf, &pkt);
    Ctx->DcMouseReports++;
}

static VOID AsiSubmitConsumerReport(PASI_DEVICE_CONTEXT Ctx,
                                    UCHAR Report[ASI_CONSUMER_HID_REPORT_SIZE])
{
    HID_XFER_PACKET pkt;

    if (!Ctx->KeyboardRunning || !Ctx->KeyboardVhf) {
        return;
    }
    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.reportBuffer    = Report;
    pkt.reportBufferLen = ASI_CONSUMER_HID_REPORT_SIZE;
    pkt.reportId        = ASI_CONSUMER_REPORT_ID;
    (VOID)VhfReadReportSubmit(Ctx->KeyboardVhf, &pkt);
}

static NTSTATUS AsiSubmitKbdReport(PASI_DEVICE_CONTEXT Ctx,
                                   UCHAR Report[ASI_KBD_HID_REPORT_SIZE])
{
    HID_XFER_PACKET pkt;
    NTSTATUS status;

    if (!Ctx->KeyboardRunning || !Ctx->KeyboardVhf) {
        return STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.reportBuffer    = Report;
    pkt.reportBufferLen = ASI_KBD_HID_REPORT_SIZE;
    pkt.reportId        = ASI_KBD_REPORT_ID;
    status = VhfReadReportSubmit(Ctx->KeyboardVhf, &pkt);
    if (NT_SUCCESS(status)) {
        Ctx->KbdResyncPending = FALSE;
    } else {
        /* Latch latest keyboard report so PollTimer retries and keys never stick */
        RtlCopyMemory(Ctx->KbdPendingReport, Report, ASI_KBD_HID_REPORT_SIZE);
        Ctx->KbdResyncPending = TRUE;
    }
    return status;
}

static VOID AsiHandleTranslatedKbdEvents(PASI_DEVICE_CONTEXT Ctx,
                                         UCHAR Krep[ASI_KBD_HID_REPORT_SIZE],
                                         BOOLEAN TrackDcStats)
{
    int8_t bl_step;
    bool new_fn_media = false;
    BOOLEAN publish_diag = FALSE;
    UCHAR globe_press[ASI_KBD_HID_REPORT_SIZE];
    UCHAR globe_release[ASI_KBD_HID_REPORT_SIZE];
    ULONGLONG now_ms = AsiComputeTimeMs(Ctx);

    bl_step = asi_hid_kbd_take_backlight_step(&Ctx->KbdState);
    if (bl_step != ASI_KBD_BL_STEP_NONE) {
        /* Defer EL2 BLKB MMIO write until DcLock is released */
        Ctx->PendingKbdBlDelta += (LONG)bl_step;
        /* Anchor 400 ms initial hold-to-repeat delay to exact press timestamp */
        (void)asi_hid_kbd_backlight_repeat_tick(&Ctx->KbdState, (uint64_t)now_ms);
    }

    if (asi_hid_kbd_take_fn_mode_changed(&Ctx->KbdState, &new_fn_media)) {
        KIRQL led_irql;
        KeAcquireSpinLock(&Ctx->KbdLedLock, &led_irql);
        Ctx->InputFnMode          = new_fn_media ? ASI_FN_MODE_MAC_MEDIA : ASI_FN_MODE_STANDARD;
        Ctx->InputFnToggleCount++;
        Ctx->PendingPersistFnMode = TRUE;
        KeReleaseSpinLock(&Ctx->KbdLedLock, led_irql);
        publish_diag = TRUE;
    }

    if (asi_hid_kbd_take_globe_tap(&Ctx->KbdState, globe_press, globe_release)) {
        /* Hold Win+Space for ~20 ms and emit deferred release via PollTimer so
         * Windows TextInputHost reliably registers the input-language switch. */
        NTSTATUS st1 = AsiSubmitKbdReport(Ctx, globe_press);
        RtlCopyMemory(Ctx->GlobeTapReleaseReport, globe_release, ASI_KBD_HID_REPORT_SIZE);
        Ctx->GlobeTapReleasePending    = TRUE;
        Ctx->GlobeTapReleaseDeadlineMs = now_ms + ASI_GLOBE_TAP_RELEASE_MS;
        if (Ctx->IoActive && Ctx->PollTimer) {
            (VOID)WdfTimerStart(Ctx->PollTimer,
                                WDF_REL_TIMEOUT_IN_MS(ASI_GLOBE_TAP_RELEASE_MS));
        }
        if (TrackDcStats) {
            Ctx->LastKbdVhfStatus = st1;
            Ctx->DcKbd01Count++;
            Ctx->DcKbdReports++;
        }
        {
            KIRQL led_irql;
            KeAcquireSpinLock(&Ctx->KbdLedLock, &led_irql);
            Ctx->InputGlobeTapCount++;
            KeReleaseSpinLock(&Ctx->KbdLedLock, led_irql);
        }
        publish_diag = TRUE;
    } else {
        /* Any real keyboard state supersedes a pending deferred Globe release */
        Ctx->GlobeTapReleasePending = FALSE;
        {
            NTSTATUS st = AsiSubmitKbdReport(Ctx, Krep);
            if (TrackDcStats) {
                Ctx->LastKbdVhfStatus = st;
                Ctx->DcKbd01Count++;
                Ctx->DcKbdReports++;
            }
        }
    }

    if (Ctx->KbdResyncPending && Ctx->IoActive && Ctx->PollTimer) {
        (VOID)WdfTimerStart(Ctx->PollTimer,
                            WDF_REL_TIMEOUT_IN_MS(ASI_DC_POLL_ACTIVE_MS));
    }

    if (publish_diag) {
        AsiScheduleDiagRegPublish(Ctx);
    }
}

static VOID AsiSyncMtp75Telemetry(PASI_DEVICE_CONTEXT Ctx)
{
    Ctx->TpHavePrev    = Ctx->Mtp75State.have_prev ? TRUE : FALSE;
    Ctx->TpPrevX       = (SHORT)Ctx->Mtp75State.prev_x;
    Ctx->TpPrevY       = (SHORT)Ctx->Mtp75State.prev_y;
    Ctx->TpPrevButtons = (UCHAR)Ctx->Mtp75State.prev_buttons;
}

static VOID AsiResetInputStates(PASI_DEVICE_CONTEXT Ctx, BOOLEAN EmitRelease)
{
    KIRQL old_irql;
    BOOLEAN contacts_active = FALSE;

    if (EmitRelease && Ctx->KeyboardRunning && Ctx->KeyboardVhf) {
        BOOLEAN kbd_held = (Ctx->KbdState.last_modifiers != 0u) ? TRUE : FALSE;
        for (ULONG i = 0u; i < ASI_KBD_MAX_KEYS; ++i) {
            if (Ctx->KbdState.last_keys[i] != 0u) {
                kbd_held = TRUE;
                break;
            }
        }
        if (kbd_held || Ctx->GlobeTapReleasePending) {
            UCHAR krel[ASI_KBD_HID_REPORT_SIZE];
            HID_XFER_PACKET pkt;
            RtlZeroMemory(krel, sizeof(krel));
            krel[0] = ASI_KBD_REPORT_ID;
            RtlZeroMemory(&pkt, sizeof(pkt));
            pkt.reportBuffer    = krel;
            pkt.reportBufferLen = sizeof(krel);
            pkt.reportId        = ASI_KBD_REPORT_ID;
            (VOID)VhfReadReportSubmit(Ctx->KeyboardVhf, &pkt);
        }
        if (Ctx->KbdState.last_consumer_b1 != 0u ||
            Ctx->KbdState.last_consumer_b2 != 0u) {
            UCHAR crel[ASI_CONSUMER_HID_REPORT_SIZE];
            crel[0] = ASI_CONSUMER_REPORT_ID;
            crel[1] = 0u;
            crel[2] = 0u;
            AsiSubmitConsumerReport(Ctx, crel);
        }
        if (Ctx->TpPrevButtons != 0u || Ctx->Mtp75State.prev_buttons != 0u) {
            UCHAR mrel[ASI_MTP75_MOUSE_REPORT_SIZE];
            RtlZeroMemory(mrel, sizeof(mrel));
            mrel[0] = ASI_MTP75_MOUSE_REPORT_ID;
            AsiSubmitMouseReport(Ctx, mrel);
        }
    }

    KeAcquireSpinLock(&Ctx->PtpFeatureLock, &old_irql);
    contacts_active      = Ctx->ContactsActive;
    Ctx->ContactsActive  = FALSE;
    Ctx->NeutralRequired = FALSE;
    (void)asi_ptp_feature_contacts_update(&Ctx->PtpFeatures, false);
    KeReleaseSpinLock(&Ctx->PtpFeatureLock, old_irql);

    if (EmitRelease && contacts_active && Ctx->TrackpadRunning && Ctx->TrackpadVhf) {
        uint8_t ptp_rel[ASI_PTP_INPUT_REPORT_SIZE];
        size_t rel_len = 0u;
        if (asi_ptp_encode_neutral(AsiComputeScanTime100us(Ctx), ptp_rel,
                                   sizeof(ptp_rel), &rel_len) == ASI_OK &&
            rel_len > 0u) {
            HID_XFER_PACKET npkt;
            RtlZeroMemory(&npkt, sizeof(npkt));
            npkt.reportBuffer    = ptp_rel;
            npkt.reportBufferLen = (ULONG)rel_len;
            npkt.reportId        = (UCHAR)ASI_PTP_REPORT_INPUT;
            (VOID)VhfReadReportSubmit(Ctx->TrackpadVhf, &npkt);
        }
    }

    /* Preserve host-managed LED indicator state and Fn/Globe config across S0ix/D3 resets */
    KeAcquireSpinLock(&Ctx->KbdLedLock, &old_irql);
    {
        uint8_t saved_leds    = Ctx->KbdState.led_state;
        bool    saved_fn_mode = Ctx->KbdState.fn_media_default;
        bool    saved_globe   = Ctx->KbdState.globe_layout_switch;
        asi_kbd_state_init(&Ctx->KbdState);
        Ctx->KbdState.led_state           = saved_leds;
        Ctx->KbdState.fn_media_default    = saved_fn_mode;
        Ctx->KbdState.globe_layout_switch = saved_globe;
    }
    KeReleaseSpinLock(&Ctx->KbdLedLock, old_irql);

    asi_mtp75_init(&Ctx->Mtp75State);
    if (Ctx->TrackpadDims.valid) {
        asi_mtp75_set_bounds(&Ctx->Mtp75State,
                             Ctx->TrackpadDims.min_x, Ctx->TrackpadDims.max_x,
                             Ctx->TrackpadDims.min_y, Ctx->TrackpadDims.max_y);
    }
    AsiSyncMtp75Telemetry(Ctx);
    asi_mt_tracker_reset(&Ctx->MtTracker);
    asi_real_dchid_rx_reset(&Ctx->DcRxStream);
    Ctx->KbdResyncPending       = FALSE;
    Ctx->GlobeTapReleasePending = FALSE;
    Ctx->PendingKbdBlDelta      = 0;
    Ctx->HavePtpScanTime        = false;
    Ctx->LastPtpScanTime        = 0u;
}

static ULONG AsiDcRead32(PASI_DEVICE_CONTEXT Ctx, ULONG BankIdx, ULONG Offset)
{
    if (BankIdx >= Ctx->MmioCount || !Ctx->Mmio[BankIdx].VirtBase ||
        Offset > Ctx->Mmio[BankIdx].Length ||
        (Ctx->Mmio[BankIdx].Length - Offset) < sizeof(ULONG)) {
        return 0u;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Ctx->Mmio[BankIdx].VirtBase + Offset));
}

static VOID AsiDcWrite32(PASI_DEVICE_CONTEXT Ctx, ULONG BankIdx, ULONG Offset, ULONG Val)
{
    if (BankIdx < Ctx->MmioCount && Ctx->Mmio[BankIdx].VirtBase &&
        Offset <= Ctx->Mmio[BankIdx].Length &&
        (Ctx->Mmio[BankIdx].Length - Offset) >= sizeof(ULONG)) {
        WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Ctx->Mmio[BankIdx].VirtBase + Offset), Val);
    }
}

static VOID AsiDcFlushStaleFifo(PASI_DEVICE_CONTEXT Ctx)
{
    ULONG remaining;

    if (Ctx->MmioCount < 3u || !Ctx->Mmio[2].VirtBase) {
        return;
    }

    remaining = AsiDcRead32(Ctx, 2u, ASI_REAL_DC_DATA_RX_COUNT);
    if (remaining == 0xFFFFFFFFu) {
        return;
    }
    if (remaining > ASI_DC_MAX_DRAIN_BYTES) {
        remaining = ASI_DC_MAX_DRAIN_BYTES;
    }
    while (remaining >= 4u) {
        (VOID)AsiDcRead32(Ctx, 2u, ASI_REAL_DC_DATA_RX32);
        remaining -= 4u;
    }
    while (remaining > 0u) {
        (VOID)AsiDcRead32(Ctx, 2u, ASI_REAL_DC_DATA_RX8);
        remaining--;
    }
    asi_real_dchid_rx_reset(&Ctx->DcRxStream);
}

/*
 * Strictly non-blocking chunk read from DockChannel RX FIFO (ZERO KeStallExecutionProcessor).
 * Safe at <= DISPATCH_LEVEL.
 */
static ULONG AsiDcReadAvailable(PASI_DEVICE_CONTEXT Ctx, PUCHAR Dst, ULONG MaxLen)
{
    ULONG avail;
    ULONG take;
    ULONG pos = 0u;

    if (!Ctx || !Dst || MaxLen == 0u || Ctx->MmioCount < 3u || !Ctx->Mmio[2].VirtBase) {
        return 0u;
    }

    avail = AsiDcRead32(Ctx, 2u, ASI_REAL_DC_DATA_RX_COUNT);
    if (avail == 0u || avail == 0xFFFFFFFFu) {
        return 0u;
    }
    take = (avail < MaxLen) ? avail : MaxLen;

    while (take >= 4u) {
        ULONG w = AsiDcRead32(Ctx, 2u, ASI_REAL_DC_DATA_RX32);
        Dst[pos + 0u] = (UCHAR)(w & 0xFFu);
        Dst[pos + 1u] = (UCHAR)((w >> 8) & 0xFFu);
        Dst[pos + 2u] = (UCHAR)((w >> 16) & 0xFFu);
        Dst[pos + 3u] = (UCHAR)((w >> 24) & 0xFFu);
        pos  += 4u;
        take -= 4u;
    }
    while (take > 0u) {
        ULONG raw = AsiDcRead32(Ctx, 2u, ASI_REAL_DC_DATA_RX8);
        if ((raw & ASI_DC_RX8_VALID_BIT) == 0u) {
            break;
        }
        Dst[pos++] = (UCHAR)((raw >> 8) & 0xFFu);
        take--;
    }
    return pos;
}

static BOOLEAN AsiDcTryApplyD9Dims(PASI_DEVICE_CONTEXT Ctx,
                                   const asi_real_dchid_pkt_t *Pkt)
{
    asi_trackpad_dims_t d9_dims;
    asi_trackpad_axes_t d9_axes;

    if (!Ctx || !Pkt ||
        Pkt->channel != ASI_REAL_DCHID_CH_CMD ||
        Pkt->iface != ASI_REAL_DCHID_IF_MT ||
        Pkt->sub_flags != ASI_REAL_DCHID_FLAGS_GET_FEATURE ||
        Pkt->retcode != 0u ||
        Pkt->sub_len < 17u ||
        !Pkt->payload ||
        Pkt->payload[0] != 0xD9u) {
        return FALSE;
    }

    if (asi_trackpad_dims_parse_d9(Pkt->payload, (size_t)Pkt->sub_len, &d9_dims) != ASI_OK) {
        return FALSE;
    }
    if (asi_trackpad_axes_from_dims(&d9_dims, &d9_axes) != ASI_OK) {
        return FALSE;
    }

    Ctx->TrackpadDims       = d9_dims;
    Ctx->TrackpadAxes       = d9_axes;
    Ctx->TrackpadDimsFromD9 = TRUE;
    asi_mtp75_set_bounds(&Ctx->Mtp75State,
                         d9_dims.min_x, d9_dims.max_x,
                         d9_dims.min_y, d9_dims.max_y);
    asi_d9_calib_mark_applied(&Ctx->D9Calib);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleInput: live 0xD9 dims applied (%lux%lu hmm, X=[%d..%d] Y=[%d..%d])\n",
               (ULONG)d9_dims.width_hundredths_mm,
               (ULONG)d9_dims.height_hundredths_mm,
               (int)d9_dims.min_x, (int)d9_dims.max_x,
               (int)d9_dims.min_y, (int)d9_dims.max_y);
    return TRUE;
}

/*
 * Non-blocking deferred GET_REPORT(Feature, 0xD9) transmission invoked from
 * AsiDcHidDispatchPacketLocked() ONLY on the first live 0x75 multi-touch report
 * (proving mt=1, rdy=1 so we never crash M4 MTP IOP during early boot).
 * Caller holds DcLock at DISPATCH_LEVEL. ZERO blocking, ZERO KeDelayExecutionThread.
 */
static BOOLEAN AsiDcTrySendDeferredD9Locked(PASI_DEVICE_CONTEXT Ctx)
{
    asi_mmio_ops_t mmio;
    asi_status_t st;
    KIRQL tx_irql;

    if (!Ctx || Ctx->TrackpadDimsFromD9 || Ctx->D9DeferredSent ||
        !Ctx->IoActive ||
        Ctx->TransportKind != ASI_TRANSPORT_DOCKCHANNEL_MTP ||
        Ctx->MmioCount < 3u || !Ctx->Mmio[2].VirtBase ||
        Ctx->Mmio[2].Length < (ASI_REAL_DC_DATA_TX_FREE + sizeof(ULONG))) {
        return FALSE;
    }

    mmio.read32  = AsiDcBank2Read32;
    mmio.write32 = AsiDcBank2Write32;
    mmio.read64  = NULL;
    mmio.write64 = NULL;
    mmio.ctx     = Ctx;

    KeAcquireSpinLock(&Ctx->DcTxLock, &tx_irql);
    st = asi_d9_calib_try_send_deferred(&Ctx->D9Calib, &mmio, 0u);
    KeReleaseSpinLock(&Ctx->DcTxLock, tx_irql);

    Ctx->D9DeferredSent = Ctx->D9Calib.deferred_sent ? TRUE : FALSE;
    return (st == ASI_COMPLETE) ? TRUE : FALSE;
}

/*
 * Best-effort, strictly non-fatal query of factory trackpad sensor dimensions
 * (SENSOR_DIMENSIONS_REPORT_ID = 0xD9) over real DockChannel MTP during
 * PrepareHardware (PASSIVE_LEVEL) before TrackpadVhf builds its HID descriptor.
 * Uses 1 ms KeDelayExecutionThread sleeps (ZERO KeStallExecutionProcessor).
 */
static VOID AsiDcQueryTrackpadDimsPassive(PASI_DEVICE_CONTEXT Ctx)
{
    uint8_t tx_pkt[ASI_REAL_DCHID_CMD_PKT_SIZE];
    ULONG tx_free;
    UCHAR chunk[256];

    if (!Ctx || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Ctx->TransportKind != ASI_TRANSPORT_DOCKCHANNEL_MTP ||
        Ctx->MmioCount < 3u || !Ctx->Mmio[0].VirtBase || !Ctx->Mmio[2].VirtBase ||
        Ctx->Mmio[2].Length < (ASI_REAL_DC_DATA_RX_COUNT + sizeof(ULONG))) {
        return;
    }

    AsiDcWrite32(Ctx, 0u, ASI_REAL_DC_IRQ_MASK, 0u);
    AsiDcFlushStaleFifo(Ctx);
    AsiDcWrite32(Ctx, 0u, ASI_REAL_DC_IRQ_FLAG, 0xFFFFFFFFu);

    if (asi_dchid_build_real_get_feature_packet(
            ASI_REAL_DCHID_IF_MT, 0xD9u, 0u, tx_pkt) != ASI_OK) {
        return;
    }

    tx_free = AsiDcRead32(Ctx, 2u, ASI_REAL_DC_DATA_TX_FREE);
    if (tx_free == 0u || tx_free == 0xFFFFFFFFu || tx_free < sizeof(tx_pkt)) {
        return;
    }

    for (ULONG off = 0u; off < sizeof(tx_pkt); off += 4u) {
        AsiDcWrite32(Ctx, 2u, ASI_REAL_DC_DATA_TX32, asi_get_le32(tx_pkt + off));
    }

    for (ULONG wait_ms = 0u; wait_ms < ASI_DC_D9_POLL_MAX_MS; ++wait_ms) {
        ULONG got = AsiDcReadAvailable(Ctx, chunk, sizeof(chunk));
        if (got > 0u) {
            size_t off = 0u;
            while (off < (size_t)got) {
                size_t consumed = 0u;
                asi_real_dchid_pkt_t pkt;
                asi_status_t st = asi_real_dchid_rx_feed(
                    &Ctx->DcRxStream, chunk + off, (size_t)got - off,
                    &consumed, &pkt);
                off += consumed;
                if (st == ASI_COMPLETE && AsiDcTryApplyD9Dims(Ctx, &pkt)) {
                    return;
                }
                if (consumed == 0u) {
                    break;
                }
            }
            continue;
        }
        {
            LARGE_INTEGER delay;
            delay.QuadPart = -10000LL; /* 1 ms relative sleep at PASSIVE_LEVEL */
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
        }
    }
}

static BOOLEAN AsiSubmitPtpDecodedFrame(PASI_DEVICE_CONTEXT Ctx,
                                        const asi_mt_frame_t *MtFrame)
{
    asi_ptp_frame_t ptp_frame;
    asi_ptp_feature_state_t feat;
    uint8_t ptp_report[ASI_PTP_INPUT_REPORT_SIZE];
    size_t report_len = 0u;
    KIRQL old_irql;
    uint16_t raw_scan_time;
    uint16_t scan_time;
    bool send_neutral = false;
    bool should_emit = false;
    BOOLEAN submitted = FALSE;

    if (!Ctx || !MtFrame || !Ctx->TrackpadRunning || !Ctx->TrackpadVhf) {
        return FALSE;
    }

    if (MtFrame->count > 0u || MtFrame->button) {
        asi_hid_kbd_notify_external_activity(&Ctx->KbdState);
    }
    if (asi_mt_tracker_update(&Ctx->MtTracker, MtFrame, &ptp_frame) != ASI_OK) {
        return FALSE;
    }

    /* Track observed confident raw finger extremes and apply dynamic anti-wall
     * auto-expand guard whenever live 0xD9 factory dimensions have not arrived. */
    {
        BOOLEAN diag_dirty = FALSE;
        for (uint8_t ci = 0u; ci < ptp_frame.count; ++ci) {
            const asi_ptp_contact_t *c = &ptp_frame.contacts[ci];
            if (!c->tip || !c->confidence) {
                continue;
            }
            if (c->x >= -ASI_PTP_AUTO_EXPAND_ABS_LIMIT &&
                c->x <=  ASI_PTP_AUTO_EXPAND_ABS_LIMIT &&
                c->y >= -ASI_PTP_AUTO_EXPAND_ABS_LIMIT &&
                c->y <=  ASI_PTP_AUTO_EXPAND_ABS_LIMIT) {
                if (!Ctx->TpObsValid) {
                    Ctx->TpObsMinX  = c->x;
                    Ctx->TpObsMaxX  = c->x;
                    Ctx->TpObsMinY  = c->y;
                    Ctx->TpObsMaxY  = c->y;
                    Ctx->TpObsValid = TRUE;
                    diag_dirty      = TRUE;
                } else {
                    if (c->x < Ctx->TpObsMinX) { Ctx->TpObsMinX = c->x; diag_dirty = TRUE; }
                    if (c->x > Ctx->TpObsMaxX) { Ctx->TpObsMaxX = c->x; diag_dirty = TRUE; }
                    if (c->y < Ctx->TpObsMinY) { Ctx->TpObsMinY = c->y; diag_dirty = TRUE; }
                    if (c->y > Ctx->TpObsMaxY) { Ctx->TpObsMaxY = c->y; diag_dirty = TRUE; }
                }
            }
            if (!Ctx->TrackpadDimsFromD9 &&
                asi_ptp_axes_auto_expand(&Ctx->TrackpadAxes, c->x, c->y)) {
                Ctx->TrackpadDims.min_x = Ctx->TrackpadAxes.x.logical_min;
                Ctx->TrackpadDims.max_x = Ctx->TrackpadAxes.x.logical_max;
                Ctx->TrackpadDims.min_y = Ctx->TrackpadAxes.y.logical_min;
                Ctx->TrackpadDims.max_y = Ctx->TrackpadAxes.y.logical_max;
                asi_mtp75_set_bounds(&Ctx->Mtp75State,
                                     Ctx->TrackpadDims.min_x, Ctx->TrackpadDims.max_x,
                                     Ctx->TrackpadDims.min_y, Ctx->TrackpadDims.max_y);
                diag_dirty              = TRUE;
            }
        }
        if (diag_dirty) {
            if (Ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP) {
                Ctx->TpDiagDirty = TRUE;
            } else {
                ULONGLONG now_ms = AsiComputeTimeMs(Ctx);
                if (Ctx->TpDiagLastPublishMs == 0ULL ||
                    (now_ms >= Ctx->TpDiagLastPublishMs &&
                     (now_ms - Ctx->TpDiagLastPublishMs) >= ASI_DC_TP_DIAG_FLUSH_MS)) {
                    Ctx->TpDiagLastPublishMs = now_ms;
                    AsiScheduleDiagRegPublish(Ctx);
                }
            }
        }
    }

    should_emit   = asi_ptp_frame_should_emit(&Ctx->MtTracker, &ptp_frame);
    raw_scan_time = AsiComputeScanTime100us(Ctx);

    KeAcquireSpinLock(&Ctx->PtpFeatureLock, &old_irql);
    Ctx->ContactsActive = (ptp_frame.active_count > 0u) ? TRUE : FALSE;
    send_neutral = asi_ptp_feature_take_neutral(&Ctx->PtpFeatures);
    (void)asi_ptp_feature_contacts_update(&Ctx->PtpFeatures,
                                          ptp_frame.active_count > 0u);
    feat = Ctx->PtpFeatures;
    KeReleaseSpinLock(&Ctx->PtpFeatureLock, old_irql);

    if (send_neutral) {
        scan_time = asi_ptp_advance_scan_time(raw_scan_time,
                                              &Ctx->LastPtpScanTime,
                                              &Ctx->HavePtpScanTime);
        if (asi_ptp_encode_neutral(scan_time, ptp_report, sizeof(ptp_report),
                                   &report_len) == ASI_OK && report_len > 0u) {
            HID_XFER_PACKET npkt;
            RtlZeroMemory(&npkt, sizeof(npkt));
            npkt.reportBuffer    = ptp_report;
            npkt.reportBufferLen = (ULONG)report_len;
            npkt.reportId        = (UCHAR)ASI_PTP_REPORT_INPUT;
            (VOID)VhfReadReportSubmit(Ctx->TrackpadVhf, &npkt);
            submitted = TRUE;
        }
    }

    if (!should_emit) {
        return submitted;
    }

    scan_time = asi_ptp_advance_scan_time(raw_scan_time,
                                          &Ctx->LastPtpScanTime,
                                          &Ctx->HavePtpScanTime);

    if (asi_ptp_encode_input(&Ctx->TrackpadAxes, &ptp_frame, scan_time,
                             &feat, ptp_report, sizeof(ptp_report),
                             &report_len) == ASI_OK && report_len > 0u) {
        HID_XFER_PACKET pkt;
        RtlZeroMemory(&pkt, sizeof(pkt));
        pkt.reportBuffer    = ptp_report;
        pkt.reportBufferLen = (ULONG)report_len;
        pkt.reportId        = (UCHAR)ASI_PTP_REPORT_INPUT;
        (VOID)VhfReadReportSubmit(Ctx->TrackpadVhf, &pkt);
        submitted = TRUE;
    }

    return submitted;
}

static BOOLEAN AsiSubmitPtpFrame(PASI_DEVICE_CONTEXT Ctx,
                                 const uint8_t *Payload, size_t Length)
{
    asi_mt_frame_t mt_frame;
    asi_status_t st;

    if (!Ctx || !Payload || !Ctx->TrackpadRunning || !Ctx->TrackpadVhf) {
        return FALSE;
    }

    if (Ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP) {
        st = asi_mt_decode_mtp_frame(Payload, Length, &mt_frame);
    } else {
        st = asi_mt_decode_spi_frame(Payload, Length, &mt_frame);
    }
    if (st != ASI_OK) {
        return FALSE;
    }
    return AsiSubmitPtpDecodedFrame(Ctx, &mt_frame);
}

static VOID AsiSubmitMotionSample(PASI_DEVICE_CONTEXT Ctx,
                                  const uint8_t *Payload,
                                  size_t Length)
{
    asi_motion_sample_t sample;
    uint8_t accel_rep[ASI_MOTION_ACCEL_INPUT_REPORT_SIZE];
    uint8_t gyro_rep[ASI_MOTION_GYRO_INPUT_REPORT_SIZE];
    size_t accel_len = 0u;
    size_t gyro_len  = 0u;
    VHFHANDLE motion_vhf = NULL;
    BOOLEAN emit_accel = FALSE;
    BOOLEAN emit_gyro  = FALSE;
    KIRQL old_irql;

    if (!Ctx || !Payload || Length == 0u) {
        return;
    }

    KeAcquireSpinLock(&Ctx->MotionLock, &old_irql);
    if (asi_motion_decode_accel_sample(&Ctx->MotionState, Payload, Length, &sample) == ASI_OK) {
        if (sample.accel_valid &&
            asi_motion_should_report_accel(&Ctx->MotionState, sample.accel_mg) &&
            asi_motion_build_accel_input(&Ctx->MotionState, sample.accel_mg, true,
                                         ASI_SENSOR_EVENT_DATA_UPDATED,
                                         accel_rep, &accel_len) == ASI_OK &&
            accel_len == ASI_MOTION_ACCEL_INPUT_REPORT_SIZE) {
            emit_accel = TRUE;
        }
        if (sample.gyro_valid &&
            asi_motion_should_report_gyro(&Ctx->MotionState, sample.gyro_mdps) &&
            asi_motion_build_gyro_input(&Ctx->MotionState, sample.gyro_mdps, true,
                                        ASI_SENSOR_EVENT_DATA_UPDATED,
                                        gyro_rep, &gyro_len) == ASI_OK &&
            gyro_len == ASI_MOTION_GYRO_INPUT_REPORT_SIZE) {
            emit_gyro = TRUE;
        }
        Ctx->DcAccelReports++;
    }
    if (Ctx->MotionRunning && Ctx->MotionVhf) {
        motion_vhf = Ctx->MotionVhf;
    }
    KeReleaseSpinLock(&Ctx->MotionLock, old_irql);

    if (motion_vhf) {
        if (emit_accel) {
            HID_XFER_PACKET apkt;
            RtlZeroMemory(&apkt, sizeof(apkt));
            apkt.reportBuffer    = accel_rep;
            apkt.reportBufferLen = (ULONG)accel_len;
            apkt.reportId        = ASI_MOTION_ACCEL_REPORT_ID;
            (VOID)VhfReadReportSubmit(motion_vhf, &apkt);
        }
        if (emit_gyro) {
            HID_XFER_PACKET gpkt;
            RtlZeroMemory(&gpkt, sizeof(gpkt));
            gpkt.reportBuffer    = gyro_rep;
            gpkt.reportBufferLen = (ULONG)gyro_len;
            gpkt.reportId        = ASI_MOTION_GYRO_REPORT_ID;
            (VOID)VhfReadReportSubmit(motion_vhf, &gpkt);
        }
    }
}

static VOID AsiHandleStmReport(PASI_DEVICE_CONTEXT Ctx,
                               const uint8_t *Payload,
                               size_t Length)
{
    bool is_als = false;
    bool is_lid = false;
    bool lid_closed = false;
    uint32_t als_lux = 0u;
    KIRQL old_irql;

    if (!Ctx || !Payload || Length == 0u) {
        return;
    }
    if (asi_sensor_decode_stm_als_lid(Payload, Length,
                                      &is_als, &als_lux,
                                      &is_lid, &lid_closed) != ASI_OK) {
        return;
    }

    KeAcquireSpinLock(&Ctx->SensorLock, &old_irql);
    if (is_als) {
        Ctx->SpuAlsValid = (als_lux != ASI_SENSOR_VALUE_INVALID);
        Ctx->SpuAlsLux   = als_lux;
    }
    if (is_lid) {
        Ctx->SpuLidValid  = TRUE;
        Ctx->SpuLidClosed = lid_closed;
    }
    KeReleaseSpinLock(&Ctx->SensorLock, old_irql);
}

static VOID AsiEvalTrackpadForceTouchFromFrame(PASI_DEVICE_CONTEXT Ctx,
                                               const asi_mt_frame_t *Frame,
                                               ULONGLONG NowMs)
{
    uint16_t max_press = 0u;
    asi_actuator_cmd_t cmd;
    KIRQL old_irql;

    if (!Ctx || !Frame || !Ctx->ActuatorState.enabled || !Ctx->ActuatorState.auto_feedback) {
        return;
    }
    for (uint8_t i = 0u; i < Frame->count && i < ASI_APPLE_MT_MAX_CONTACTS; ++i) {
        if (Frame->contacts[i].confident && Frame->contacts[i].touch_major > max_press) {
            max_press = Frame->contacts[i].touch_major;
        }
    }

    KeAcquireSpinLock(&Ctx->ActuatorLock, &old_irql);
    if (asi_actuator_eval_pressure(&Ctx->ActuatorState, max_press,
                                   Frame->button, (uint64_t)NowMs, &cmd)) {
        (VOID)AsiSendActuatorMtpLocked(Ctx, &cmd);
    }
    KeReleaseSpinLock(&Ctx->ActuatorLock, old_irql);
}

/*
 * Dispatch a single validated real DockChannel-HID packet.
 * Caller holds DcLock at DISPATCH_LEVEL (zero blocking, zero KeStallExecutionProcessor).
 */
static VOID AsiDcHidDispatchPacketLocked(PASI_DEVICE_CONTEXT Ctx,
                                         const asi_real_dchid_pkt_t *Pkt,
                                         ULONGLONG NowMs)
{
    UCHAR sub_flags = Pkt->sub_flags;
    USHORT sub_len  = Pkt->sub_len;
    const uint8_t *pay = Pkt->payload;
    UCHAR iface_id  = Pkt->iface;

    if (Pkt->channel == ASI_REAL_DCHID_CH_CMD) {
        if (AsiDcTryApplyD9Dims(Ctx, Pkt)) {
            Ctx->TpDiagDirty = FALSE;
            AsiScheduleDiagRegPublish(Ctx);
        } else if (asi_dchid_is_real_led_ack(Pkt, Ctx->DcKbdIface)) {
            KIRQL old_irql;
            KeAcquireSpinLock(&Ctx->KbdLedLock, &old_irql);
            Ctx->DcLedAckPending  = FALSE;
            Ctx->DcLedLastRetcode = Pkt->retcode;
            if (Pkt->retcode == 0u) {
                Ctx->HwLedState        = Ctx->DcLedPendingMask;
                Ctx->HwLedKnown        = TRUE;
                Ctx->DcLedAckTimeouts  = 0u;
                Ctx->DcLedConsecErrors = 0u;
                Ctx->DcLedAckCount++;
            } else {
                Ctx->InputCapsLedErrors++;
                Ctx->DcLedConsecErrors++;
                Ctx->DcLedRetryAfterMs = NowMs + asi_real_dc_led_retry_backoff_ms(
                    (uint32_t)Ctx->DcLedConsecErrors,
                    ASI_DC_LED_RETRY_BACKOFF_MS,
                    ASI_DC_LED_RETRY_MAX_BACKOFF_MS);
            }
            (VOID)asi_dock_mtp_try_sync_led_locked(Ctx, NowMs, FALSE);
            KeReleaseSpinLock(&Ctx->KbdLedLock, old_irql);
            AsiScheduleDiagRegPublish(Ctx);
        } else if (asi_dchid_is_real_actuator_ack(Pkt, Ctx->DcActuatorIface)) {
            KIRQL old_irql;
            KeAcquireSpinLock(&Ctx->ActuatorLock, &old_irql);
            Ctx->ActuatorState.last_retcode = Pkt->retcode;
            if (Pkt->retcode == 0u) {
                Ctx->ActuatorState.ack_count++;
            } else {
                Ctx->ActuatorState.err_count++;
            }
            KeReleaseSpinLock(&Ctx->ActuatorLock, old_irql);
        }
        return;
    }

    if (Pkt->channel != ASI_REAL_DCHID_CH_REPORT ||
        ((sub_flags >> 6) & 0x3u) != 0u || sub_len < 2u || !pay) {
        return;
    }

    if (iface_id == Ctx->DcKbdIface && Ctx->KeyboardRunning) {
        ULONG raw_copy = (sub_len < sizeof(Ctx->LastKbdRaw))
                             ? (ULONG)sub_len
                             : (ULONG)sizeof(Ctx->LastKbdRaw);
        Ctx->LastKbdSubLen = (ULONG)sub_len;
        RtlZeroMemory(Ctx->LastKbdRaw, sizeof(Ctx->LastKbdRaw));
        RtlCopyMemory(Ctx->LastKbdRaw, pay, raw_copy);

        if (pay[0] == ASI_KBD_REPORT_ID && sub_len >= ASI_KBD_HID_REPORT_SIZE) {
            UCHAR krep[ASI_KBD_HID_REPORT_SIZE];
            UCHAR crep[ASI_CONSUMER_HID_REPORT_SIZE];

            if (asi_hid_kbd_translate(&Ctx->KbdState, pay,
                                      (size_t)sub_len, krep) == ASI_OK) {
                AsiHandleTranslatedKbdEvents(Ctx, krep, TRUE);

                if (asi_hid_kbd_build_consumer_report(&Ctx->KbdState, crep)) {
                    AsiSubmitConsumerReport(Ctx, crep);
                }
            }
        } else if (pay[0] == ASI_CONSUMER_REPORT_ID && sub_len >= 2u) {
            UCHAR crep[ASI_CONSUMER_HID_REPORT_SIZE];
            if (asi_hid_kbd_update_hw_consumer(&Ctx->KbdState, pay,
                                               (size_t)sub_len, crep)) {
                AsiSubmitConsumerReport(Ctx, crep);
            }
            Ctx->DcKbd52Count++;
            Ctx->DcKbdReports++;
        } else {
            Ctx->DcKbdOtherCount++;
        }
    } else if (iface_id == ASI_REAL_DCHID_IF_MT &&
               (Ctx->KeyboardRunning || Ctx->TrackpadRunning)) {
        BOOLEAN ptp_active = FALSE;
        if (Ctx->TrackpadRunning && Ctx->TrackpadVhf) {
            KIRQL old_irql;
            KeAcquireSpinLock(&Ctx->PtpFeatureLock, &old_irql);
            ptp_active = (Ctx->PtpFeatures.input_mode == ASI_PTP_INPUT_MODE_PTP ||
                          Ctx->PtpFeatures.mode_change_pending) ? TRUE : FALSE;
            KeReleaseSpinLock(&Ctx->PtpFeatureLock, old_irql);
        }

        if (pay[0] == ASI_MTP75_MOUSE_REPORT_ID && sub_len >= 4u) {
            if ((pay[1] & 0x07u) != 0u || pay[2] != 0u || pay[3] != 0u ||
                (sub_len >= 5u && pay[4] != 0u) ||
                (sub_len >= 6u && pay[5] != 0u)) {
                asi_hid_kbd_notify_external_activity(&Ctx->KbdState);
            }
            if (!ptp_active || !Ctx->Mtp75Seen) {
                UCHAR mrep[ASI_MTP75_MOUSE_REPORT_SIZE];
                RtlZeroMemory(mrep, sizeof(mrep));
                RtlCopyMemory(mrep, pay,
                              (sub_len >= sizeof(mrep)) ? sizeof(mrep) : (size_t)sub_len);
                mrep[1] &= 0x07u;
                Ctx->TpPrevButtons = mrep[1];
                AsiSubmitMouseReport(Ctx, mrep);
            }
        } else if (pay[0] == ASI_MTP75_REPORT_ID &&
                   sub_len >= ASI_MTP75_HEADER_SIZE) {
            Ctx->Mtp75Seen         = TRUE;
            Ctx->ActuatorTxEnabled = TRUE;
            if (!Ctx->TrackpadDimsFromD9 && !Ctx->D9DeferredSent) {
                if (AsiDcTrySendDeferredD9Locked(Ctx)) {
                    AsiScheduleDiagRegPublish(Ctx);
                }
            }
            if (ptp_active) {
                asi_mt_frame_t mt_frame;
                if (Ctx->Mtp75State.prev_buttons != 0u) {
                    UCHAR mrel[ASI_MTP75_MOUSE_REPORT_SIZE];
                    RtlZeroMemory(mrel, sizeof(mrel));
                    mrel[0] = ASI_MTP75_MOUSE_REPORT_ID;
                    AsiSubmitMouseReport(Ctx, mrel);
                }
                if (Ctx->Mtp75State.have_prev ||
                    Ctx->Mtp75State.prev_buttons != 0u ||
                    Ctx->Mtp75State.tap_release_pending) {
                    asi_mtp75_init(&Ctx->Mtp75State);
                    if (Ctx->TrackpadDims.valid) {
                        asi_mtp75_set_bounds(&Ctx->Mtp75State,
                                             Ctx->TrackpadDims.min_x, Ctx->TrackpadDims.max_x,
                                             Ctx->TrackpadDims.min_y, Ctx->TrackpadDims.max_y);
                    }
                    AsiSyncMtp75Telemetry(Ctx);
                }
                /* Single MTP 0x75 decode shared by Force Touch (opt-in) & 5-finger PTP */
                if (asi_mt_decode_mtp75_frame(pay, (size_t)sub_len, &mt_frame) == ASI_OK) {
                    AsiEvalTrackpadForceTouchFromFrame(Ctx, &mt_frame, NowMs);
                    if (AsiSubmitPtpDecodedFrame(Ctx, &mt_frame)) {
                        Ctx->DcPtpReports++;
                    }
                }
            } else {
                if (Ctx->ActuatorState.enabled && Ctx->ActuatorState.auto_feedback) {
                    asi_mt_frame_t mt_frame;
                    if (asi_mt_decode_mtp75_frame(pay, (size_t)sub_len, &mt_frame) == ASI_OK) {
                        AsiEvalTrackpadForceTouchFromFrame(Ctx, &mt_frame, NowMs);
                    }
                }
                if (Ctx->ContactsActive) {
                    KIRQL old_irql;
                    asi_mt_tracker_reset(&Ctx->MtTracker);
                    KeAcquireSpinLock(&Ctx->PtpFeatureLock, &old_irql);
                    Ctx->ContactsActive = FALSE;
                    KeReleaseSpinLock(&Ctx->PtpFeatureLock, old_irql);
                }
                {
                    asi_mtp75_output_t mtp_out;
                    if (asi_mtp75_process(&Ctx->Mtp75State, pay, (size_t)sub_len,
                                          (uint64_t)NowMs, &mtp_out) == ASI_OK) {
                        if (mtp_out.count > 0u ||
                            Ctx->Mtp75State.prev_active_cnt > 0u ||
                            Ctx->Mtp75State.prev_raw_click) {
                            asi_hid_kbd_notify_external_activity(&Ctx->KbdState);
                        }
                        for (uint8_t ri = 0u; ri < mtp_out.count; ++ri) {
                            AsiSubmitMouseReport(Ctx, mtp_out.reports[ri]);
                        }
                        AsiSyncMtp75Telemetry(Ctx);
                    }
                }
            }
        }
    } else if (iface_id == Ctx->DcActuatorIface) {
        uint8_t in_rep[ASI_ACTUATOR_MTP_INPUT_SIZE];
        size_t in_len = 0u;
        VHFHANDLE act_vhf = NULL;
        BOOLEAN emit_in = FALSE;
        KIRQL old_irql;

        KeAcquireSpinLock(&Ctx->ActuatorLock, &old_irql);
        if (asi_actuator_parse_rx_status(&Ctx->ActuatorState, pay, (size_t)sub_len) == ASI_OK &&
            Ctx->ActuatorRunning && Ctx->ActuatorVhf &&
            asi_actuator_build_input_report(&Ctx->ActuatorState, in_rep, &in_len) == ASI_OK) {
            act_vhf = Ctx->ActuatorVhf;
            emit_in = TRUE;
        }
        Ctx->DcActuatorReports++;
        KeReleaseSpinLock(&Ctx->ActuatorLock, old_irql);

        if (emit_in && act_vhf) {
            HID_XFER_PACKET apkt;
            RtlZeroMemory(&apkt, sizeof(apkt));
            apkt.reportBuffer    = in_rep;
            apkt.reportBufferLen = (ULONG)in_len;
            apkt.reportId        = ASI_ACTUATOR_REPORT_ID_INPUT;
            (VOID)VhfReadReportSubmit(act_vhf, &apkt);
        }
    } else if (iface_id == ASI_REAL_DCHID_IF_ACCEL) {
        AsiSubmitMotionSample(Ctx, pay, (size_t)sub_len);
    } else if (iface_id == ASI_REAL_DCHID_IF_STM) {
        AsiHandleStmReport(Ctx, pay, (size_t)sub_len);
    }
}

/*
 * Strictly non-blocking DockChannel-HID RX FIFO drain.
 * Caller holds DcLock at DISPATCH_LEVEL. Zero KeStallExecutionProcessor,
 * zero blind FIFO flushes on split packets.
 */
static VOID AsiDcHidDrainFifoLocked(PASI_DEVICE_CONTEXT Ctx)
{
    ULONG bytes_budget = ASI_DC_MAX_DRAIN_BYTES;
    ULONG pkt_budget   = 64u;
    BOOLEAN got_packet = FALSE;
    BOOLEAN rx_read_stalled = FALSE;
    BOOLEAN budget_hit = FALSE;
    ULONGLONG now_ms;
    UCHAR chunk[256];

    if (Ctx->MmioCount < 3u || !Ctx->Mmio[2].VirtBase) {
        return;
    }

    now_ms = AsiComputeTimeMs(Ctx);

    while (bytes_budget > 0u && pkt_budget > 0u) {
        ULONG avail = AsiDcRead32(Ctx, 2u, ASI_REAL_DC_DATA_RX_COUNT);
        ULONG want  = (bytes_budget < sizeof(chunk)) ? bytes_budget : (ULONG)sizeof(chunk);
        ULONG got;
        size_t off = 0u;

        if (avail == 0u || avail == 0xFFFFFFFFu) {
            break;
        }
        got = AsiDcReadAvailable(Ctx, chunk, want);
        if (got == 0u) {
            /* RX_COUNT reported bytes but RX8 valid bit was 0; avoid spin-requeue */
            rx_read_stalled = TRUE;
            break;
        }
        bytes_budget -= got;

        /* Always consume every byte already popped from hardware FIFO into chunk[]
         * (bounded to <= 256 bytes) so DcRxStream can NEVER lose a partial packet. */
        while (off < (size_t)got ||
               Ctx->DcRxStream.replay_pos < Ctx->DcRxStream.replay_len) {
            size_t consumed = 0u;
            asi_real_dchid_pkt_t pkt;
            const uint8_t *ptr = (off < (size_t)got) ? (chunk + off) : NULL;
            size_t rem_len     = (off < (size_t)got) ? ((size_t)got - off) : 0u;
            asi_status_t st = asi_real_dchid_rx_feed(
                &Ctx->DcRxStream, ptr, rem_len, &consumed, &pkt);
            off += consumed;

            if (st == ASI_COMPLETE) {
                if (pkt_budget > 0u) {
                    pkt_budget--;
                }
                Ctx->DcPacketsRx++;
                got_packet = TRUE;
                AsiDcHidDispatchPacketLocked(Ctx, &pkt, now_ms);
            } else if (st == ASI_ERR_EMPTY) {
                break;
            } else if (consumed == 0u) {
                break;
            }
        }
    }

    budget_hit = (bytes_budget == 0u || pkt_budget == 0u) ? TRUE : FALSE;

    if (got_packet) {
        BOOLEAN first_post_wake = !Ctx->PostWakeRxSeen;
        Ctx->PostWakeRxSeen = TRUE;
        Ctx->LastActivityMs = now_ms;
        if (Ctx->DcLedStubActive || first_post_wake) {
            BOOLEAN led_updated = FALSE;
            KIRQL led_irql;
            KeAcquireSpinLock(&Ctx->KbdLedLock, &led_irql);
            if (Ctx->DcLedStubActive) {
                Ctx->DcLedStubActive   = FALSE;
                Ctx->DcLedRetryAfterMs = 0ULL;
            }
            if (first_post_wake) {
                led_updated = asi_dock_mtp_try_sync_led_locked(Ctx, now_ms, FALSE);
            }
            KeReleaseSpinLock(&Ctx->KbdLedLock, led_irql);
            if (led_updated) {
                AsiScheduleDiagRegPublish(Ctx);
            }
        }
    }

    /* Re-arm DockChannel RX IRQ watermark synchronized with DIRQL ISR lock.
     * Re-read RX_COUNT after unmasking so bytes arriving during drain (or budget
     * exhaustion) immediately requeue the DPC with zero lost wakeups. */
    if (Ctx->IoActive && Ctx->DcPollActive && Ctx->IrqEnabled) {
        ULONG rx_thresh = (Ctx->DcRxStream.body_need > 0u ||
                           Ctx->DcRxStream.hdr_pos > 0u ||
                           Ctx->DcRxStream.replay_pos < Ctx->DcRxStream.replay_len)
                              ? 4u
                              : ASI_DC_RX_THRESH_IDLE;
        BOOLEAN need_requeue = FALSE;
        BOOLEAN use_irq_lock = (Ctx->Interrupt && Ctx->HasHwInterrupt) ? TRUE : FALSE;

        if (use_irq_lock) {
            WdfInterruptAcquireLock(Ctx->Interrupt);
        }
        if (Ctx->IoActive && Ctx->DcPollActive && Ctx->IrqEnabled) {
            ULONG rem_rx;
            AsiDcWrite32(Ctx, 1u, ASI_REAL_DC_CFG_RX_THRESH, rx_thresh);
            AsiDcWrite32(Ctx, 0u, ASI_REAL_DC_IRQ_FLAG, ASI_REAL_DC_IRQ_RX_BIT);
            AsiDcWrite32(Ctx, 0u, ASI_REAL_DC_IRQ_MASK, ASI_REAL_DC_IRQ_RX_BIT);
            rem_rx = AsiDcRead32(Ctx, 2u, ASI_REAL_DC_DATA_RX_COUNT);
            if (!rx_read_stalled &&
                (budget_hit || (rem_rx > 0u && rem_rx != 0xFFFFFFFFu))) {
                AsiDcWrite32(Ctx, 0u, ASI_REAL_DC_IRQ_MASK, 0u);
                need_requeue = TRUE;
            }
        }
        if (use_irq_lock) {
            WdfInterruptReleaseLock(Ctx->Interrupt);
        }
        if (need_requeue && Ctx->Interrupt && Ctx->HasHwInterrupt) {
            (VOID)WdfInterruptQueueDpcForIsr(Ctx->Interrupt);
        }
    }
}

/* ==========================================================================
 * VHF Lifecycle (Isolated PDOs: KeyboardVhf + TrackpadVhf + Optional SensorVhf)
 * ========================================================================== */

static VOID AsiVhfStopAll(PASI_DEVICE_CONTEXT Ctx)
{
    VHFHANDLE motion_vhf = NULL;
    VHFHANDLE actuator_vhf = NULL;
    VHFHANDLE sensor_vhf = NULL;
    VHFHANDLE mouse_vhf = NULL;
    VHFHANDLE tp_vhf = NULL;
    VHFHANDLE kbd_vhf = NULL;
    KIRQL old_irql;

    /* Detach handles under TransportLock + DcLock (non-paged helper!) so no
     * DPC, DISPATCH_LEVEL timer, or SPI workitem can race with VhfReadReportSubmit,
     * then call VhfDelete(..., TRUE) at PASSIVE_LEVEL outside all locks. */
    if (Ctx->TransportLock) {
        WdfWaitLockAcquire(Ctx->TransportLock, NULL);
    }
    KeAcquireSpinLock(&Ctx->DcLock, &old_irql);
    {
        KIRQL sub_irql;
        KeAcquireSpinLock(&Ctx->ActuatorLock, &sub_irql);
        actuator_vhf         = Ctx->ActuatorVhf;
        Ctx->ActuatorRunning = FALSE;
        Ctx->ActuatorVhf     = NULL;
        KeReleaseSpinLock(&Ctx->ActuatorLock, sub_irql);

        KeAcquireSpinLock(&Ctx->SensorLock, &sub_irql);
        sensor_vhf           = Ctx->SensorVhf;
        Ctx->SensorRunning   = FALSE;
        Ctx->SensorsEnabled  = FALSE;
        Ctx->SensorVhf       = NULL;
        KeReleaseSpinLock(&Ctx->SensorLock, sub_irql);

        KeAcquireSpinLock(&Ctx->MotionLock, &sub_irql);
        motion_vhf           = Ctx->MotionVhf;
        Ctx->MotionRunning   = FALSE;
        Ctx->MotionVhf       = NULL;
        KeReleaseSpinLock(&Ctx->MotionLock, sub_irql);
    }
    mouse_vhf            = Ctx->MouseVhf;
    tp_vhf               = Ctx->TrackpadVhf;
    kbd_vhf              = Ctx->KeyboardVhf;
    Ctx->MouseRunning    = FALSE;
    Ctx->TrackpadRunning = FALSE;
    Ctx->KeyboardRunning = FALSE;
    Ctx->MouseVhf        = NULL;
    Ctx->TrackpadVhf     = NULL;
    Ctx->KeyboardVhf     = NULL;
    KeReleaseSpinLock(&Ctx->DcLock, old_irql);
    if (Ctx->TransportLock) {
        WdfWaitLockRelease(Ctx->TransportLock);
    }

    if (motion_vhf) {
        VhfDelete(motion_vhf, TRUE);
    }
    if (actuator_vhf) {
        VhfDelete(actuator_vhf, TRUE);
    }
    if (sensor_vhf) {
        VhfDelete(sensor_vhf, TRUE);
    }
    if (mouse_vhf) {
        VhfDelete(mouse_vhf, TRUE);
    }
    if (tp_vhf) {
        VhfDelete(tp_vhf, TRUE);
    }
    if (kbd_vhf) {
        VhfDelete(kbd_vhf, TRUE);
    }
}

/* Non-paged lifecycle helpers for DcLock so PAGE-annotated ReleaseHardware never raises IRQL */
static VOID AsiQuiesceTransportLocked(PASI_DEVICE_CONTEXT Ctx,
                                      BOOLEAN EmitRelease,
                                      BOOLEAN FlushFifo,
                                      BOOLEAN ClearInit,
                                      BOOLEAN UseIrqLock)
{
    KIRQL old_irql;
    BOOLEAN led_off_sent = FALSE;

    KeAcquireSpinLock(&Ctx->DcLock, &old_irql);
    {
        KIRQL led_irql;
        ULONGLONG now_ms = AsiComputeTimeMs(Ctx);
        KeAcquireSpinLock(&Ctx->KbdLedLock, &led_irql);
        if (Ctx->LedTxEnabled && Ctx->PostWakeRxSeen &&
            Ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP &&
            (!Ctx->HwLedKnown || (Ctx->HwLedState & ASI_HID_LED_CAPS_LOCK) != 0u)) {
            led_off_sent = asi_dock_mtp_send_led(Ctx, 0u, now_ms, NULL);
        }
        Ctx->LedTxEnabled      = FALSE;
        Ctx->HwLedKnown        = FALSE;
        Ctx->HwLedState        = 0u;
        Ctx->DcLedAckPending   = FALSE;
        Ctx->DcLedStubActive   = FALSE;
        Ctx->DcLedConsecErrors = 0u;
        KeReleaseSpinLock(&Ctx->KbdLedLock, led_irql);
    }
    Ctx->ActuatorTxEnabled = FALSE;
    Ctx->PostWakeRxSeen    = FALSE;
    Ctx->IoActive          = FALSE;
    Ctx->DcPollActive      = FALSE;
    if (FlushFifo || ClearInit) {
        Ctx->Mtp75Seen = FALSE;
    }
    if (ClearInit) {
        Ctx->TransportInitialized = FALSE;
    }
    {
        BOOLEAN lock_irq = (UseIrqLock && Ctx->Interrupt && Ctx->HasHwInterrupt) ? TRUE : FALSE;
        if (lock_irq) {
            WdfInterruptAcquireLock(Ctx->Interrupt);
        }
        Ctx->IrqEnabled = FALSE;
        if (Ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP &&
            Ctx->MmioCount >= 1u && Ctx->Mmio[0].VirtBase) {
            AsiDcWrite32(Ctx, 0u, ASI_REAL_DC_IRQ_MASK, 0u);
            if (FlushFifo) {
                AsiDcFlushStaleFifo(Ctx);
            }
            AsiDcWrite32(Ctx, 0u, ASI_REAL_DC_IRQ_FLAG, 0xFFFFFFFFu);
        }
        if (lock_irq) {
            WdfInterruptReleaseLock(Ctx->Interrupt);
        }
    }
    AsiResetInputStates(Ctx, EmitRelease);
    KeReleaseSpinLock(&Ctx->DcLock, old_irql);

    if (led_off_sent) {
        AsiScheduleDiagRegPublish(Ctx);
    }
}

static VOID AsiActivateDockChannelD0Locked(PASI_DEVICE_CONTEXT Ctx)
{
    KIRQL old_irql;
    BOOLEAN lock_irq = (Ctx->Interrupt && Ctx->HasHwInterrupt) ? TRUE : FALSE;

    {
        KIRQL sens_irql;
        KeAcquireSpinLock(&Ctx->SensorLock, &sens_irql);
        Ctx->AlsLastPollMs   = 0ULL;
        Ctx->HingeLastPollMs = 0ULL;
        KeReleaseSpinLock(&Ctx->SensorLock, sens_irql);
    }

    KeAcquireSpinLock(&Ctx->DcLock, &old_irql);
    Ctx->IoActive       = FALSE;
    Ctx->DcPollActive   = FALSE;
    Ctx->PostWakeRxSeen = FALSE;
    AsiResetInputStates(Ctx, FALSE);

    if (lock_irq) {
        WdfInterruptAcquireLock(Ctx->Interrupt);
    }
    Ctx->IrqEnabled = FALSE;
    AsiDcWrite32(Ctx, 0u, ASI_REAL_DC_IRQ_MASK, 0u);
    AsiDcFlushStaleFifo(Ctx);
    AsiDcWrite32(Ctx, 0u, ASI_REAL_DC_IRQ_FLAG, 0xFFFFFFFFu);
    AsiDcWrite32(Ctx, 1u, ASI_REAL_DC_CFG_RX_THRESH, ASI_DC_RX_THRESH_IDLE);
    if (lock_irq) {
        WdfInterruptReleaseLock(Ctx->Interrupt);
    }

    Ctx->TransportInitialized = TRUE;
    Ctx->IoActive             = TRUE;
    Ctx->LastActivityMs       = AsiComputeTimeMs(Ctx);
    {
        KIRQL led_irql;
        KeAcquireSpinLock(&Ctx->KbdLedLock, &led_irql);
        Ctx->LedTxEnabled      = (!Ctx->DisableLedTx) ? TRUE : FALSE;
        /* Hardware default at D0 boot/wake is Caps Lock LED OFF; defer any post-wake
         * LED TX until PostWakeRxSeen proves MTP IOP is awake and streaming RX. */
        Ctx->HwLedKnown        = TRUE;
        Ctx->HwLedState        = 0u;
        Ctx->DcLedPendingMask  = 0u;
        Ctx->DcLedAckPending   = FALSE;
        Ctx->DcLedRetryAfterMs = 0ULL;
        Ctx->DcLedConsecErrors = 0u;
        Ctx->DcLedAckTimeouts  = 0u;
        Ctx->DcLedStubActive   = FALSE;
        KeReleaseSpinLock(&Ctx->KbdLedLock, led_irql);
    }
    /* Keep actuator TX gated off until a live 0x75 multi-touch report arrives
     * so we never TX to an uninitialized actuator/MT interface when mt=1(rdy=0). */
    Ctx->ActuatorTxEnabled    = Ctx->Mtp75Seen;
    asi_d9_calib_on_d0_entry(&Ctx->D9Calib);
    Ctx->D9DeferredSent       = Ctx->D9Calib.deferred_sent ? TRUE : FALSE;
    Ctx->DcPollActive         = TRUE;
    if (Ctx->PollTimer) {
        (VOID)WdfTimerStart(Ctx->PollTimer,
                            WDF_REL_TIMEOUT_IN_MS(ASI_DC_POLL_ACTIVE_MS));
    }
    KeReleaseSpinLock(&Ctx->DcLock, old_irql);

    AsiScheduleDiagRegPublish(Ctx);
}

static VOID AsiEnableDockChannelIrqLocked(PASI_DEVICE_CONTEXT Ctx)
{
    KIRQL old_irql;
    BOOLEAN need_requeue = FALSE;

    KeAcquireSpinLock(&Ctx->DcLock, &old_irql);
    if (Ctx->Interrupt && Ctx->HasHwInterrupt) {
        WdfInterruptAcquireLock(Ctx->Interrupt);
        Ctx->IrqEnabled = TRUE;
        if (Ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP &&
            Ctx->IoActive && Ctx->DcPollActive) {
            ULONG rem_rx;
            AsiDcWrite32(Ctx, 1u, ASI_REAL_DC_CFG_RX_THRESH, ASI_DC_RX_THRESH_IDLE);
            AsiDcWrite32(Ctx, 0u, ASI_REAL_DC_IRQ_FLAG, ASI_REAL_DC_IRQ_RX_BIT);
            AsiDcWrite32(Ctx, 0u, ASI_REAL_DC_IRQ_MASK, ASI_REAL_DC_IRQ_RX_BIT);
            rem_rx = AsiDcRead32(Ctx, 2u, ASI_REAL_DC_DATA_RX_COUNT);
            if (rem_rx > 0u && rem_rx != 0xFFFFFFFFu) {
                AsiDcWrite32(Ctx, 0u, ASI_REAL_DC_IRQ_MASK, 0u);
                need_requeue = TRUE;
            }
        }
        WdfInterruptReleaseLock(Ctx->Interrupt);
        if (need_requeue) {
            (VOID)WdfInterruptQueueDpcForIsr(Ctx->Interrupt);
        }
    }
    KeReleaseSpinLock(&Ctx->DcLock, old_irql);
}

static NTSTATUS AsiVhfStartAll(PASI_DEVICE_CONTEXT Ctx)
{
    VHF_CONFIG cfg;
    NTSTATUS status;
    size_t core_desc_len = 0u;
    size_t ptp_desc_len = 0u;
    const uint8_t *core_desc = (Ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP)
                                   ? asi_hid_mtp_core_get_descriptor(&core_desc_len)
                                   : asi_hid_spi_core_get_descriptor(&core_desc_len);
    USHORT pid = (Ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP)
                     ? ASI_PTP_PRODUCT_ID_MTP
                     : ASI_PTP_PRODUCT_ID_SPI;

    /* 1. Core Keyboard VHF PDO (MTP: 3-TLC Kbd/Consumer/Fallback Mouse; SPI: Kbd).
     *    NEVER bundles Sensor TLC 4 so WUDFRd never shares a PDO with Keyboard/Trackpad! */
    if (!Ctx->KeyboardVhf) {
        VHF_CONFIG_INIT(&cfg, WdfDeviceWdmGetDeviceObject(Ctx->Device),
                        (USHORT)core_desc_len, (PUCHAR)core_desc);
        cfg.VhfClientContext                = Ctx;
        cfg.EvtVhfAsyncOperationWriteReport = AsiKbdVhfWriteReport;
        cfg.VendorID      = ASI_PTP_VENDOR_ID;
        cfg.ProductID     = pid;
        cfg.VersionNumber = ASI_PTP_VERSION_NUMBER;

        status = VhfCreate(&cfg, &Ctx->KeyboardVhf);
        if (!NT_SUCCESS(status)) {
            Ctx->KeyboardVhf = NULL;
            return status;
        }
        status = VhfStart(Ctx->KeyboardVhf);
        if (!NT_SUCCESS(status)) {
            AsiVhfStopAll(Ctx);
            return status;
        }
        Ctx->KeyboardRunning = TRUE;
        if (Ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP) {
            Ctx->MouseRunning = TRUE;
        }
    }

    /* 2. Windows 11 5-Finger Precision Touchpad VHF PDO (BOTH SPI-HID and DockChannel MTP).
     *    On DockChannel MTP (APPL0004), if TrackpadVhf creation/start fails for any reason,
     *    clean up TrackpadVhf only and automatically fall back to Mouse TLC (0x02) on KeyboardVhf! */
    if (!Ctx->TrackpadVhf) {
        asi_status_t st = asi_ptp_build_descriptor(
            &Ctx->TrackpadAxes, Ctx->PtpDescriptor,
            sizeof(Ctx->PtpDescriptor), &ptp_desc_len);
        if (st != ASI_OK) {
            if (Ctx->TransportKind != ASI_TRANSPORT_DOCKCHANNEL_MTP) {
                AsiVhfStopAll(Ctx);
                return AsiStatusToNt(st);
            }
        } else {
            VHF_CONFIG_INIT(&cfg, WdfDeviceWdmGetDeviceObject(Ctx->Device),
                            (USHORT)ptp_desc_len, Ctx->PtpDescriptor);
            cfg.VhfClientContext               = Ctx;
            cfg.EvtVhfAsyncOperationGetFeature = AsiPtpVhfGetFeature;
            cfg.EvtVhfAsyncOperationSetFeature = AsiPtpVhfSetFeature;
            cfg.VendorID      = ASI_PTP_VENDOR_ID;
            cfg.ProductID     = (USHORT)(pid + 1u);
            cfg.VersionNumber = ASI_PTP_VERSION_NUMBER;

            status = VhfCreate(&cfg, &Ctx->TrackpadVhf);
            if (!NT_SUCCESS(status)) {
                Ctx->TrackpadVhf = NULL;
                if (Ctx->TransportKind != ASI_TRANSPORT_DOCKCHANNEL_MTP) {
                    AsiVhfStopAll(Ctx);
                    return status;
                }
            } else {
                status = VhfStart(Ctx->TrackpadVhf);
                if (!NT_SUCCESS(status)) {
                    VHFHANDLE failed_tp = Ctx->TrackpadVhf;
                    Ctx->TrackpadVhf     = NULL;
                    Ctx->TrackpadRunning = FALSE;
                    VhfDelete(failed_tp, TRUE);
                    if (Ctx->TransportKind != ASI_TRANSPORT_DOCKCHANNEL_MTP) {
                        AsiVhfStopAll(Ctx);
                        return status;
                    }
                } else {
                    Ctx->TrackpadRunning = TRUE;
                }
            }
        }
    }

    /* 3. Separate optional HID Sensor VHF PDO (Usage Page 0x20, Usage 0x01):
     *    Created ONLY if EL2 Sensor MMIO is live AND at least one sensor (Hinge or
     *    non-0xFFFFFFFF ALS) is actually present. Unavailable ALS (0xFFFFFFFF) is
     *    omitted from the descriptor so SensorsHid.dll / WUDFRd never sees dead sensors
     *    and never shares a VHF PDO with Keyboard or Trackpad. Strictly non-fatal. */
    Ctx->SensorsEnabled = FALSE;
    Ctx->SensorRunning  = FALSE;
    if (!Ctx->SensorVhf && Ctx->SensorMmioValid &&
        Ctx->ActiveSensorMask != ASI_SENSOR_MASK_NONE) {
        size_t sensor_desc_len = 0u;
        const uint8_t *sensor_desc =
            asi_hid_sensor_get_descriptor(Ctx->ActiveSensorMask, &sensor_desc_len);
        BOOLEAN desc_ok = FALSE;

        if (sensor_desc != NULL && sensor_desc_len > 0u) {
            HIDP_DEVICE_DESC desc_info;
            NTSTATUS parse_st;

            RtlZeroMemory(&desc_info, sizeof(desc_info));
            parse_st = HidP_GetCollectionDescription(
                (PHIDP_REPORT_DESCRIPTOR)sensor_desc,
                (ULONG)sensor_desc_len,
                NonPagedPoolNx,
                &desc_info);
            if (parse_st == HIDP_STATUS_SUCCESS || parse_st == STATUS_SUCCESS) {
                if (desc_info.CollectionDescLength > 0u) {
                    desc_ok = TRUE;
                }
                HidP_FreeCollectionDescription(&desc_info);
            }
        }

        if (desc_ok) {
            VHF_CONFIG_INIT(&cfg, WdfDeviceWdmGetDeviceObject(Ctx->Device),
                            (USHORT)sensor_desc_len, (PUCHAR)sensor_desc);
            cfg.VhfClientContext                   = Ctx;
            cfg.EvtVhfAsyncOperationGetFeature     = AsiSensorVhfGetFeature;
            cfg.EvtVhfAsyncOperationSetFeature     = AsiSensorVhfSetFeature;
            cfg.EvtVhfAsyncOperationGetInputReport = AsiSensorVhfGetInputReport;
            cfg.VendorID      = ASI_PTP_VENDOR_ID;
            cfg.ProductID     = (USHORT)(pid + 2u);
            cfg.VersionNumber = ASI_PTP_VERSION_NUMBER;

            status = VhfCreate(&cfg, &Ctx->SensorVhf);
            if (NT_SUCCESS(status)) {
                status = VhfStart(Ctx->SensorVhf);
                if (NT_SUCCESS(status)) {
                    Ctx->SensorRunning  = TRUE;
                    Ctx->SensorsEnabled = TRUE;
                } else {
                    VHFHANDLE failed_sens = Ctx->SensorVhf;
                    Ctx->SensorVhf = NULL;
                    VhfDelete(failed_sens, TRUE);
                }
            } else {
                Ctx->SensorVhf = NULL;
            }
        }
    }

    /* 4. Optional Force Touch / Taptic Engine Actuator VHF PDO (UP 0x0E, IDs 0x3F/0x53/0x54).
     *    Isolated PDO so Simple Haptics HID consumers never share a collection with Kbd/PTP. */
    Ctx->ActuatorRunning = FALSE;
    if (!Ctx->ActuatorVhf) {
        size_t act_desc_len = 0u;
        const uint8_t *act_desc = asi_hid_actuator_get_descriptor(&act_desc_len);
        if (act_desc != NULL && act_desc_len > 0u) {
            VHF_CONFIG_INIT(&cfg, WdfDeviceWdmGetDeviceObject(Ctx->Device),
                            (USHORT)act_desc_len, (PUCHAR)act_desc);
            cfg.VhfClientContext                   = Ctx;
            cfg.EvtVhfAsyncOperationWriteReport    = AsiActuatorVhfWriteReport;
            cfg.EvtVhfAsyncOperationGetFeature     = AsiActuatorVhfGetFeature;
            cfg.EvtVhfAsyncOperationSetFeature     = AsiActuatorVhfSetFeature;
            cfg.EvtVhfAsyncOperationGetInputReport = AsiActuatorVhfGetInputReport;
            cfg.VendorID      = ASI_PTP_VENDOR_ID;
            cfg.ProductID     = (USHORT)(pid + 3u);
            cfg.VersionNumber = ASI_PTP_VERSION_NUMBER;

            status = VhfCreate(&cfg, &Ctx->ActuatorVhf);
            if (NT_SUCCESS(status)) {
                status = VhfStart(Ctx->ActuatorVhf);
                if (NT_SUCCESS(status)) {
                    Ctx->ActuatorRunning = TRUE;
                } else {
                    VHFHANDLE failed_act = Ctx->ActuatorVhf;
                    Ctx->ActuatorVhf = NULL;
                    VhfDelete(failed_act, TRUE);
                }
            } else {
                Ctx->ActuatorVhf = NULL;
            }
        }
    }

    /* 5. Optional Accelerometer 3D & Gyrometer 3D HID Motion Sensor VHF PDO
     *    (UP 0x20, IDs 0x12 & 0x13) alongside ALS (0x10) & Hinge (0x11). */
    Ctx->MotionRunning    = FALSE;
    Ctx->ActiveMotionMask = ASI_MOTION_MASK_NONE;
    if (!Ctx->MotionVhf && Ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP) {
        size_t mot_desc_len = 0u;
        const uint8_t *mot_desc =
            asi_hid_motion_get_descriptor(ASI_MOTION_MASK_ALL, &mot_desc_len);
        if (mot_desc != NULL && mot_desc_len > 0u) {
            VHF_CONFIG_INIT(&cfg, WdfDeviceWdmGetDeviceObject(Ctx->Device),
                            (USHORT)mot_desc_len, (PUCHAR)mot_desc);
            cfg.VhfClientContext                   = Ctx;
            cfg.EvtVhfAsyncOperationGetFeature     = AsiMotionVhfGetFeature;
            cfg.EvtVhfAsyncOperationSetFeature     = AsiMotionVhfSetFeature;
            cfg.EvtVhfAsyncOperationGetInputReport = AsiMotionVhfGetInputReport;
            cfg.VendorID      = ASI_PTP_VENDOR_ID;
            cfg.ProductID     = (USHORT)(pid + 4u);
            cfg.VersionNumber = ASI_PTP_VERSION_NUMBER;

            status = VhfCreate(&cfg, &Ctx->MotionVhf);
            if (NT_SUCCESS(status)) {
                status = VhfStart(Ctx->MotionVhf);
                if (NT_SUCCESS(status)) {
                    Ctx->MotionRunning    = TRUE;
                    Ctx->ActiveMotionMask = ASI_MOTION_MASK_ALL;
                } else {
                    VHFHANDLE failed_mot = Ctx->MotionVhf;
                    Ctx->MotionVhf = NULL;
                    VhfDelete(failed_mot, TRUE);
                }
            } else {
                Ctx->MotionVhf = NULL;
            }
        }
    }

    return STATUS_SUCCESS;
}

/* ==========================================================================
 * RX Event Dispatch (Transport -> HID Keyboard / PTP Trackpad -> VHF)
 * ========================================================================== */

static VOID AsiDispatchRxEvent(PASI_DEVICE_CONTEXT Ctx, const asi_rx_event_t *Ev)
{
    if (Ev->subdev == ASI_SUBDEV_KEYBOARD && Ctx->KeyboardRunning && Ctx->KeyboardVhf) {
        UCHAR kbd_report[ASI_KBD_HID_REPORT_SIZE];
        LONG bl_delta = 0;
        KIRQL old_irql;
        KeAcquireSpinLock(&Ctx->DcLock, &old_irql);
        if (asi_hid_kbd_translate(&Ctx->KbdState, Ev->payload, Ev->length,
                                  kbd_report) == ASI_OK) {
            AsiHandleTranslatedKbdEvents(Ctx, kbd_report, FALSE);
            if (Ctx->IoActive && Ctx->PollTimer &&
                asi_hid_kbd_backlight_repeat_active(&Ctx->KbdState)) {
                (VOID)WdfTimerStart(Ctx->PollTimer,
                                    WDF_REL_TIMEOUT_IN_MS(ASI_KBD_BL_REPEAT_POLL_MS));
            }
        }
        bl_delta = Ctx->PendingKbdBlDelta;
        Ctx->PendingKbdBlDelta = 0;
        KeReleaseSpinLock(&Ctx->DcLock, old_irql);
        if (bl_delta != 0) {
            AsiFlushPendingKbdBacklight(Ctx, bl_delta);
        }
        return;
    }

    if (Ev->subdev == ASI_SUBDEV_TRACKPAD && Ctx->TrackpadRunning && Ctx->TrackpadVhf) {
        (VOID)AsiSubmitPtpFrame(Ctx, Ev->payload, Ev->length);
        return;
    }

    if (Ev->subdev == ASI_SUBDEV_ACTUATOR) {
        uint8_t in_rep[ASI_ACTUATOR_MTP_INPUT_SIZE];
        size_t in_len = 0u;
        VHFHANDLE act_vhf = NULL;
        BOOLEAN emit_in = FALSE;
        KIRQL old_irql;

        KeAcquireSpinLock(&Ctx->ActuatorLock, &old_irql);
        if (asi_actuator_parse_rx_status(&Ctx->ActuatorState, Ev->payload, Ev->length) == ASI_OK &&
            Ctx->ActuatorRunning && Ctx->ActuatorVhf &&
            asi_actuator_build_input_report(&Ctx->ActuatorState, in_rep, &in_len) == ASI_OK) {
            act_vhf = Ctx->ActuatorVhf;
            emit_in = TRUE;
        }
        KeReleaseSpinLock(&Ctx->ActuatorLock, old_irql);

        if (emit_in && act_vhf) {
            HID_XFER_PACKET apkt;
            RtlZeroMemory(&apkt, sizeof(apkt));
            apkt.reportBuffer    = in_rep;
            apkt.reportBufferLen = (ULONG)in_len;
            apkt.reportId        = ASI_ACTUATOR_REPORT_ID_INPUT;
            (VOID)VhfReadReportSubmit(act_vhf, &apkt);
        }
        return;
    }

    if (Ev->subdev == ASI_SUBDEV_ACCEL) {
        AsiSubmitMotionSample(Ctx, Ev->payload, Ev->length);
        return;
    }

    if (Ev->subdev == ASI_SUBDEV_STM) {
        AsiHandleStmReport(Ctx, Ev->payload, Ev->length);
    }
}

/* ==========================================================================
 * Interrupt DIRQL ISR, DISPATCH_LEVEL DPC (DockChannel MTP), & SPI WorkItem
 * ========================================================================== */

static BOOLEAN AsiGlobeTapReleaseDue(PASI_DEVICE_CONTEXT Ctx, ULONGLONG NowMs)
{
    ULONGLONG start_ms = Ctx->GlobeTapReleaseDeadlineMs - ASI_GLOBE_TAP_RELEASE_MS;
    return ((ULONGLONG)(NowMs - start_ms) >= ASI_GLOBE_TAP_RELEASE_MS) ? TRUE : FALSE;
}

BOOLEAN AsiEvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PASI_DEVICE_CONTEXT ctx = AsiGetDeviceContext(WdfInterruptGetDevice(Interrupt));
    uint32_t irq_status = 0u;

    UNREFERENCED_PARAMETER(MessageID);

    if (ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP) {
        ULONG flags;
        ULONG rx_cnt;
        if (!ctx->IrqEnabled) {
            return FALSE;
        }
        flags  = AsiDcRead32(ctx, 0u, ASI_REAL_DC_IRQ_FLAG);
        rx_cnt = AsiDcRead32(ctx, 2u, ASI_REAL_DC_DATA_RX_COUNT);
        if ((flags & ASI_REAL_DC_IRQ_RX_BIT) == 0u &&
            (rx_cnt == 0u || rx_cnt == 0xFFFFFFFFu)) {
            return FALSE;
        }
        AsiDcWrite32(ctx, 0u, ASI_REAL_DC_IRQ_MASK, 0u);
        if (flags != 0u) {
            AsiDcWrite32(ctx, 0u, ASI_REAL_DC_IRQ_FLAG, flags);
        }
        (VOID)WdfInterruptQueueDpcForIsr(Interrupt);
        return TRUE;
    }

    if (asi_transport_ack_irq(&ctx->Transport, &irq_status) != ASI_OK) {
        return FALSE;
    }
    (VOID)WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID AsiEvtInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    PASI_DEVICE_CONTEXT ctx = AsiGetDeviceContext((WDFDEVICE)AssociatedObject);

    UNREFERENCED_PARAMETER(Interrupt);

    if (ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP) {
        KIRQL old_irql;
        LONG bl_delta = 0;
        KeAcquireSpinLock(&ctx->DcLock, &old_irql);
        if (ctx->IoActive && ctx->DcPollActive) {
            BOOLEAN had_tap    = ctx->Mtp75State.tap_release_pending ? TRUE : FALSE;
            BOOLEAN had_bl_rep = asi_hid_kbd_backlight_repeat_active(&ctx->KbdState) ? TRUE : FALSE;

            AsiDcHidDrainFifoLocked(ctx);

            if (ctx->GlobeTapReleasePending &&
                AsiGlobeTapReleaseDue(ctx, AsiComputeTimeMs(ctx))) {
                NTSTATUS st;
                ctx->GlobeTapReleasePending = FALSE;
                st = AsiSubmitKbdReport(ctx, ctx->GlobeTapReleaseReport);
                ctx->LastKbdVhfStatus = st;
                ctx->DcKbd01Count++;
                ctx->DcKbdReports++;
            }

            /* Only arm PollTimer on rising edge so high-rate trackpad DPCs never
             * continually push back a pending tap or Globe release deadline. */
            if (ctx->PollTimer) {
                if (ctx->Mtp75State.tap_release_pending && !had_tap) {
                    (VOID)WdfTimerStart(ctx->PollTimer,
                                        WDF_REL_TIMEOUT_IN_MS(ASI_DC_POLL_ACTIVE_MS));
                } else if (asi_hid_kbd_backlight_repeat_active(&ctx->KbdState) && !had_bl_rep) {
                    (VOID)WdfTimerStart(ctx->PollTimer,
                                        WDF_REL_TIMEOUT_IN_MS(ASI_KBD_BL_REPEAT_POLL_MS));
                }
            }
        }
        bl_delta = ctx->PendingKbdBlDelta;
        ctx->PendingKbdBlDelta = 0;
        KeReleaseSpinLock(&ctx->DcLock, old_irql);
        if (bl_delta != 0) {
            AsiFlushPendingKbdBacklight(ctx, bl_delta);
        }
        return;
    }

    if (ctx->SpiIrqWorkItem) {
        WdfWorkItemEnqueue(ctx->SpiIrqWorkItem);
    }
}

VOID AsiEvtSpiIrqWorkItem(WDFWORKITEM WorkItem)
{
    PASI_DEVICE_CONTEXT ctx = AsiGetDeviceContext((WDFDEVICE)WdfWorkItemGetParentObject(WorkItem));
    ULONG budget = 32u;

    WdfWaitLockAcquire(ctx->TransportLock, NULL);
    if (!ctx->IoActive || ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP) {
        WdfWaitLockRelease(ctx->TransportLock);
        return;
    }

    while (budget-- > 0u) {
        asi_status_t st = asi_transport_poll_rx(&ctx->Transport, &ctx->RxScratch);
        if (st == ASI_COMPLETE) {
            ctx->SpiConsecErrors = 0u;
            AsiDispatchRxEvent(ctx, &ctx->RxScratch);
        } else if (st == ASI_OK) {
            ctx->SpiConsecErrors = 0u;
        } else if (st == ASI_ERR_EMPTY) {
            break;
        } else if (st == ASI_ERR_TIMEOUT || st == ASI_ERR_NO_HW) {
            ctx->SpiConsecErrors++;
            if (ctx->SpiConsecErrors >= ASI_SPI_MAX_CONSEC_ERRORS) {
                ctx->SpiConsecErrors = 0u;
                (void)asi_transport_reset(&ctx->Transport);
            }
            break;
        } else {
            /* Consecutive CRC / sequence / protocol errors trigger transport reset */
            ctx->SpiConsecErrors++;
            if (ctx->SpiConsecErrors >= ASI_SPI_MAX_CONSEC_ERRORS) {
                ctx->SpiConsecErrors = 0u;
                (void)asi_transport_reset(&ctx->Transport);
                break;
            }
        }
    }

    WdfWaitLockRelease(ctx->TransportLock);
}

static VOID AsiPollSensors(PASI_DEVICE_CONTEXT Ctx, ULONGLONG NowMs)
{
    ULONG als_interval;
    ULONG hinge_interval;
    uint32_t sensor_mask;
    VHFHANDLE sensor_vhf = NULL;
    BOOLEAN poll_als = FALSE;
    BOOLEAN poll_hinge = FALSE;
    KIRQL old_irql;

    if (!Ctx || !Ctx->IoActive) {
        return;
    }

    KeAcquireSpinLock(&Ctx->SensorLock, &old_irql);
    if (!Ctx->SensorRunning || !Ctx->SensorVhf ||
        !Ctx->SensorsEnabled || !Ctx->SensorMmioValid || !Ctx->SensorMmioVa) {
        KeReleaseSpinLock(&Ctx->SensorLock, old_irql);
        return;
    }
    sensor_vhf     = Ctx->SensorVhf;
    sensor_mask    = Ctx->ActiveSensorMask;
    als_interval   = Ctx->SensorState.als_report_interval_ms;
    hinge_interval = Ctx->SensorState.hinge_report_interval_ms;
    if (als_interval < ASI_SENSOR_MIN_REPORT_INTERVAL_MS) {
        als_interval = ASI_SENSOR_MIN_REPORT_INTERVAL_MS;
    }
    if (hinge_interval < ASI_SENSOR_MIN_REPORT_INTERVAL_MS) {
        hinge_interval = ASI_SENSOR_MIN_REPORT_INTERVAL_MS;
    }
    if ((sensor_mask & ASI_SENSOR_MASK_ALS) != 0u &&
        (Ctx->AlsLastPollMs == 0ULL ||
         (NowMs >= Ctx->AlsLastPollMs &&
          (NowMs - Ctx->AlsLastPollMs) >= (ULONGLONG)als_interval))) {
        Ctx->AlsLastPollMs = NowMs;
        poll_als = TRUE;
    }
    if ((sensor_mask & ASI_SENSOR_MASK_HINGE) != 0u &&
        (Ctx->HingeLastPollMs == 0ULL ||
         (NowMs >= Ctx->HingeLastPollMs &&
          (NowMs - Ctx->HingeLastPollMs) >= (ULONGLONG)hinge_interval))) {
        Ctx->HingeLastPollMs = NowMs;
        poll_hinge = TRUE;
    }
    KeReleaseSpinLock(&Ctx->SensorLock, old_irql);

    if (sensor_mask == ASI_SENSOR_MASK_NONE || (!poll_als && !poll_hinge)) {
        return;
    }

    /* Ambient Light Sensor (Report ID 0x10) — only if exposed in standalone SensorVhf */
    if (poll_als) {
        uint8_t als_rep[ASI_SENSOR_ALS_INPUT_REPORT_SIZE];
        size_t als_len = 0u;
        BOOLEAN submit = FALSE;

        KeAcquireSpinLock(&Ctx->SensorLock, &old_irql);
        if (Ctx->SensorRunning && Ctx->SensorVhf == sensor_vhf &&
            Ctx->SensorMmioValid && Ctx->SensorMmioVa) {
            uint32_t raw_lux = AsiReadEl2SensorReg(Ctx, APPLE_EL2_SENSOR_OFF_ALS_LUX);
            if (asi_sensor_should_report_als(&Ctx->SensorState, raw_lux)) {
                uint8_t ev = (raw_lux == ASI_SENSOR_VALUE_INVALID)
                                 ? ASI_SENSOR_EVENT_STATE_CHANGED
                                 : ASI_SENSOR_EVENT_DATA_UPDATED;
                if (asi_sensor_build_als_input(&Ctx->SensorState, raw_lux, ev,
                                               als_rep, &als_len) == ASI_OK &&
                    als_len == ASI_SENSOR_ALS_INPUT_REPORT_SIZE) {
                    submit = TRUE;
                }
            }
        }
        KeReleaseSpinLock(&Ctx->SensorLock, old_irql);

        if (submit) {
            HID_XFER_PACKET pkt;
            RtlZeroMemory(&pkt, sizeof(pkt));
            pkt.reportBuffer    = als_rep;
            pkt.reportBufferLen = (ULONG)als_len;
            pkt.reportId        = ASI_SENSOR_ALS_REPORT_ID;
            (VOID)VhfReadReportSubmit(sensor_vhf, &pkt);
            Ctx->SensorAlsReports++;
        }
    }

    /* Hinge Angle Sensor (Report ID 0x11) — only if exposed in standalone SensorVhf */
    if (poll_hinge) {
        uint8_t hinge_rep[ASI_SENSOR_ALS_INPUT_REPORT_SIZE];
        size_t hinge_len = 0u;
        size_t max_in_len = asi_sensor_input_report_max_size(sensor_mask);
        BOOLEAN submit = FALSE;

        RtlZeroMemory(hinge_rep, sizeof(hinge_rep));
        KeAcquireSpinLock(&Ctx->SensorLock, &old_irql);
        if (Ctx->SensorRunning && Ctx->SensorVhf == sensor_vhf &&
            Ctx->SensorMmioValid && Ctx->SensorMmioVa) {
            uint32_t raw_ddeg = AsiReadEl2SensorReg(Ctx, APPLE_EL2_SENSOR_OFF_HINGE_DDEG);
            if (asi_sensor_should_report_hinge(&Ctx->SensorState, raw_ddeg)) {
                uint8_t ev = (raw_ddeg == ASI_SENSOR_VALUE_INVALID)
                                 ? ASI_SENSOR_EVENT_STATE_CHANGED
                                 : ASI_SENSOR_EVENT_DATA_UPDATED;
                if (asi_sensor_build_hinge_input(&Ctx->SensorState, raw_ddeg, ev,
                                                 hinge_rep, &hinge_len) == ASI_OK &&
                    hinge_len == ASI_SENSOR_HINGE_INPUT_REPORT_SIZE) {
                    submit = TRUE;
                }
            }
        }
        KeReleaseSpinLock(&Ctx->SensorLock, old_irql);

        if (submit) {
            HID_XFER_PACKET pkt;
            size_t xfer_len = (max_in_len >= hinge_len && max_in_len <= sizeof(hinge_rep))
                                  ? max_in_len
                                  : hinge_len;
            RtlZeroMemory(&pkt, sizeof(pkt));
            pkt.reportBuffer    = hinge_rep;
            pkt.reportBufferLen = (ULONG)xfer_len;
            pkt.reportId        = ASI_SENSOR_HINGE_REPORT_ID;
            (VOID)VhfReadReportSubmit(sensor_vhf, &pkt);
            Ctx->SensorHingeReports++;
        }
    }
}

VOID AsiEvtPollTimer(WDFTIMER Timer)
{
    PASI_DEVICE_CONTEXT ctx = AsiGetDeviceContext(WdfTimerGetParentObject(Timer));
    ULONGLONG now_ms;
    ULONG next_ms;
    UCHAR tap_rep[ASI_MTP75_MOUSE_REPORT_SIZE];
    LONG bl_delta = 0;
    BOOLEAN poll_sensors = FALSE;
    KIRQL old_irql;

    /* Runs at DISPATCH_LEVEL (WdfExecutionLevelDispatch) so DockChannel MTP
     * trackpad/keyboard polling is NEVER starved by PASSIVE_LEVEL system worker
     * threads (AppleAudio/ApplePower/WUDFRd I2C/SMC polling). EL2 sensor and
     * keyboard backlight MMIO accesses are executed OUTSIDE DcLock. */
    KeAcquireSpinLock(&ctx->DcLock, &old_irql);
    if (!ctx->IoActive) {
        KeReleaseSpinLock(&ctx->DcLock, old_irql);
        return;
    }

    now_ms = AsiComputeTimeMs(ctx);

    if (ctx->KbdResyncPending && ctx->KeyboardRunning && ctx->KeyboardVhf) {
        (VOID)AsiSubmitKbdReport(ctx, ctx->KbdPendingReport);
    }

    if (ctx->TransportKind != ASI_TRANSPORT_DOCKCHANNEL_MTP) {
        int8_t bl_step = asi_hid_kbd_backlight_repeat_tick(&ctx->KbdState, (uint64_t)now_ms);
        if (bl_step != ASI_KBD_BL_STEP_NONE) {
            ctx->PendingKbdBlDelta += (LONG)bl_step;
        }
        if (ctx->GlobeTapReleasePending && AsiGlobeTapReleaseDue(ctx, now_ms)) {
            ctx->GlobeTapReleasePending = FALSE;
            (VOID)AsiSubmitKbdReport(ctx, ctx->GlobeTapReleaseReport);
        }
        bl_delta = ctx->PendingKbdBlDelta;
        ctx->PendingKbdBlDelta = 0;
        poll_sensors = (ctx->SensorsEnabled && ctx->SensorMmioValid) ? TRUE : FALSE;
        if (ctx->IoActive) {
            if (ctx->KbdResyncPending) {
                (VOID)WdfTimerStart(Timer,
                                    WDF_REL_TIMEOUT_IN_MS(ASI_DC_POLL_ACTIVE_MS));
            } else if (ctx->GlobeTapReleasePending ||
                       asi_hid_kbd_backlight_repeat_active(&ctx->KbdState)) {
                (VOID)WdfTimerStart(Timer,
                                    WDF_REL_TIMEOUT_IN_MS(ASI_KBD_BL_REPEAT_POLL_MS));
            } else if (poll_sensors) {
                (VOID)WdfTimerStart(Timer,
                                    WDF_REL_TIMEOUT_IN_MS(ASI_SENSOR_MIN_REPORT_INTERVAL_MS));
            }
        }
        KeReleaseSpinLock(&ctx->DcLock, old_irql);
        if (bl_delta != 0) {
            AsiFlushPendingKbdBacklight(ctx, bl_delta);
        }
        if (poll_sensors) {
            AsiPollSensors(ctx, now_ms);
        }
        return;
    }

    if (!ctx->DcPollActive) {
        KeReleaseSpinLock(&ctx->DcLock, old_irql);
        return;
    }

    AsiDcHidDrainFifoLocked(ctx);

    now_ms = AsiComputeTimeMs(ctx);
    {
        int8_t bl_step = asi_hid_kbd_backlight_repeat_tick(&ctx->KbdState, (uint64_t)now_ms);
        if (bl_step != ASI_KBD_BL_STEP_NONE) {
            ctx->PendingKbdBlDelta += (LONG)bl_step;
        }
    }
    if (ctx->GlobeTapReleasePending && AsiGlobeTapReleaseDue(ctx, now_ms)) {
        NTSTATUS st;
        ctx->GlobeTapReleasePending = FALSE;
        st = AsiSubmitKbdReport(ctx, ctx->GlobeTapReleaseReport);
        ctx->LastKbdVhfStatus = st;
        ctx->DcKbd01Count++;
        ctx->DcKbdReports++;
    }
    {
        BOOLEAN led_updated = FALSE;
        KIRQL led_irql;
        KeAcquireSpinLock(&ctx->KbdLedLock, &led_irql);
        led_updated = asi_dock_mtp_try_sync_led_locked(ctx, now_ms, FALSE);
        KeReleaseSpinLock(&ctx->KbdLedLock, led_irql);
        if (led_updated) {
            AsiScheduleDiagRegPublish(ctx);
        }
    }
    if (ctx->KeyboardRunning &&
        asi_mtp75_tick(&ctx->Mtp75State, (uint64_t)now_ms, tap_rep)) {
        AsiSubmitMouseReport(ctx, tap_rep);
        AsiSyncMtp75Telemetry(ctx);
    }

    if (ctx->TpDiagDirty &&
        (ctx->TpDiagLastPublishMs == 0ULL ||
         (now_ms >= ctx->TpDiagLastPublishMs &&
          (now_ms - ctx->TpDiagLastPublishMs) >= ASI_DC_TP_DIAG_FLUSH_MS))) {
        ctx->TpDiagDirty         = FALSE;
        ctx->TpDiagLastPublishMs = now_ms;
        AsiScheduleDiagRegPublish(ctx);
    }

    bl_delta = ctx->PendingKbdBlDelta;
    ctx->PendingKbdBlDelta = 0;
    poll_sensors = (ctx->SensorsEnabled && ctx->SensorMmioValid) ? TRUE : FALSE;

    if (ctx->Mtp75State.tap_release_pending ||
        ctx->KbdResyncPending ||
        ctx->DcRxStream.body_need > 0u ||
        ctx->DcRxStream.hdr_pos > 0u ||
        ctx->DcRxStream.replay_pos < ctx->DcRxStream.replay_len) {
        next_ms = ASI_DC_POLL_ACTIVE_MS;
    } else if (ctx->GlobeTapReleasePending ||
               asi_hid_kbd_backlight_repeat_active(&ctx->KbdState)) {
        next_ms = ASI_KBD_BL_REPEAT_POLL_MS;
    } else if (ctx->IrqEnabled) {
        /* HW IRQs are live and no timed release/repeat is pending: 64 ms watchdog */
        next_ms = ASI_DC_POLL_WATCHDOG_MS;
    } else if (now_ms >= ctx->LastActivityMs &&
               (now_ms - ctx->LastActivityMs) < ASI_DC_IDLE_THRESH_MS) {
        next_ms = ASI_DC_POLL_ACTIVE_MS;
    } else {
        next_ms = ASI_DC_POLL_IDLE_MS;
    }

    if (ctx->IoActive && ctx->DcPollActive) {
        (VOID)WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(next_ms));
    }
    KeReleaseSpinLock(&ctx->DcLock, old_irql);

    if (bl_delta != 0) {
        AsiFlushPendingKbdBacklight(ctx, bl_delta);
    }
    if (poll_sensors) {
        AsiPollSensors(ctx, now_ms);
    }
}

/* ==========================================================================
 * PnP / Power Callbacks & DriverEntry
 * ========================================================================== */

NTSTATUS AsiEvtDevicePrepareHardware(WDFDEVICE Device,
                                     WDFCMRESLIST ResourcesRaw,
                                     WDFCMRESLIST ResourcesTranslated)
{
    PASI_DEVICE_CONTEXT ctx = AsiGetDeviceContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    asi_status_t st;

    PAGED_CODE();
    UNREFERENCED_PARAMETER(ResourcesRaw);

    ctx->MmioCount      = 0u;
    ctx->HasHwInterrupt = FALSE;
    for (ULONG i = 0; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (!desc) {
            continue;
        }
        if (desc->Type == CmResourceTypeInterrupt) {
            ctx->HasHwInterrupt = TRUE;
        } else if (desc->Type == CmResourceTypeMemory &&
                   ctx->MmioCount < ASI_KMDF_MAX_MMIO_REGIONS) {
            PVOID va = MmMapIoSpaceEx(desc->u.Memory.Start,
                                      desc->u.Memory.Length,
                                      PAGE_READWRITE | PAGE_NOCACHE);
            if (!va) {
                (VOID)AsiEvtDeviceReleaseHardware(Device, ResourcesTranslated);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            ctx->Mmio[ctx->MmioCount].PhysBase = desc->u.Memory.Start;
            ctx->Mmio[ctx->MmioCount].Length   = desc->u.Memory.Length;
            ctx->Mmio[ctx->MmioCount].VirtBase = va;
            ctx->MmioCount++;
        }
    }

    if (ctx->MmioCount == 0u) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    ctx->TransportKind = AsiDetectTransportFromHardwareId(Device);

    {
        uint64_t asc_mbox_offset = ASI_ASC_MBOX_OFFSET_DEFAULT;
        const asi_input_board_profile_t *board_prof =
            AsiResolveBoardProfile(Device, ctx, &asc_mbox_offset);

        if (ctx->TransportKind == ASI_TRANSPORT_SPI_HID) {
            asi_spi_bus_ops_t bus_ops;
            RtlZeroMemory(&bus_ops, sizeof(bus_ops));
            bus_ops.xfer     = AsiKmSpiXfer;
            bus_ops.cs_reset = AsiKmSpiCsReset;
            bus_ops.ctx      = ctx;

            st = asi_spi_hid_transport_bind(&ctx->SpiImpl, &bus_ops,
                                            ASI_SPI_CRC_USB, &ctx->Transport);
        } else {
            asi_mmio_ops_t mmio;
            asi_dockchannel_cfg_t dc_cfg;

            mmio.read32  = AsiKmMmioRead32;
            mmio.write32 = AsiKmMmioWrite32;
            mmio.read64  = AsiKmMmioRead64;
            mmio.write64 = AsiKmMmioWrite64;
            mmio.ctx     = ctx;

            asi_dockchannel_cfg_from_profile(&dc_cfg, board_prof, &mmio);
            /* Map discovered ACPI memory regions into DockChannel apertures */
            dc_cfg.irq_base  = (uint64_t)ctx->Mmio[0].PhysBase.QuadPart;
            dc_cfg.cfg_base  = (ctx->MmioCount >= 2u)
                                   ? (uint64_t)ctx->Mmio[1].PhysBase.QuadPart : 0u;
            dc_cfg.data_base = (ctx->MmioCount >= 3u)
                                   ? (uint64_t)ctx->Mmio[2].PhysBase.QuadPart
                                   : dc_cfg.irq_base;
            dc_cfg.asc_base  = (ctx->MmioCount >= 4u)
                                   ? (uint64_t)ctx->Mmio[3].PhysBase.QuadPart : 0u;
            dc_cfg.asc_mbox_offset = asc_mbox_offset;

            st = asi_dockchannel_mtp_transport_bind(&ctx->DcMtpImpl, &dc_cfg,
                                                    &ctx->Transport);
        }

        if (st != ASI_OK) {
            (VOID)AsiEvtDeviceReleaseHardware(Device, ResourcesTranslated);
            return AsiStatusToNt(st);
        }

        asi_kbd_state_init(&ctx->KbdState);
        AsiLoadKbdRegistryConfig(Device, ctx);
        asi_mtp75_init(&ctx->Mtp75State);
        asi_trackpad_dims_from_profile(board_prof, &ctx->TrackpadDims);
        if (ctx->TrackpadDims.valid) {
            asi_mtp75_set_bounds(&ctx->Mtp75State,
                                 ctx->TrackpadDims.min_x, ctx->TrackpadDims.max_x,
                                 ctx->TrackpadDims.min_y, ctx->TrackpadDims.max_y);
        }
        AsiSyncMtp75Telemetry(ctx);
        RtlZeroMemory(ctx->TrackpadBoardId, sizeof(ctx->TrackpadBoardId));
        if (board_prof != NULL && board_prof->board_id != NULL) {
            size_t bi = 0u;
            while (board_prof->board_id[bi] != '\0' &&
                   bi < (sizeof(ctx->TrackpadBoardId) - 1u)) {
                ctx->TrackpadBoardId[bi] = board_prof->board_id[bi];
                bi++;
            }
            ctx->TrackpadBoardId[bi] = '\0';
        } else {
            RtlCopyMemory(ctx->TrackpadBoardId, "unknown", 8u);
        }
    }
    (void)asi_trackpad_axes_from_dims(&ctx->TrackpadDims, &ctx->TrackpadAxes);
    asi_d9_calib_init(&ctx->D9Calib);
    ctx->TrackpadDimsFromD9  = FALSE;
    ctx->D9DeferredSent      = FALSE;
    ctx->TpObsValid          = FALSE;
    ctx->TpDiagDirty         = FALSE;
    ctx->TpObsMinX           = 0;
    ctx->TpObsMaxX           = 0;
    ctx->TpObsMinY           = 0;
    ctx->TpObsMaxY           = 0;
    ctx->TpDiagLastPublishMs = 0ULL;
    asi_real_dchid_rx_reset(&ctx->DcRxStream);
    if (ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP && ctx->AllowD9Query) {
        /* Opt-in only: sending 0xD9 to unready iface 1 (mt=1, rdy=0) crashes M4 MTP IOP;
         * factory trackpad dimensions are already loaded from board_prof above and
         * deferred live 0xD9 fires automatically on the first 0x75 multi-touch report. */
        AsiDcQueryTrackpadDimsPassive(ctx);
    }
    asi_mt_tracker_reset(&ctx->MtTracker);
    asi_ptp_feature_init(&ctx->PtpFeatures);
    ctx->LastPtpScanTime      = 0u;
    ctx->HavePtpScanTime      = false;
    asi_sensor_init(&ctx->SensorState);
    asi_actuator_init(&ctx->ActuatorState);
    asi_motion_init(&ctx->MotionState);
    ctx->DcActuatorIface      = (UCHAR)ASI_REAL_DCHID_IF_ACTUATOR;
    ctx->DcActuatorTxSeq      = 0u;
    ctx->ActuatorTxEnabled    = FALSE;
    ctx->ActuatorRunning      = FALSE;
    ctx->MotionRunning        = FALSE;
    ctx->ActiveMotionMask     = ASI_MOTION_MASK_NONE;
    ctx->DcActuatorReports    = 0u;
    ctx->DcAccelReports       = 0u;
    ctx->SpuAlsValid          = FALSE;
    ctx->SpuLidValid          = FALSE;
    ctx->SpuLidClosed         = FALSE;
    ctx->PreferNativeSensors  = TRUE;
    ctx->SpuAlsLux            = ASI_SENSOR_VALUE_INVALID;
    ctx->SensorMmioVa         = NULL;
    ctx->SensorMmioValid      = FALSE;
    ctx->SensorsEnabled       = FALSE;
    ctx->SensorRunning        = FALSE;
    ctx->ActiveSensorMask     = ASI_SENSOR_MASK_NONE;
    ctx->DcPtpReports         = 0u;
    ctx->Mtp75Seen            = FALSE;
    ctx->LedTxEnabled         = FALSE;
    ctx->HwLedKnown           = FALSE;
    ctx->HwLedState           = 0u;
    ctx->DcKbdIface           = (UCHAR)ASI_REAL_DCHID_IF_KBD;
    ctx->DcKbdTxSeq           = 0u;
    ctx->DcLedAckPending      = FALSE;
    ctx->DcLedAckSeq          = 0u;
    ctx->DcLedStubActive      = FALSE;
    ctx->DcLedAckDeadlineMs   = 0ULL;
    ctx->DcLedRetryAfterMs    = 0ULL;
    ctx->DcLedConsecErrors    = 0u;
    ctx->InputCapsLedWrites   = 0u;
    ctx->InputCapsLedState    = 0u;
    ctx->InputCapsLedErrors   = 0u;
    ctx->DcLedAckCount        = 0u;
    ctx->DcLedLastRetcode     = 0u;
    ctx->AlsLastPollMs        = 0ULL;
    ctx->HingeLastPollMs      = 0ULL;
    ctx->StartQpc             = KeQueryPerformanceCounter(&ctx->QpcFreq);
    ctx->LastActivityMs       = 0ULL;
    ctx->IoActive                = FALSE;
    ctx->DcPollActive            = FALSE;
    ctx->IrqEnabled              = FALSE;
    ctx->TransportInitialized    = FALSE;
    ctx->PostWakeRxSeen          = FALSE;
    ctx->KbdResyncPending        = FALSE;
    ctx->GlobeTapReleasePending  = FALSE;
    ctx->PendingKbdBlDelta       = 0;
    ctx->SpiConsecErrors         = 0u;
    ctx->SavedKbdBacklight       = 0u;
    ctx->SavedKbdBacklightValid  = FALSE;

    /* Best-effort, strictly non-fatal mapping of EL2 Sensor & Backlight MMIO page
     * (0xF4008000: BLKB + ALS + Hinge Angle). Keep SensorMmioVa mapped whenever
     * magic 0x424C0000 matches (so Fn+F5/F6 keyboard backlight BLKB always works),
     * and populate ActiveSensorMask ONLY for sensors returning live (non-0xFFFFFFFF)
     * data so unavailable ALS/Hinge collections are omitted from SensorVhf! */
    {
        PHYSICAL_ADDRESS sensor_pa;
        PVOID sensor_va;

        sensor_pa.QuadPart = (LONGLONG)APPLE_EL2_SENSOR_MMIO_PA;
        sensor_va = MmMapIoSpaceEx(sensor_pa, APPLE_EL2_SENSOR_MMIO_SIZE,
                                   PAGE_READWRITE | PAGE_NOCACHE);
        if (sensor_va != NULL) {
            ULONG caps = READ_REGISTER_ULONG(
                (volatile ULONG *)((PUCHAR)sensor_va + APPLE_EL2_SENSOR_OFF_MAGIC_CAPS));
            if ((caps & APPLE_EL2_SENSOR_MAGIC_MASK) == APPLE_EL2_SENSOR_MAGIC_VAL) {
                ULONG init_lux;
                ULONG init_hinge;
                ctx->SensorMmioVa     = sensor_va;
                ctx->SensorMmioValid  = TRUE;
                ctx->ActiveSensorMask = ASI_SENSOR_MASK_NONE;
                init_lux = READ_REGISTER_ULONG(
                    (volatile ULONG *)((PUCHAR)sensor_va + APPLE_EL2_SENSOR_OFF_ALS_LUX));
                init_hinge = READ_REGISTER_ULONG(
                    (volatile ULONG *)((PUCHAR)sensor_va + APPLE_EL2_SENSOR_OFF_HINGE_DDEG));
                if (init_lux != ASI_SENSOR_VALUE_INVALID) {
                    ctx->ActiveSensorMask |= ASI_SENSOR_MASK_ALS;
                    ctx->SensorState.als_sensor_state = ASI_SENSOR_STATE_READY;
                } else {
                    ctx->SensorState.als_sensor_state = ASI_SENSOR_STATE_NOT_AVAILABLE;
                }
                if (init_hinge != ASI_SENSOR_VALUE_INVALID) {
                    ctx->ActiveSensorMask |= ASI_SENSOR_MASK_HINGE;
                    ctx->SensorState.hinge_sensor_state = ASI_SENSOR_STATE_READY;
                } else {
                    ctx->SensorState.hinge_sensor_state = ASI_SENSOR_STATE_NOT_AVAILABLE;
                }
            } else {
                MmUnmapIoSpace(sensor_va, APPLE_EL2_SENSOR_MMIO_SIZE);
            }
        }
    }

    /* Create & start VHF virtual HID devices once in PrepareHardware (PASSIVE_LEVEL)
     * so they stay alive across S0ix/D3 cycles and are deleted ONLY in ReleaseHardware. */
    {
        NTSTATUS vhf_status = AsiVhfStartAll(ctx);
        if (!NT_SUCCESS(vhf_status)) {
            (VOID)AsiEvtDeviceReleaseHardware(Device, ResourcesTranslated);
            return vhf_status;
        }
    }

    return STATUS_SUCCESS;
}

NTSTATUS AsiEvtDeviceReleaseHardware(WDFDEVICE Device,
                                     WDFCMRESLIST ResourcesTranslated)
{
    PASI_DEVICE_CONTEXT ctx = AsiGetDeviceContext(Device);

    PAGED_CODE();
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    /* Runs at PASSIVE_LEVEL after interrupts are disabled and all interrupt
     * DPCs have been flushed by KMDF. Quiesce via non-paged helper (safe from
     * PAGE-annotated ReleaseHardware), stop PollTimer & flush SPI workitem
     * outside locks, then delete VHF virtual HID devices cleanly. */
    if (ctx->TransportLock) {
        WdfWaitLockAcquire(ctx->TransportLock, NULL);
        AsiQuiesceTransportLocked(ctx, TRUE, FALSE, TRUE, FALSE);
        WdfWaitLockRelease(ctx->TransportLock);
    } else {
        AsiQuiesceTransportLocked(ctx, FALSE, FALSE, TRUE, FALSE);
    }
    if (ctx->PollTimer) {
        (VOID)WdfTimerStop(ctx->PollTimer, TRUE);
    }
    if (ctx->SpiIrqWorkItem) {
        WdfWorkItemFlush(ctx->SpiIrqWorkItem);
    }

    AsiVhfStopAll(ctx);

    if (ctx->DiagRegWorkItem) {
        WdfWorkItemFlush(ctx->DiagRegWorkItem);
    }

    {
        PVOID sensor_va = AsiDetachSensorMmioVa(ctx);
        if (sensor_va != NULL) {
            MmUnmapIoSpace(sensor_va, APPLE_EL2_SENSOR_MMIO_SIZE);
        }
    }

    for (ULONG i = 0; i < ctx->MmioCount; ++i) {
        if (ctx->Mmio[i].VirtBase) {
            MmUnmapIoSpace(ctx->Mmio[i].VirtBase, ctx->Mmio[i].Length);
            ctx->Mmio[i].VirtBase = NULL;
        }
    }
    ctx->MmioCount = 0u;
    return STATUS_SUCCESS;
}

NTSTATUS AsiEvtDeviceD0Entry(WDFDEVICE Device,
                             WDF_POWER_DEVICE_STATE PreviousState)
{
    PASI_DEVICE_CONTEXT ctx = AsiGetDeviceContext(Device);
    asi_status_t st;

    /* Restore keyboard backlight level saved across S0ix/D3 suspend */
    if (PreviousState != WdfPowerDeviceD3Final && ctx->SavedKbdBacklightValid) {
        KIRQL sens_irql;
        KeAcquireSpinLock(&ctx->SensorLock, &sens_irql);
        if (ctx->SensorMmioValid && ctx->SensorMmioVa != NULL) {
            volatile ULONG *reg = (volatile ULONG *)((PUCHAR)ctx->SensorMmioVa +
                                                     APPLE_EL2_SENSOR_OFF_KBD_BL);
            WRITE_REGISTER_ULONG(reg, ctx->SavedKbdBacklight);
        }
        ctx->SavedKbdBacklightValid = FALSE;
        KeReleaseSpinLock(&ctx->SensorLock, sens_irql);
    }

    /* Cold boot OR S0ix wake (PASSIVE_LEVEL): VHF handles remain alive from
     * PrepareHardware. Idempotently re-initialize/re-arm transport hardware,
     * mark I/O active, and arm the DISPATCH_LEVEL polling timer cleanly. */
    WdfWaitLockAcquire(ctx->TransportLock, NULL);
    ctx->SpiConsecErrors = 0u;

    if (ctx->TransportKind == ASI_TRANSPORT_DOCKCHANNEL_MTP) {
        AsiActivateDockChannelD0Locked(ctx);
        WdfWaitLockRelease(ctx->TransportLock);
        return STATUS_SUCCESS;
    }

    AsiQuiesceTransportLocked(ctx, FALSE, FALSE, FALSE, FALSE);
    {
        KIRQL sens_irql;
        KeAcquireSpinLock(&ctx->SensorLock, &sens_irql);
        ctx->AlsLastPollMs   = 0ULL;
        ctx->HingeLastPollMs = 0ULL;
        KeReleaseSpinLock(&ctx->SensorLock, sens_irql);
    }

    st = asi_transport_init(&ctx->Transport);
    if (st == ASI_OK) {
        KIRQL old_irql;
        KeAcquireSpinLock(&ctx->DcLock, &old_irql);
        ctx->TransportInitialized = TRUE;
        ctx->IoActive             = TRUE;
        if (ctx->SensorsEnabled && ctx->SensorMmioValid && ctx->PollTimer) {
            (VOID)WdfTimerStart(ctx->PollTimer,
                                WDF_REL_TIMEOUT_IN_MS(ASI_SENSOR_MIN_REPORT_INTERVAL_MS));
        }
        KeReleaseSpinLock(&ctx->DcLock, old_irql);
    }
    WdfWaitLockRelease(ctx->TransportLock);
    if (st == ASI_OK) {
        AsiScheduleDiagRegPublish(ctx);
    }
    return AsiStatusToNt(st);
}

NTSTATUS AsiEvtDeviceD0EntryPostIrq(WDFDEVICE Device,
                                    WDF_POWER_DEVICE_STATE PreviousState)
{
    PASI_DEVICE_CONTEXT ctx = AsiGetDeviceContext(Device);
    UNREFERENCED_PARAMETER(PreviousState);

    /* Interrupts are now enabled by KMDF. Unmask DockChannel RX IRQ so
     * hardware interrupts resume cleanly on cold boot and S0ix wake. */
    WdfWaitLockAcquire(ctx->TransportLock, NULL);
    AsiEnableDockChannelIrqLocked(ctx);
    WdfWaitLockRelease(ctx->TransportLock);
    return STATUS_SUCCESS;
}

NTSTATUS AsiEvtDeviceD0ExitPreIrq(WDFDEVICE Device,
                                  WDF_POWER_DEVICE_STATE TargetState)
{
    PASI_DEVICE_CONTEXT ctx = AsiGetDeviceContext(Device);
    UNREFERENCED_PARAMETER(TargetState);

    /* Snapshot current keyboard backlight PWM before S0ix/D3 dims/gates EL2 BLKB */
    {
        KIRQL sens_irql;
        KeAcquireSpinLock(&ctx->SensorLock, &sens_irql);
        if (ctx->SensorMmioValid && ctx->SensorMmioVa != NULL) {
            ULONG bl = READ_REGISTER_ULONG(
                (volatile ULONG *)((PUCHAR)ctx->SensorMmioVa + APPLE_EL2_SENSOR_OFF_KBD_BL));
            if (bl != ASI_SENSOR_VALUE_INVALID && bl <= 255u) {
                ctx->SavedKbdBacklight      = bl;
                ctx->SavedKbdBacklightValid = TRUE;
            }
        }
        KeReleaseSpinLock(&ctx->SensorLock, sens_irql);
    }

    /* Entering S0ix / D3 (PASSIVE_LEVEL):
     * 1. Quiesce I/O flags, mask & ack DockChannel IRQ under interrupt lock, and
     *    flush neutral release reports under DcLock (never races with ISR/DPC/timer).
     * 2. Stop PollTimer & flush SPI workitem synchronously OUTSIDE locks.
     * 3. Keep KeyboardVhf and TrackpadVhf alive and idle across S0ix! */
    WdfWaitLockAcquire(ctx->TransportLock, NULL);
    AsiQuiesceTransportLocked(ctx, TRUE, FALSE, FALSE, TRUE);
    WdfWaitLockRelease(ctx->TransportLock);

    if (ctx->PollTimer) {
        (VOID)WdfTimerStop(ctx->PollTimer, TRUE);
    }
    if (ctx->SpiIrqWorkItem) {
        WdfWorkItemFlush(ctx->SpiIrqWorkItem);
    }
    if (ctx->DiagRegWorkItem) {
        WdfWorkItemFlush(ctx->DiagRegWorkItem);
    }
    return STATUS_SUCCESS;
}

NTSTATUS AsiEvtDeviceD0Exit(WDFDEVICE Device,
                            WDF_POWER_DEVICE_STATE TargetState)
{
    PASI_DEVICE_CONTEXT ctx = AsiGetDeviceContext(Device);
    UNREFERENCED_PARAMETER(TargetState);

    /* Runs at PASSIVE_LEVEL after KMDF has disabled interrupts and drained
     * all ISR/DPC callbacks. Only flush/quiesce transport state here (clearing
     * Mtp75Seen so actuator TX stays gated until post-wake 0x75) — NEVER call
     * AsiVhfStopAll / VhfDelete in D0Exit (avoids BugCheck 0x9F). */
    if (ctx->PollTimer) {
        (VOID)WdfTimerStop(ctx->PollTimer, TRUE);
    }
    if (ctx->SpiIrqWorkItem) {
        WdfWorkItemFlush(ctx->SpiIrqWorkItem);
    }
    if (ctx->DiagRegWorkItem) {
        WdfWorkItemFlush(ctx->DiagRegWorkItem);
    }

    WdfWaitLockAcquire(ctx->TransportLock, NULL);
    AsiQuiesceTransportLocked(ctx, TRUE, TRUE, FALSE, FALSE);
    if (ctx->TransportKind != ASI_TRANSPORT_DOCKCHANNEL_MTP) {
        (void)asi_transport_reset(&ctx->Transport);
    }
    WdfWaitLockRelease(ctx->TransportLock);
    if (ctx->DiagRegWorkItem) {
        WdfWorkItemFlush(ctx->DiagRegWorkItem);
    }
    return STATUS_SUCCESS;
}

VOID AsiEvtIoDeviceControl(WDFQUEUE Queue,
                           WDFREQUEST Request,
                           size_t OutputBufferLength,
                           size_t InputBufferLength,
                           ULONG IoControlCode)
{
    PASI_DEVICE_CONTEXT ctx = AsiGetDeviceContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t info = 0u;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_APPLE_INPUT_TRIGGER_HAPTIC: {
        apple_input_haptic_req_t *req = NULL;
        asi_actuator_cmd_t cmd;
        KIRQL old_irql;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) {
            break;
        }
        if (req->version != 1u) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        RtlZeroMemory(&cmd, sizeof(cmd));
        cmd.cmd           = (req->waveform == ASI_ACTUATOR_WAVE_NONE || req->intensity_pct == 0u)
                                ? ASI_ACTUATOR_CMD_STOP
                                : ASI_ACTUATOR_CMD_TRIGGER;
        cmd.waveform      = req->waveform;
        cmd.intensity_pct = req->intensity_pct;
        cmd.repeat_count  = req->repeat_count;
        cmd.duration_ms   = req->duration_ms;
        cmd.flags         = req->flags;

        KeAcquireSpinLock(&ctx->ActuatorLock, &old_irql);
        cmd.pressure_thresh = ctx->ActuatorState.press_threshold;
        (VOID)AsiSendActuatorMtpLocked(ctx, &cmd);
        KeReleaseSpinLock(&ctx->ActuatorLock, old_irql);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_INPUT_GET_ACTUATOR_STATUS: {
        apple_input_actuator_status_t *out = NULL;
        KIRQL old_irql;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status)) {
            break;
        }
        KeAcquireSpinLock(&ctx->ActuatorLock, &old_irql);
        asi_actuator_get_status(&ctx->ActuatorState, out);
        KeReleaseSpinLock(&ctx->ActuatorLock, old_irql);
        info   = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_INPUT_SET_ACTUATOR_CONFIG: {
        apple_input_actuator_cfg_t *cfg = NULL;
        KIRQL old_irql;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*cfg), (PVOID *)&cfg, NULL);
        if (!NT_SUCCESS(status)) {
            break;
        }
        KeAcquireSpinLock(&ctx->ActuatorLock, &old_irql);
        status = AsiStatusToNt(asi_actuator_set_config(&ctx->ActuatorState, cfg));
        KeReleaseSpinLock(&ctx->ActuatorLock, old_irql);
        break;
    }

    case IOCTL_APPLE_INPUT_GET_MOTION_DATA: {
        apple_input_motion_data_t *out = NULL;
        KIRQL old_irql;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status)) {
            break;
        }
        RtlZeroMemory(out, sizeof(*out));
        out->version = 1u;
        KeAcquireSpinLock(&ctx->MotionLock, &old_irql);
        out->accel_valid = ctx->MotionState.accel_have_sample ? 1u : 0u;
        out->gyro_valid  = ctx->MotionState.gyro_have_sample ? 1u : 0u;
        for (size_t i = 0u; i < 3u; ++i) {
            out->accel_mg[i]  = ctx->MotionState.accel_last_mg[i];
            out->gyro_mdps[i] = ctx->MotionState.gyro_last_mdps[i];
        }
        out->packets_decoded = ctx->MotionState.packets_decoded;
        out->decode_errors   = ctx->MotionState.decode_errors;
        KeReleaseSpinLock(&ctx->MotionLock, old_irql);
        info   = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_INPUT_GET_SENSOR_TELEMETRY: {
        apple_input_sensor_telem_t *out = NULL;
        asi_sensor_arb_input_t arb_in;
        asi_sensor_arb_result_t arb_out;
        KIRQL old_irql;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status)) {
            break;
        }
        RtlZeroMemory(&arb_in, sizeof(arb_in));
        KeAcquireSpinLock(&ctx->SensorLock, &old_irql);
        arb_in.prefer_native  = ctx->PreferNativeSensors ? true : false;
        arb_in.spu_als_valid  = ctx->SpuAlsValid ? true : false;
        arb_in.spu_als_lux    = ctx->SpuAlsLux;
        arb_in.spu_lid_valid  = ctx->SpuLidValid ? true : false;
        arb_in.spu_lid_closed = ctx->SpuLidClosed ? true : false;
        arb_in.el2_als_lux    = AsiReadEl2SensorReg(ctx, APPLE_EL2_SENSOR_OFF_ALS_LUX);
        arb_in.el2_lid_raw    = ASI_SENSOR_VALUE_INVALID;
        arb_in.el2_hinge_ddeg = AsiReadEl2SensorReg(ctx, APPLE_EL2_SENSOR_OFF_HINGE_DDEG);
        KeReleaseSpinLock(&ctx->SensorLock, old_irql);

        asi_sensor_arbitrate_telemetry(&arb_in, &arb_out);
        RtlZeroMemory(out, sizeof(*out));
        out->version            = 1u;
        out->als_lux            = arb_out.als_lux;
        out->als_source         = (uint32_t)arb_out.als_source;
        out->lid_valid          = arb_out.lid_valid ? 1u : 0u;
        out->lid_closed         = arb_out.lid_closed ? 1u : 0u;
        out->lid_source         = (uint8_t)arb_out.lid_source;
        out->prefer_native      = arb_in.prefer_native ? 1u : 0u;
        out->hinge_ddeg         = arb_out.hinge_ddeg;
        out->active_sensor_mask = ctx->ActiveSensorMask |
                                  (ctx->MotionRunning ? (ctx->ActiveMotionMask << 8) : 0u);
        info   = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

NTSTATUS AsiEvtDriverDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_INTERRUPT_CONFIG irq_cfg;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES lock_attrs;
    WDFDEVICE device;
    PASI_DEVICE_CONTEXT ctx;
    NTSTATUS status;

    PAGED_CODE();
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware                = AsiEvtDevicePrepareHardware;
    pnp.EvtDeviceReleaseHardware                = AsiEvtDeviceReleaseHardware;
    pnp.EvtDeviceD0Entry                        = AsiEvtDeviceD0Entry;
    pnp.EvtDeviceD0EntryPostInterruptsEnabled   = AsiEvtDeviceD0EntryPostIrq;
    pnp.EvtDeviceD0ExitPreInterruptsDisabled    = AsiEvtDeviceD0ExitPreIrq;
    pnp.EvtDeviceD0Exit                         = AsiEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    /* Harden \\.\AppleInput ACL: SYSTEM & Administrators full access (required for
     * FILE_WRITE_ACCESS haptic/config IOCTLs); Authenticated Users read-only telemetry.
     * Literal SDDL avoids requiring wdmsec.lib. */
    {
        static const GUID k_apple_input_dev_class = {
            0x745A17A0u, 0x74D3u, 0x11D0u,
            { 0xB6u, 0xFEu, 0x00u, 0xA0u, 0xC9u, 0x0Fu, 0x57u, 0xDAu }
        };
        DECLARE_CONST_UNICODE_STRING(nt_name, L"\\Device\\AppleInput");
        DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;AU)");

        WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_APPLE_INPUT);
        WdfDeviceInitSetCharacteristics(DeviceInit, FILE_DEVICE_SECURE_OPEN, FALSE);
        WdfDeviceInitSetDeviceClass(DeviceInit, &k_apple_input_dev_class);
        if (NT_SUCCESS(WdfDeviceInitAssignName(DeviceInit, &nt_name))) {
            (VOID)WdfDeviceInitAssignSDDLString(DeviceInit, &sddl);
        }
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, ASI_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = AsiGetDeviceContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;
    KeInitializeSpinLock(&ctx->DcLock);
    KeInitializeSpinLock(&ctx->DcTxLock);
    KeInitializeSpinLock(&ctx->PtpFeatureLock);
    KeInitializeSpinLock(&ctx->KbdLedLock);
    KeInitializeSpinLock(&ctx->SensorLock);
    KeInitializeSpinLock(&ctx->ActuatorLock);
    KeInitializeSpinLock(&ctx->MotionLock);

    {
        WDF_IO_QUEUE_CONFIG io_q_cfg;
        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&io_q_cfg, WdfIoQueueDispatchParallel);
        io_q_cfg.EvtIoDeviceControl = AsiEvtIoDeviceControl;
        status = WdfIoQueueCreate(device, &io_q_cfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }
    {
        DECLARE_CONST_UNICODE_STRING(sym_name, APPLE_INPUT_DOS_DEVICE_NAME);
        (VOID)WdfDeviceCreateSymbolicLink(device, &sym_name);
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&lock_attrs);
    lock_attrs.ParentObject = device;
    status = WdfWaitLockCreate(&lock_attrs, &ctx->TransportLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    {
        WDF_WORKITEM_CONFIG wi_cfg;
        WDF_OBJECT_ATTRIBUTES wi_attrs;
        WDF_WORKITEM_CONFIG_INIT(&wi_cfg, AsiEvtSpiIrqWorkItem);
        WDF_OBJECT_ATTRIBUTES_INIT(&wi_attrs);
        wi_attrs.ParentObject = device;
        status = WdfWorkItemCreate(&wi_cfg, &wi_attrs, &ctx->SpiIrqWorkItem);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    {
        WDF_WORKITEM_CONFIG diag_cfg;
        WDF_OBJECT_ATTRIBUTES diag_attrs;
        WDF_WORKITEM_CONFIG_INIT(&diag_cfg, AsiEvtDiagRegWorkItem);
        WDF_OBJECT_ATTRIBUTES_INIT(&diag_attrs);
        diag_attrs.ParentObject = device;
        status = WdfWorkItemCreate(&diag_cfg, &diag_attrs, &ctx->DiagRegWorkItem);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    /* DIRQL ISR + DISPATCH_LEVEL DPC for DockChannel MTP (microsecond latency,
     * immune to PASSIVE_LEVEL system worker queue contention from audio/power);
     * Transport A (SPI-HID) delegates from DPC to SpiIrqWorkItem. */
    WDF_INTERRUPT_CONFIG_INIT(&irq_cfg, AsiEvtInterruptIsr, AsiEvtInterruptDpc);
    irq_cfg.PassiveHandling        = FALSE;
    irq_cfg.AutomaticSerialization = FALSE;
    status = WdfInterruptCreate(device, &irq_cfg, WDF_NO_OBJECT_ATTRIBUTES,
                                &ctx->Interrupt);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    {
        /* DISPATCH_LEVEL one-shot timer re-armed adaptively (4 ms active, 8 ms idle)
         * so cursor/keyboard draining never stalls behind PASSIVE_LEVEL workers. */
        WDF_TIMER_CONFIG tcfg;
        WDF_OBJECT_ATTRIBUTES tattrs;
        WDF_TIMER_CONFIG_INIT(&tcfg, AsiEvtPollTimer);
        WDF_OBJECT_ATTRIBUTES_INIT(&tattrs);
        tattrs.ParentObject = device;
        tattrs.ExecutionLevel = WdfExecutionLevelDispatch;
        status = WdfTimerCreate(&tcfg, &tattrs, &ctx->PollTimer);
    }
    return status;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AsiEvtDriverDeviceAdd);
    config.DriverPoolTag = ASI_KMDF_POOL_TAG;
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}
