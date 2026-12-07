/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_power_ioctl.h — Frozen Kernel <-> User-Mode IOCTL ABI for ApplePower
 *                       SMC Charge Limit (CH0C) & MagSafe 3 LED (ACLC)
 *
 * Transport: Windows KMDF device interface `\\.\ApplePowerSMC`
 *            (`\DosDevices\ApplePowerSMC`)
 *
 * ABI Invariants:
 *   1. Fixed-width little-endian 32-bit fields only (matches Windows UINT32
 *      byte-for-byte on ARM64/x64/POSIX).
 *   2. Exact CTL_CODE(FILE_DEVICE_UNKNOWN, 0x807..0x809, METHOD_BUFFERED,
 *      FILE_ANY_ACCESS) matching AsiWinAgent and diagnostic tools.
 *   3. MSVC-safe compile-time assertions (zero bare _Static_assert).
 */

#ifndef APPLE_POWER_IOCTL_H_
#define APPLE_POWER_IOCTL_H_

#include <stdint.h>

#if defined(_WIN32) && !defined(CTL_CODE)
#include <winioctl.h>
#endif

#ifndef FILE_DEVICE_UNKNOWN
#define FILE_DEVICE_UNKNOWN                     0x00000022u
#endif
#ifndef METHOD_BUFFERED
#define METHOD_BUFFERED                         0u
#endif
#ifndef FILE_ANY_ACCESS
#define FILE_ANY_ACCESS                         0u
#endif
#ifndef CTL_CODE
#define CTL_CODE(DeviceType, Function, Method, Access) \
    ((((uint32_t)(DeviceType)) << 16) | (((uint32_t)(Access)) << 14) | \
     (((uint32_t)(Function)) << 2) | ((uint32_t)(Method)))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define APPLE_POWER_SMC_DEVICE_PATH_W           L"\\\\.\\ApplePowerSMC"
#define APPLE_POWER_SMC_DEVICE_PATH_A           "\\\\.\\ApplePowerSMC"

/* Charge Limit (CH0C) & MagSafe 3 LED (ACLC) ABI Versions & Flags */
#define APPLE_POWER_CHARGE_LIMIT_VERSION        1u
#define APPLE_POWER_MAGSAFE_LED_VERSION         1u

#define APPLE_POWER_CLIM_FLAG_SYNC_MAGSAFE_LED  0x00000001u

/* MagSafe 3 LED modes (SMC ACLC byte values) */
#define APPLE_POWER_MAGSAFE_LED_AUTO            0u
#define APPLE_POWER_MAGSAFE_LED_OFF             1u
#define APPLE_POWER_MAGSAFE_LED_GREEN           2u
#define APPLE_POWER_MAGSAFE_LED_AMBER           3u
#define APPLE_POWER_MAGSAFE_LED_ERROR_BLINK     4u
#define APPLE_POWER_MAGSAFE_LED_UNSUPPORTED     0xFFu

/* Charge Limit & MagSafe 3 LED IOCTLs on \\.\ApplePowerSMC */
#define IOCTL_APPLE_POWER_SET_CHARGE_LIMIT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x807u, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_APPLE_POWER_GET_CHARGE_LIMIT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x808u, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_APPLE_POWER_SET_MAGSAFE_LED \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x809u, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _APPLE_POWER_CHARGE_LIMIT_REQ {
    uint32_t Version;        /* 1 */
    uint32_t LimitPct;       /* 0 = disabled, or 50..100 (e.g. 80) */
    uint32_t HysteresisPct;  /* 0 -> default 5; clamped 1..20 */
    uint32_t Flags;          /* bit 0 = APPLE_POWER_CLIM_FLAG_SYNC_MAGSAFE_LED (default 1) */
} APPLE_POWER_CHARGE_LIMIT_REQ, *PAPPLE_POWER_CHARGE_LIMIT_REQ;

typedef struct _APPLE_POWER_CHARGE_LIMIT_STATUS {
    uint32_t Version;        /* 1 */
    uint32_t LimitPct;
    uint32_t HysteresisPct;
    uint32_t Flags;
    uint32_t Inhibiting;     /* 1 when CH0C currently inhibiting charge */
    uint32_t Ch0cRaw;        /* last read/written CH0C byte */
    uint32_t AclcRaw;        /* last read/written ACLC byte (0xFF if unsupported) */
    uint32_t SocPct;         /* current battery SoC % */
} APPLE_POWER_CHARGE_LIMIT_STATUS, *PAPPLE_POWER_CHARGE_LIMIT_STATUS;

typedef struct _APPLE_POWER_MAGSAFE_LED_REQ {
    uint32_t Version;        /* 1 */
    uint32_t Mode;           /* 0=auto, 1=off, 2=green, 3=amber, 4=error_blink */
} APPLE_POWER_MAGSAFE_LED_REQ, *PAPPLE_POWER_MAGSAFE_LED_REQ;

/* MSVC-safe compile-time ABI assertions (zero bare _Static_assert) */
typedef char apple_power_ioctl_assert_set_clim[
    (IOCTL_APPLE_POWER_SET_CHARGE_LIMIT == 0x0022201Cu) ? 1 : -1];
typedef char apple_power_ioctl_assert_get_clim[
    (IOCTL_APPLE_POWER_GET_CHARGE_LIMIT == 0x00222020u) ? 1 : -1];
typedef char apple_power_ioctl_assert_set_led[
    (IOCTL_APPLE_POWER_SET_MAGSAFE_LED == 0x00222024u) ? 1 : -1];
typedef char apple_power_ioctl_assert_clim_req_sz[
    (sizeof(APPLE_POWER_CHARGE_LIMIT_REQ) == 16u) ? 1 : -1];
typedef char apple_power_ioctl_assert_clim_st_sz[
    (sizeof(APPLE_POWER_CHARGE_LIMIT_STATUS) == 32u) ? 1 : -1];
typedef char apple_power_ioctl_assert_led_req_sz[
    (sizeof(APPLE_POWER_MAGSAFE_LED_REQ) == 8u) ? 1 : -1];

#ifdef __cplusplus
}
#endif

#endif /* APPLE_POWER_IOCTL_H_ */
