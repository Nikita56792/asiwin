/* SPDX-License-Identifier: MIT */
/*
 * apple_bt_driver.c - Standalone Windows 11 ARM64 KMDF DriverEntry for
 *                     Apple Silicon Broadcom BCM4378 / BCM4387 / BCM4388
 *                     Bluetooth 5.3 PCIe BTHX Transport (AppleBt.sys).
 *
 * Isolating AppleBt.sys from AppleWlanBt.sys (WiFiCx/NetAdapterCx) prevents
 * driver-wide WDF class-extension collisions between WiFiCx/NetAdapterCx on
 * 01:00.0 (DEV_4433) and static BTHX child PDO enumeration (WdfFdoAddStaticChild)
 * on 01:00.1 (DEV_5F71).
 */

#include "apple_bt_pcie.h"

static volatile LONG g_AppleBtStartedDevices = 0;

DRIVER_INITIALIZE        DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleBtEvtDriverDeviceAdd;
EVT_WDF_DRIVER_UNLOAD     AppleBtEvtDriverUnload;

VOID AppleWlanBtOnPnpDeviceStarted(VOID)
{
    (void)InterlockedIncrement(&g_AppleBtStartedDevices);
}

_Use_decl_annotations_
VOID AppleWlanBtOnPnpDeviceStopped(VOID)
{
    if (InterlockedDecrement(&g_AppleBtStartedDevices) == 0) {
        AppleBtDiagDeleteControlDevice();
    }
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, AppleBtEvtDriverDeviceAdd);
    config.EvtDriverUnload = AppleBtEvtDriverUnload;
    config.DriverPoolTag   = APPLE_BT_POOL_TAG;

    WDFDRIVER driver = WDF_NO_HANDLE;
    NTSTATUS status = WdfDriverCreate(DriverObject,
                                      RegistryPath,
                                      WDF_NO_OBJECT_ATTRIBUTES,
                                      &config,
                                      &driver);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = AppleBtDiagInit(driver);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AppleBtEvtDriverUnload(WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    AppleBtDiagDriverUnload();
}

_Use_decl_annotations_
NTSTATUS AppleBtEvtDriverDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    (void)AppleBtDiagEnsureControlDevice(Driver);
    return AppleBtInitDevice(DeviceInit);
}
