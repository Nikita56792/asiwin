/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon SMC RTKit v12 Core Protocol, Battery Telemetry, Lid Switch,
 * Thermal Sensors, and Dual-Fan PID Controller with Fail-Safe Max-RPM Override.
 *
 * Pure freestanding C11 (zero libc, zero Windows headers, zero FPU/NEON ops).
 * Verified against Asahi m1n1 src/smc.c and live T8112/T6041 IODT:
 *   - T8112 SMC ASC:       0x23E400000 (size 0x6C000), Mailbox +0x8000, SRAM 0x23E050000
 *   - T8132 SMC ASC (M4):  0x38C600000 (size 0x88000), Mailbox +0x8000, SRAM 0x38C050000, EL2 SPI 725
 *   - T6040 SMC ASC (M4P): 0x50C600000 (size 0x88000), Mailbox +0x8000, SRAM 0x50C050000, IRQ 999 / SPI 725
 *   - T6041 SMC ASC (M4M): 0x50C600000 (size 0x88000), Mailbox +0x8000, SRAM 0x50C050000, IRQ 999 / SPI 725
 *   - RTKit Endpoint: 0x20 (supports warm attach to already-running m1n1 SMC RTKit)
 */

#ifndef APPLE_SMC_CORE_H_
#define APPLE_SMC_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Hardware Constants (from m1n1/src/smc.c & T8112/T6041 IODT)
 * ========================================================================== */
#define APPLE_SMC_T8112_BASE            0x23E400000ULL
#define APPLE_SMC_T8112_SIZE            0x6C000ULL
#define APPLE_SMC_T8112_MAILBOX_BASE    0x23E408000ULL
#define APPLE_SMC_T8112_SHMEM_PA        0x23FE6E000ULL
#define APPLE_SMC_T8112_SRAM_BASE       0x23E050000ULL
#define APPLE_SMC_T8112_SRAM_SIZE       0x4000ULL
/* Apple ASC v4/v6 Mailbox 4-IRQ offsets (Linux apple-mailbox.c / t8112.dtsi):
 *   +0 = send-empty     (A2I empty — ALWAYS level-high when idle -> IRQ STORM if connected!)
 *   +1 = send-not-empty (A2I non-empty)
 *   +2 = recv-empty     (I2A empty — ALWAYS level-high when idle -> IRQ STORM if connected!)
 *   +3 = recv-not-empty (I2A non-empty — ONLY valid RX interrupt line!) */
#define APPLE_SMC_MBOX_IRQ_SEND_EMPTY      0u
#define APPLE_SMC_MBOX_IRQ_SEND_NOT_EMPTY  1u
#define APPLE_SMC_MBOX_IRQ_RECV_EMPTY      2u
#define APPLE_SMC_MBOX_IRQ_RECV_NOT_EMPTY  3u

/* Live Mac14,2 T8112 ADT /arm-io/smc interrupts = [500, 499, 502, 501]:
 *   irqs[0]=500 (A2I send-empty), irqs[1]=499 (A2I send-not-full),
 *   irqs[2]=502 (I2A recv-empty -> permanently level-high when idle!),
 *   irqs[3]=501 (I2A recv-not-empty -> the ONLY valid RX interrupt!). */
#define APPLE_SMC_T8112_IRQ_BASE           499u
#define APPLE_SMC_T8112_IRQ_RECV_NOT_EMPTY 501u

/* EL2 hypervisor (m1n1 hv_win_msi.h: HV_WIN_PLAT_SMC0_SPI) deterministic remapped SPI
 * for M4-family SMC I2A recv-not-empty IRQ when native AIC3 vector >= 1020 or remapped. */
#define APPLE_SMC_EL2_REMAPPED_SPI         725u
#define APPLE_SMC_GICV3_MAX_SPI            1019u

/* Apple M4 (T8132 / Donan, H16): NUB/AON SMC ASC window + EL2 remapped SPI 725.
 * Runtime ACPI/EL2 MMIO & SRAM PA always supersede static defaults when present. */
#define APPLE_SMC_T8132_BASE               0x38C600000ULL
#define APPLE_SMC_T8132_SIZE               0x88000ULL
#define APPLE_SMC_T8132_MAILBOX_BASE       0x38C608000ULL
#define APPLE_SMC_T8132_SRAM_BASE          0x38C050000ULL
#define APPLE_SMC_T8132_SRAM_SIZE          0x4000ULL
#define APPLE_SMC_T8132_IRQ_BASE           0u
#define APPLE_SMC_T8132_IRQ_RECV_NOT_EMPTY APPLE_SMC_EL2_REMAPPED_SPI /* 725 */

/* Apple M4 Pro (T6040 / Brava Chop, H16): shares T6041 SMC ASC/Mbox/SRAM & IRQ 999 / SPI 725. */
#define APPLE_SMC_T6040_BASE               0x50C600000ULL
#define APPLE_SMC_T6040_SIZE               0x88000ULL
#define APPLE_SMC_T6040_MAILBOX_BASE       0x50C608000ULL
#define APPLE_SMC_T6040_SRAM_BASE          0x50C050000ULL
#define APPLE_SMC_T6040_SRAM_SIZE          0x4000ULL
#define APPLE_SMC_T6040_IRQ_BASE           996u
#define APPLE_SMC_T6040_IRQ_RECV_NOT_EMPTY (APPLE_SMC_T6040_IRQ_BASE + APPLE_SMC_MBOX_IRQ_RECV_NOT_EMPTY) /* 999 */

/* Apple M4 Max (T6041 / Brava, H16 / Mac16,5 live IODT): SMC ASC 0x50C600000, IRQ 999 / SPI 725. */
#define APPLE_SMC_T6041_BASE            0x50C600000ULL
#define APPLE_SMC_T6041_SIZE            0x88000ULL
#define APPLE_SMC_T6041_MAILBOX_BASE    0x50C608000ULL
#define APPLE_SMC_T6041_SRAM_BASE       0x50C050000ULL
#define APPLE_SMC_T6041_SRAM_SIZE       0x4000ULL
#define APPLE_SMC_T6041_IRQ_BASE           996u
#define APPLE_SMC_T6041_IRQ_RECV_NOT_EMPTY (APPLE_SMC_T6041_IRQ_BASE + APPLE_SMC_MBOX_IRQ_RECV_NOT_EMPTY) /* 999 */

/* Per-SoC SMC Hardware & IRQ Filter Profile */
typedef struct {
    uint32_t    soc_chip_id;          /* 0x8112, 0x8132, 0x6040, 0x6041 */
    const char *soc_name;
    uint64_t    asc_base;
    uint64_t    asc_size;
    uint64_t    mailbox_base;
    uint64_t    sram_base;
    uint64_t    sram_size;
    uint64_t    shmem_pa_hint;        /* Known live shmem PA hint (0 if dynamic/EL2-provided) */
    uint32_t    irq_base;             /* Native 4-IRQ mailbox base (0 if remapped-only) */
    uint32_t    irq_recv_not_empty;   /* Valid native I2A recv-not-empty IRQ */
    uint32_t    irq_el2_remapped_spi; /* Valid EL2 remapped SPI (725 on M4; 0 if unused) */
} apple_smc_soc_profile_t;

/* RTKit v11/v12 System & Application Endpoints (verified against m1n1/src/rtkit.c) */
#define APPLE_RTKIT_EP_MGMT             0x00u
#define APPLE_RTKIT_EP_CRASHLOG         0x01u
#define APPLE_RTKIT_EP_SYSLOG           0x02u
#define APPLE_RTKIT_EP_DEBUG            0x03u
#define APPLE_RTKIT_EP_IOREPORT         0x04u
#define APPLE_RTKIT_EP_OSLOG            0x08u
#define APPLE_SMC_ENDPOINT              0x20u

/* RTKit System Message Type Field (bits [59:52]) */
#define APPLE_RTKIT_MSG_TYPE_SHIFT      52u
#define APPLE_RTKIT_MSG_TYPE_MASK       0xFFu
#define APPLE_RTKIT_MSG_BUF_REQ         0x01u
#define APPLE_RTKIT_MSG_SYSLOG_LOG      0x05u
#define APPLE_RTKIT_MSG_IOREPORT_ACK8   0x08u
#define APPLE_RTKIT_MSG_IOREPORT_ACKC   0x0Cu
#define APPLE_RTKIT_MSG_OSLOG_INIT      0x01u
#define APPLE_RTKIT_MSG_OSLOG_ACK       0x02u
#define APPLE_RTKIT_OSLOG_TYPE_SHIFT    56u
#define APPLE_RTKIT_OSLOG_INIT_V12      0x10u
#define APPLE_RTKIT_OSLOG_ACK_V12       0x30u

#define APPLE_SMC_NUM_MSG_IDS           16u
#define APPLE_SMC_MAX_KEY_DATA_LEN      128u
#define APPLE_SMC_MAX_FANS              2u

/* SMC RTKit Command Opcodes (bits [7:0] of 64-bit RTKit message) */
#define APPLE_SMC_CMD_READ_KEY          0x10u
#define APPLE_SMC_CMD_WRITE_KEY         0x11u
#define APPLE_SMC_CMD_GET_KEY_BY_INDEX  0x12u
#define APPLE_SMC_CMD_GET_KEY_INFO      0x13u
#define APPLE_SMC_CMD_INITIALIZE        0x17u
#define APPLE_SMC_CMD_NOTIFICATION      0x18u
#define APPLE_SMC_CMD_RW_KEY            0x20u

/* SMC Async Notification Prefixes (bits [31:16] of notification code) */
#define APPLE_SMC_NOTE_POWER_PREFIX     0x7101u
#define APPLE_SMC_NOTE_BTN_PREFIX       0x7201u /* SMC_EV_BTN: bits[15:8]=subtype, bits[7:0]=state */
#define APPLE_SMC_NOTE_LID_EVENT_PREFIX 0x7203u /* SMC_EV_LID: real Apple Silicon lid open/close */
#define APPLE_SMC_NOTE_LID_PREFIX       0x7201u /* Legacy alias (subtype 0x00 only; see decode helpers) */

/* SMC_EV_BTN (0x7201xxxx) button subtypes (bits [15:8]) */
#define APPLE_SMC_BTN_POWER             0x01u   /* Desktop/legacy power button */
#define APPLE_SMC_BTN_TOUCHID           0x06u   /* MacBook Touch ID mechanical power button */

/* SMC RTKit Message Bitfields */
#define APPLE_SMC_MSG_TYPE_MASK         0xFFULL
#define APPLE_SMC_MSG_ID_SHIFT          12u
#define APPLE_SMC_MSG_ID_MASK           (0xFULL << APPLE_SMC_MSG_ID_SHIFT)
#define APPLE_SMC_MSG_SIZE_SHIFT        16u
#define APPLE_SMC_MSG_SIZE_MASK         (0xFFULL << APPLE_SMC_MSG_SIZE_SHIFT)
#define APPLE_SMC_MSG_KEY_SHIFT         32u
#define APPLE_SMC_MSG_KEY_MASK          (0xFFFFFFFFULL << APPLE_SMC_MSG_KEY_SHIFT)

#define APPLE_SMC_RESULT_CODE_MASK      0xFFULL
#define APPLE_SMC_RESULT_ID_SHIFT       12u
#define APPLE_SMC_RESULT_ID_MASK        (0xFULL << APPLE_SMC_RESULT_ID_SHIFT)
#define APPLE_SMC_RESULT_SIZE_SHIFT     16u
#define APPLE_SMC_RESULT_SIZE_MASK      (0xFFFFULL << APPLE_SMC_RESULT_SIZE_SHIFT)
#define APPLE_SMC_RESULT_VALUE_SHIFT    32u

/* ==========================================================================
 * FourCC Key Helpers & Standard Apple Silicon SMC Keys
 * ========================================================================== */
#define APPLE_SMC_FOURCC(a, b, c, d) \
    ((((uint32_t)(uint8_t)(a)) << 24) | \
     (((uint32_t)(uint8_t)(b)) << 16) | \
     (((uint32_t)(uint8_t)(c)) << 8)  | \
     ((uint32_t)(uint8_t)(d)))

/* General / System Keys */
#define APPLE_SMC_KEY_NKEY  APPLE_SMC_FOURCC('#', 'K', 'E', 'Y') /* Total SMC key count (ui32) */
#define APPLE_SMC_KEY_MSLD  APPLE_SMC_FOURCC('M', 'S', 'L', 'D') /* Lid switch (ui8: 0=open, 1=closed) */
#define APPLE_SMC_KEY_NTAP  APPLE_SMC_FOURCC('N', 'T', 'A', 'P') /* Enable async HID/button notifications (ui8) */
#define APPLE_SMC_KEY_BHLD  APPLE_SMC_FOURCC('b', 'H', 'L', 'D') /* Touch ID / power button held state (ui32 bit 0) */

/* Battery & Charger Keys */
#define APPLE_SMC_KEY_B0AV  APPLE_SMC_FOURCC('B', '0', 'A', 'V') /* Battery voltage (mV, ui16) */
#define APPLE_SMC_KEY_B0DV  APPLE_SMC_FOURCC('B', '0', 'D', 'V') /* Battery design/nominal voltage (mV, ui16) */
#define APPLE_SMC_KEY_B0AC  APPLE_SMC_FOURCC('B', '0', 'A', 'C') /* Battery current (mA, si16) */
#define APPLE_SMC_KEY_B0RM  APPLE_SMC_FOURCC('B', '0', 'R', 'M') /* Remaining cap (mAh, ui16) */
#define APPLE_SMC_KEY_B0FC  APPLE_SMC_FOURCC('B', '0', 'F', 'C') /* Full charge cap (mAh, ui16) */
#define APPLE_SMC_KEY_B0DC  APPLE_SMC_FOURCC('B', '0', 'D', 'C') /* Design cap (mAh, ui16) */
#define APPLE_SMC_KEY_B0CT  APPLE_SMC_FOURCC('B', '0', 'C', 'T') /* Cycle count (ui16) */
#define APPLE_SMC_KEY_B0ST  APPLE_SMC_FOURCC('B', '0', 'S', 'T') /* Battery status flags (legacy) */
#define APPLE_SMC_KEY_B0St  APPLE_SMC_FOURCC('B', '0', 'S', 't') /* Battery status flags (Apple Silicon) */
#define APPLE_SMC_KEY_BRSC  APPLE_SMC_FOURCC('B', 'R', 'S', 'C') /* Battery relative SoC % (ui16) */
#define APPLE_SMC_KEY_CH0C  APPLE_SMC_FOURCC('C', 'H', '0', 'C') /* Charging inhibit flags (ui8) */
#define APPLE_SMC_KEY_CH0B  APPLE_SMC_FOURCC('C', 'H', '0', 'B') /* Charging inhibit legacy fallback (ui8) */
#define APPLE_SMC_KEY_CHTE  APPLE_SMC_FOURCC('C', 'H', 'T', 'E') /* Charging inhibit Tahoe/Sequoia SMC (ui32) */
#define APPLE_SMC_KEY_CH0I  APPLE_SMC_FOURCC('C', 'H', '0', 'I') /* Charger adapter inhibit (ui8) */
#define APPLE_SMC_KEY_CHIS  APPLE_SMC_FOURCC('C', 'H', 'I', 'S') /* Charger In Status (ui32 LE, authoritative AC online) */
#define APPLE_SMC_KEY_CHCE  APPLE_SMC_FOURCC('C', 'H', 'C', 'E') /* Hardware Charger Present (ui8) */
#define APPLE_SMC_KEY_CHCC  APPLE_SMC_FOURCC('C', 'H', 'C', 'C') /* Hardware Charger Capable (ui8) */
#define APPLE_SMC_KEY_CHSC  APPLE_SMC_FOURCC('C', 'H', 'S', 'C') /* System Charging (ui8) */
#define APPLE_SMC_KEY_CH0R  APPLE_SMC_FOURCC('C', 'H', '0', 'R') /* No-power/adapter-inhibit flags (4B hex_ LE; ignore bit 8 BMS_BUSY) */
#define APPLE_SMC_KEY_CHNC  APPLE_SMC_FOURCC('C', 'H', 'N', 'C') /* No-charge flags (8B hex_ LE; bit 0=BATTERY_FULL, bit 23=BMS_BUSY) */
#define APPLE_SMC_KEY_BSFC  APPLE_SMC_FOURCC('B', 'S', 'F', 'C') /* Battery System Fully Charged (1B flag) */
#define APPLE_SMC_KEY_ACST  APPLE_SMC_FOURCC('A', 'C', 'S', 't') /* AC/boot status (4B hex_ LE; bit 1=CAN_BOOT_IBOOT) */
#define APPLE_SMC_KEY_ACLC  APPLE_SMC_FOURCC('A', 'C', 'L', 'C') /* MagSafe 3 LED control (ui8) */
#define APPLE_SMC_KEY_AC_N  APPLE_SMC_FOURCC('A', 'C', '-', 'N') /* AC adapter port count (ui8; static hw count on M4!) */
#define APPLE_SMC_KEY_AC_W  APPLE_SMC_FOURCC('A', 'C', '-', 'W') /* Active AC adapter port (si8, >0=AC) */
#define APPLE_SMC_KEY_ACIN  APPLE_SMC_FOURCC('A', 'C', 'I', 'N') /* AC present flag fallback (ui8) */

/* M4/Apple Silicon Charger & Battery Status Bitmasks */
#define APPLE_SMC_CH0R_BMS_BUSY_BIT      (1u << 8)
#define APPLE_SMC_CHNC_BATTERY_FULL_BIT  (1ULL << 0)
#define APPLE_SMC_CHNC_BMS_BUSY_BIT      (1ULL << 23)
#define APPLE_SMC_ACST_CAN_BOOT_IBOOT    (1u << 1)

/* Thermal Sensor Keys (Apple Silicon M1/M2/M3/M4 Tp* / Te* / Tg* + legacy TC0P / TG0P / TB*T) */
#define APPLE_SMC_KEY_TC0P  APPLE_SMC_FOURCC('T', 'C', '0', 'P') /* CPU proximity / die temp */
#define APPLE_SMC_KEY_TP01  APPLE_SMC_FOURCC('T', 'p', '0', '1') /* Apple Silicon P-core die 0 */
#define APPLE_SMC_KEY_TP02  APPLE_SMC_FOURCC('T', 'p', '0', '2') /* 3rd-of-triplet extrapolated peak (DO NOT poll!) */
#define APPLE_SMC_KEY_TP05  APPLE_SMC_FOURCC('T', 'p', '0', '5') /* Apple Silicon P-core die 1 */
#define APPLE_SMC_KEY_TP09  APPLE_SMC_FOURCC('T', 'p', '0', '9') /* Apple Silicon P-core die 2 */
#define APPLE_SMC_KEY_TP0D  APPLE_SMC_FOURCC('T', 'p', '0', 'D') /* Apple Silicon P-core die 3 */
#define APPLE_SMC_KEY_TP0H  APPLE_SMC_FOURCC('T', 'p', '0', 'H') /* Apple Silicon P-core die 4 */
#define APPLE_SMC_KEY_TP0L  APPLE_SMC_FOURCC('T', 'p', '0', 'L') /* Apple Silicon P-core die 5 */
#define APPLE_SMC_KEY_TP0f  APPLE_SMC_FOURCC('T', 'p', '0', 'f') /* Apple Silicon M2 P-core die (3rd-of-triplet on M4!) */
#define APPLE_SMC_KEY_TP0j  APPLE_SMC_FOURCC('T', 'p', '0', 'j') /* Apple Silicon M2 P-core die */
#define APPLE_SMC_KEY_TP0n  APPLE_SMC_FOURCC('T', 'p', '0', 'n') /* Apple Silicon M2 P-core die */
#define APPLE_SMC_KEY_TP0r  APPLE_SMC_FOURCC('T', 'p', '0', 'r') /* Apple Silicon M2 P-core die */
#define APPLE_SMC_KEY_TP1h  APPLE_SMC_FOURCC('T', 'p', '1', 'h') /* Apple Silicon M2 E-core die 0 */
#define APPLE_SMC_KEY_TP1t  APPLE_SMC_FOURCC('T', 'p', '1', 't') /* Apple Silicon M2 E-core die 1 */
#define APPLE_SMC_KEY_TP1p  APPLE_SMC_FOURCC('T', 'p', '1', 'p') /* Apple Silicon M2 E-core die 2 */
#define APPLE_SMC_KEY_TP1l  APPLE_SMC_FOURCC('T', 'p', '1', 'l') /* Apple Silicon M2 E-core die 3 */
#define APPLE_SMC_KEY_TE05  APPLE_SMC_FOURCC('T', 'e', '0', '5') /* Apple Silicon E-core die 0 (middle-of-triplet) */
#define APPLE_SMC_KEY_TE09  APPLE_SMC_FOURCC('T', 'e', '0', '9') /* Apple Silicon M4 T8132 E-core die (middle-of-triplet) */
#define APPLE_SMC_KEY_TE0H  APPLE_SMC_FOURCC('T', 'e', '0', 'H') /* Apple Silicon M4 T8132 E-core die (middle-of-triplet) */
#define APPLE_SMC_KEY_TE0S  APPLE_SMC_FOURCC('T', 'e', '0', 'S') /* Apple Silicon M4 T8132 E-core die (middle-of-triplet) */
#define APPLE_SMC_KEY_TP0V  APPLE_SMC_FOURCC('T', 'p', '0', 'V') /* Apple Silicon M4 T8132 P-core die (middle-of-triplet) */
#define APPLE_SMC_KEY_TP0Y  APPLE_SMC_FOURCC('T', 'p', '0', 'Y') /* Apple Silicon M4 T8132 P-core die (middle-of-triplet) */
#define APPLE_SMC_KEY_TP0b  APPLE_SMC_FOURCC('T', 'p', '0', 'b') /* Apple Silicon M4 T8132 P-core die (middle-of-triplet) */
#define APPLE_SMC_KEY_TP0e  APPLE_SMC_FOURCC('T', 'p', '0', 'e') /* Apple Silicon M4 T8132 P-core die (middle-of-triplet) */
#define APPLE_SMC_KEY_TP1B  APPLE_SMC_FOURCC('T', 'p', '1', 'B') /* Apple Silicon M4 T8132 P-core die (middle-of-triplet) */
#define APPLE_SMC_KEY_TP1F  APPLE_SMC_FOURCC('T', 'p', '1', 'F') /* Apple Silicon M4 T8132 P-core die (middle-of-triplet) */
#define APPLE_SMC_KEY_TP1R  APPLE_SMC_FOURCC('T', 'p', '1', 'R') /* Apple Silicon M4 T8132 P-core die (middle-of-triplet) */
#define APPLE_SMC_KEY_TVD0  APPLE_SMC_FOURCC('T', 'V', 'D', '0') /* Apple Silicon virtual die / SoC sensor */
#define APPLE_SMC_KEY_TCMb  APPLE_SMC_FOURCC('T', 'C', 'M', 'b') /* Apple Silicon SoC board / PMGR thermal sensor */
#define APPLE_SMC_KEY_TG0P  APPLE_SMC_FOURCC('T', 'G', '0', 'P') /* GPU proximity / die temp */
#define APPLE_SMC_KEY_TG04  APPLE_SMC_FOURCC('T', 'g', '0', '4') /* Apple Silicon M4 T8132 GPU die 0 */
#define APPLE_SMC_KEY_TG05  APPLE_SMC_FOURCC('T', 'g', '0', '5') /* Apple Silicon GPU die 0 */
#define APPLE_SMC_KEY_TG0C  APPLE_SMC_FOURCC('T', 'g', '0', 'C') /* Apple Silicon M4 T8132 GPU die 1 */
#define APPLE_SMC_KEY_TG0D  APPLE_SMC_FOURCC('T', 'g', '0', 'D') /* Apple Silicon GPU die 1 */
#define APPLE_SMC_KEY_TG0L  APPLE_SMC_FOURCC('T', 'g', '0', 'L') /* Apple Silicon GPU die 2 */
#define APPLE_SMC_KEY_TG0F  APPLE_SMC_FOURCC('T', 'g', '0', 'f') /* Apple Silicon M2 GPU die 0 */
#define APPLE_SMC_KEY_TG0j  APPLE_SMC_FOURCC('T', 'g', '0', 'j') /* Apple Silicon M2 GPU die 1 */
#define APPLE_SMC_KEY_TG16  APPLE_SMC_FOURCC('T', 'g', '1', '6') /* Apple Silicon M4 T8132 GPU die 2 */
#define APPLE_SMC_KEY_TG21  APPLE_SMC_FOURCC('T', 'g', '2', '1') /* Apple Silicon M4 T8132 GPU die 3 */
#define APPLE_SMC_KEY_TG33  APPLE_SMC_FOURCC('T', 'g', '3', '3') /* Apple Silicon M4 T8132 GPU die 4 */
#define APPLE_SMC_KEY_TB0T  APPLE_SMC_FOURCC('T', 'B', '0', 'T') /* Battery pack temp 0 */
#define APPLE_SMC_KEY_TB1T  APPLE_SMC_FOURCC('T', 'B', '1', 'T') /* Battery pack temp 1 */
#define APPLE_SMC_KEY_TB2T  APPLE_SMC_FOURCC('T', 'B', '2', 'T') /* Battery pack temp 2 */

/* Fan Control Keys */
#define APPLE_SMC_KEY_FNUM  APPLE_SMC_FOURCC('F', 'N', 'u', 'm') /* Number of fans (ui8) */
#define APPLE_SMC_KEY_F0AC  APPLE_SMC_FOURCC('F', '0', 'A', 'c') /* Fan 0 actual RPM */
#define APPLE_SMC_KEY_F0MN  APPLE_SMC_FOURCC('F', '0', 'M', 'n') /* Fan 0 min RPM */
#define APPLE_SMC_KEY_F0MX  APPLE_SMC_FOURCC('F', '0', 'M', 'x') /* Fan 0 max RPM */
#define APPLE_SMC_KEY_F0TG  APPLE_SMC_FOURCC('F', '0', 'T', 'g') /* Fan 0 target RPM */
#define APPLE_SMC_KEY_F0MD  APPLE_SMC_FOURCC('F', '0', 'M', 'd') /* Fan 0 mode (0=auto, 1=forced) */
#define APPLE_SMC_KEY_F1AC  APPLE_SMC_FOURCC('F', '1', 'A', 'c') /* Fan 1 actual RPM */
#define APPLE_SMC_KEY_F1MN  APPLE_SMC_FOURCC('F', '1', 'M', 'n') /* Fan 1 min RPM */
#define APPLE_SMC_KEY_F1MX  APPLE_SMC_FOURCC('F', '1', 'M', 'x') /* Fan 1 max RPM */
#define APPLE_SMC_KEY_F1TG  APPLE_SMC_FOURCC('F', '1', 'T', 'g') /* Fan 1 target RPM */
#define APPLE_SMC_KEY_F1MD  APPLE_SMC_FOURCC('F', '1', 'M', 'd') /* Fan 1 mode (0=auto, 1=forced) */

/* Keyboard Backlight Keys (Apple Silicon MacBook Air/Pro LKSB+LKSF + KSB0 fallback) */
#define APPLE_SMC_KEY_LKSB  APPLE_SMC_FOURCC('L', 'K', 'S', 'B') /* Keyboard backlight (2B BE 0x0000..0x0FFF) */
#define APPLE_SMC_KEY_LKSF  APPLE_SMC_FOURCC('L', 'K', 'S', 'F') /* Keyboard backlight fade ms (2B BE) */
#define APPLE_SMC_KEY_KSB0  APPLE_SMC_FOURCC('K', 'S', 'B', '0') /* Legacy keyboard backlight fallback */

#define APPLE_SMC_KBD_BL_MAX_RAW         0x0FFFu
#define APPLE_SMC_KBD_BL_DEFAULT_FADE_MS 250u
#define APPLE_SMC_KBD_BL_SLEEP_FADE_MS   150u
#define APPLE_SMC_KBD_BL_WAKE_FADE_MS    300u

/* Ambient Light Sensor (ALS) Keys */
#define APPLE_SMC_KEY_ALSL  APPLE_SMC_FOURCC('A', 'L', 'S', 'L') /* Apple Silicon ALS lux (flt/ui32/ui16) */
#define APPLE_SMC_KEY_ALSC  APPLE_SMC_FOURCC('A', 'L', 'S', 'C') /* ALS calibrated fallback */
#define APPLE_SMC_KEY_ALI0  APPLE_SMC_FOURCC('A', 'L', 'I', '0') /* Legacy ALS sensor 0 fallback */

/* SMC Data Type FourCCs */
#define APPLE_SMC_TYPE_UI8  APPLE_SMC_FOURCC('u', 'i', '8', ' ')
#define APPLE_SMC_TYPE_UI16 APPLE_SMC_FOURCC('u', 'i', '1', '6')
#define APPLE_SMC_TYPE_SI16 APPLE_SMC_FOURCC('s', 'i', '1', '6')
#define APPLE_SMC_TYPE_UI32 APPLE_SMC_FOURCC('u', 'i', '3', '2')
#define APPLE_SMC_TYPE_SI32 APPLE_SMC_FOURCC('s', 'i', '3', '2')
#define APPLE_SMC_TYPE_SP78 APPLE_SMC_FOURCC('s', 'p', '7', '8')
#define APPLE_SMC_TYPE_FLT  APPLE_SMC_FOURCC('f', 'l', 't', ' ')
#define APPLE_SMC_TYPE_FPE2 APPLE_SMC_FOURCC('f', 'p', 'e', '2')
#define APPLE_SMC_TYPE_HEX  APPLE_SMC_FOURCC('h', 'e', 'x', '_')
#define APPLE_SMC_TYPE_FLAG APPLE_SMC_FOURCC('f', 'l', 'a', 'g')

/* ==========================================================================
 * Status Codes
 * ========================================================================== */
typedef enum {
    APPLE_SMC_OK              = 0,
    APPLE_SMC_ERR_INVALID_ARG = -1,
    APPLE_SMC_ERR_NOT_INIT    = -2,
    APPLE_SMC_ERR_IO          = -3,
    APPLE_SMC_ERR_TIMEOUT     = -4,
    APPLE_SMC_ERR_KEY_NOT_FND = -5,
    APPLE_SMC_ERR_BAD_DATA    = -6,
    APPLE_SMC_ERR_PROTO       = -7
} apple_smc_status_t;

/* ==========================================================================
 * RTKit Mailbox & Shared SRAM Transport Abstraction
 * ========================================================================== */
typedef struct {
    int  (*send_msg)(void *ctx, uint8_t endpoint, uint64_t msg);
    int  (*recv_msg)(void *ctx, uint8_t *out_endpoint, uint64_t *out_msg);
    int  (*shmem_read)(void *ctx, uint64_t shmem_addr, void *dst, size_t len);
    int  (*shmem_write)(void *ctx, uint64_t shmem_addr, const void *src, size_t len);
    void (*on_notification)(void *ctx, uint32_t notification_code);
    void *ctx;
    /* Optional microsecond delay hook for bounded polling (nullable). */
    void (*udelay)(void *ctx, uint32_t usec);
} apple_smc_transport_ops_t;

typedef struct {
    uint8_t  size;
    uint32_t type_fourcc;
    uint8_t  flags;
} apple_smc_key_info_t;

#define APPLE_SMC_CPU_TEMP_KEY_COUNT    26u
#define APPLE_SMC_GPU_TEMP_KEY_COUNT    11u
#define APPLE_SMC_BATT_TEMP_KEY_COUNT   3u
#define APPLE_SMC_THERM_CACHE_COUNT     (APPLE_SMC_CPU_TEMP_KEY_COUNT + \
                                         APPLE_SMC_GPU_TEMP_KEY_COUNT + \
                                         APPLE_SMC_BATT_TEMP_KEY_COUNT)

typedef char apple_smc_cpu_mask_fits_assert[(APPLE_SMC_CPU_TEMP_KEY_COUNT <= 32u) ? 1 : -1];
typedef char apple_smc_gpu_mask_fits_assert[(APPLE_SMC_GPU_TEMP_KEY_COUNT <= 32u) ? 1 : -1];
typedef char apple_smc_batt_mask_fits_assert[(APPLE_SMC_BATT_TEMP_KEY_COUNT <= 8u) ? 1 : -1];

typedef struct {
    uint32_t type_fourcc;
    uint8_t  size;
    bool     valid;
} apple_smc_therm_key_cache_t;

typedef struct {
    apple_smc_transport_ops_t   ops;
    uint64_t                    shmem_addr;
    uint8_t                     next_msg_id;
    uint32_t                    last_notification;
    uint64_t                    notification_count;
    uint32_t                    rtkit_sys_acks;
    uint32_t                    cpu_temp_absent_mask;
    uint32_t                    gpu_temp_absent_mask;
    uint8_t                     batt_temp_absent_mask;
    apple_smc_therm_key_cache_t therm_key_cache[APPLE_SMC_THERM_CACHE_COUNT];
    bool                        m4_cpu_keys_present;
    bool                      batt_temp_absent;
    bool                      lid_valid;
    bool                      lid_closed;
    /* Touch ID / power button async & live bHLD state */
    bool                      pwrbtn_valid;
    bool                      pwrbtn_pressed;
    uint32_t                  pwrbtn_press_count;
    bool                      bhld_absent;
    bool                      ntap_absent;
    /* Keyboard backlight state & absent-key cache */
    bool                      kbd_lksb_absent;
    bool                      kbd_ksb0_absent;
    bool                      kbd_fade_absent;
    uint8_t                   kbd_ksb0_size;       /* 0=unprobed, 1=1B, 2=2B BE */
    bool                      kbd_bl_level_valid;
    uint8_t                   kbd_bl_level;        /* Last known active brightness (0..255) */
    bool                      kbd_bl_suspended;    /* True while dimmed by lid-close or D0Exit */
    uint8_t                   kbd_bl_saved_level;  /* Saved level to restore on lid-open / D0Entry */
    /* Ambient Light Sensor (ALS) absent-key cache & last reading */
    uint8_t                   als_absent_mask;     /* Bit 0=ALSL, Bit 1=ALSC, Bit 2=ALI0 */
    bool                      als_valid;
    uint32_t                  last_als_lux;
    bool                      warm_attached;
    bool                      rtkit_crashed;
    bool                      initialized;
} apple_smc_dev_t;

/* ==========================================================================
 * Battery Telemetry (Direct Mapping to Windows BATTERY_STATUS)
 * ========================================================================== */
#define APPLE_BATT_POWER_ON_LINE    0x00000001u /* BATTERY_POWER_ON_LINE */
#define APPLE_BATT_DISCHARGING      0x00000002u /* BATTERY_DISCHARGING */
#define APPLE_BATT_CHARGING         0x00000004u /* BATTERY_CHARGING */
#define APPLE_BATT_CRITICAL         0x00000008u /* BATTERY_CRITICAL */

typedef struct {
    uint32_t power_state;            /* Bitmask of APPLE_BATT_* flags */
    uint32_t voltage_mv;             /* From B0AV */
    int32_t  current_ma;             /* Signed from B0AC (+charging, -discharging) */
    uint32_t remaining_mah;          /* From B0RM */
    uint32_t full_charge_mah;        /* From B0FC */
    uint32_t design_capacity_mah;    /* From B0DC (falls back to B0FC if absent) */
    uint32_t capacity_mwh;           /* Computed mWh for Windows BATTERY_STATUS.Capacity */
    uint32_t full_charge_mwh;        /* Computed full mWh */
    uint32_t design_capacity_mwh;    /* Computed design mWh */
    uint32_t cycle_count;            /* From B0CT */
    int32_t  rate_mw;                /* Signed mW (+charging, -discharging) */
    uint32_t soc_pct;                /* State of charge 0..100% */
    uint32_t estimated_runtime_sec;  /* 0xFFFFFFFF if AC / charging / unknown */
    uint16_t battery_status_raw;     /* From B0ST */
    uint8_t  charge_inhibit;         /* From CH0C */
    uint8_t  charger_inhibit;        /* From CH0I */
    uint8_t  ac_adapter_count;       /* From AC-N */
    bool     ac_online;
    bool     charging_inhibited;
    bool     battery_present;
} apple_battery_status_t;

/* ==========================================================================
 * Thermal Telemetry (Deci-Celsius & Windows Tenths-of-Kelvin)
 * ========================================================================== */
#define APPLE_THERMAL_MIN_VALID_DC        (-400)  /* -40.0 C */
#define APPLE_THERMAL_MAX_VALID_DC        1300    /* 130.0 C */
#define APPLE_THERMAL_GPU_MIN_VALID_DC    100     /*  10.0 C (ignore powered-off Tg* < 10 C placeholders) */
#define APPLE_THERMAL_ACPI_CRIT_DC        1200    /* 120.0 C sustained critical runaway threshold */
#define APPLE_THERMAL_ACPI_CRIT_SAMPLES   5u      /* 5 consecutive 1 s samples >= 120.0 C */
#define APPLE_THERMAL_ACPI_SAFE_CAP_DK    3812u   /* 108.0 C normal clamp (never trips TZ00._CRT) */
#define APPLE_THERMAL_ACPI_MIN_DK         2732u   /*   0.0 C lower EL2 TMPC bound */
#define APPLE_THERMAL_ACPI_MAX_DK         4032u   /* 130.0 C upper EL2 TMPC bound */
#define APPLE_THERMAL_CRITICAL_DC         950     /*  95.0 C soft throttle / fan fail-safe */
#define APPLE_THERMAL_HARD_GUARD_DC       1050    /* 105.0 C hard thermal guard floor */
#define APPLE_THERMAL_FANLESS_START_DC    850     /*  85.0 C M1/M2 fanless onset (100%) */
#define APPLE_THERMAL_FANLESS_MID_DC      950     /*  95.0 C M1/M2 fanless slope point (75%) */
#define APPLE_THERMAL_FANLESS_HIGH_DC     1020    /* 102.0 C M1/M2 fanless slope point (45%) */
#define APPLE_THERMAL_FANLESS_MAX_DC      1060    /* 106.0 C M1/M2 fanless floor (30%) */
#define APPLE_THERMAL_M4_FANLESS_START_DC 940     /*  94.0 C M4 fanless onset (100%) */
#define APPLE_THERMAL_M4_FANLESS_MID_DC   1020    /* 102.0 C M4 fanless slope point (75%) */
#define APPLE_THERMAL_M4_FANLESS_HIGH_DC  1080    /* 108.0 C M4 fanless slope point (50%) */
#define APPLE_THERMAL_M4_FANLESS_MAX_DC   1120    /* 112.0 C M4 fanless floor (35%) */
#define APPLE_THERMAL_M4_FANLESS_HIGH_PCT 50u
#define APPLE_THERMAL_M4_FANLESS_FLOOR_PCT 35u
#define APPLE_THERMAL_GPU_SOAK_OFFSET_DC  50      /*   5.0 C GPU soak offset: max(cpu_ema, gpu_ema - 5 C) */
#define APPLE_THERMAL_FANLESS_HYST_DC     30      /*   3.0 C fanless recovery hysteresis */
#define APPLE_SMC_ATTACH_FAIL_CEILING_PCT 70u     /* Safe 70% balanced clock on SMC attach failure */
#define APPLE_BATT_DEFAULT_NOMINAL_MV     11400u  /* 3-cell Li-Ion nominal voltage fallback (mV) */
#define APPLE_BATT_UNKNOWN_CAPACITY       0xFFFFFFFFu
#define APPLE_BATT_UNKNOWN_RATE           INT32_MIN /* Windows BATTERY_UNKNOWN_RATE (0x80000000) */

typedef struct {
    int32_t  ema_deci_c;       /* Smoothed CPU temperature in tenths of C */
    int32_t  last_raw_dc;      /* Most recent clamped raw CPU sample (0.1 C) */
    uint32_t last_output_dk;   /* Most recent filtered+guarded output in deci-Kelvin */
    uint32_t crit_streak;      /* Consecutive samples >= APPLE_THERMAL_ACPI_CRIT_DC (120.0 C) */
    bool     seeded;           /* True after first valid sample seeds EMA */
} apple_thermal_acpi_filter_t;

typedef struct {
    int32_t  cpu_deci_c;       /* CPU die peak temperature (tenths of C, e.g. 655 = 65.5 C) */
    int32_t  gpu_deci_c;       /* GPU die peak temperature (tenths of C) */
    int32_t  battery_deci_c;   /* Battery pack temperature (tenths of C) */
    int32_t  peak_deci_c;      /* max(cpu, gpu) */
    uint32_t cpu_deci_kelvin;  /* Windows thermal zone tenths-of-Kelvin */
    uint32_t gpu_deci_kelvin;
    uint32_t battery_deci_kelvin;
    bool     cpu_valid;
    bool     gpu_valid;
    bool     battery_valid;
} apple_thermal_snapshot_t;

/* ==========================================================================
 * Dual-Fan PID Controller + Fail-Safe Max-RPM Override + Fanless Throttling
 * ========================================================================== */
typedef struct {
    uint32_t min_rpm;
    uint32_t max_rpm;
    uint32_t actual_rpm;
    uint32_t target_rpm;
    bool     forced_mode;
} apple_fan_channel_t;

typedef struct {
    int32_t  target_temp_dc;       /* PID setpoint (default 600 = 60.0 C) */
    int32_t  critical_temp_dc;     /* Fail-safe max-RPM threshold (default 950 = 95.0 C) */
    int32_t  hard_guard_temp_dc;   /* Hard thermal guard threshold (default 1050 = 105.0 C) */
    int32_t  fanless_start_dc;     /* Fanless onset -> 100% (M2: 850, M4: 940) */
    int32_t  fanless_mid_dc;       /* Fanless 75% point (M2: 950, M4: 1020; 0 = derive from critical) */
    int32_t  fanless_high_dc;      /* Fanless high slope point (M2: 1020->45%, M4: 1080->50%) */
    int32_t  fanless_max_dc;       /* Fanless floor threshold (M2: 1060->30%, M4: 1120->35%) */
    uint32_t fanless_high_pct;     /* Fanless ceiling % at fanless_high_dc (M2: 45, M4: 50) */
    uint32_t fanless_floor_pct;    /* Fanless floor % at >= fanless_max_dc (M2: 30, M4: 35) */
    bool     is_m4_fanless;        /* True on fanless M4 T8132 (selects 94/102/108/112 C curve) */
    int32_t  kp_q8;                /* Proportional gain (RPM per dC, Q8 fixed-point) */
    int32_t  ki_q8;                /* Integral gain (Q8 fixed-point) */
    int32_t  kd_q8;                /* Derivative gain (Q8 fixed-point) */
    uint32_t max_slew_rpm_per_step;/* Max normal RPM slew per tick (bypassed on fail-safe!) */
} apple_fan_pid_config_t;

typedef struct {
    uint8_t                fan_count;   /* 0 = fanless (M2 Air T8112 / M4 Air T8132), 1..2 = MacBook Pro */
    apple_fan_channel_t    fans[APPLE_SMC_MAX_FANS];
    apple_fan_pid_config_t cfg;
    int32_t                integral_acc;
    int32_t                prev_error_dc;
    bool                   has_prev_error;
    bool                   failsafe_active;
    bool                   hard_guard_active;
    uint32_t               sensor_fail_streak;
    uint32_t               recommended_dvfs_ceiling_pct; /* Output fed to apple_dvfs_pep */
    int32_t                fanless_effective_peak_dc;    /* Hysteresis-filtered fanless peak temp */
    bool                   fanless_throttling;           /* True while fanless throttle engaged */
    int32_t                cpu_ema_dc;                   /* EMA-smoothed CPU die temp (0.1 C) */
    bool                   cpu_ema_seeded;
    int32_t                gpu_ema_dc;                   /* EMA-smoothed GPU die temp (0.1 C) */
    bool                   gpu_ema_seeded;
    int32_t                last_weighted_temp_dc;        /* max(cpu_ema, gpu_ema - 5.0 C) */
    bool                   initialized;
} apple_fan_ctrl_t;

/* ==========================================================================
 * Touch ID Mechanical Power Button Edge & Debounce Tracker
 * ========================================================================== */
#define APPLE_SMC_PWRBTN_DEFAULT_DEBOUNCE_MS    300u

typedef struct {
    bool     enabled;          /* Registry TouchIdPowerButton DWORD (default true) */
    bool     has_baseline;     /* True once initial hardware state observed */
    bool     held;             /* Last observed button held state */
    bool     has_triggered;    /* True after first accepted press edge */
    uint64_t last_trigger_ms;  /* Monotonic ms timestamp of last accepted press edge */
    uint32_t debounce_ms;      /* Minimum ms between consecutive accepted pulses */
    uint32_t pulse_count;      /* Count of rising edges requesting PWRB pulse */
    uint32_t debounced_count;  /* Count of rising edges suppressed by debounce */
    bool     initialized;
} apple_smc_pwrbtn_t;

/* ==========================================================================
 * Battery Charge Limit (CH0C) & MagSafe 3 LED (ACLC) Hysteresis Controller
 * ========================================================================== */
#define APPLE_SMC_CHARGE_LIMIT_MIN_PCT          50u
#define APPLE_SMC_CHARGE_LIMIT_MAX_PCT          100u
#define APPLE_SMC_CHARGE_LIMIT_DEFAULT_HYST_PCT 5u
#define APPLE_SMC_CHARGE_LIMIT_MIN_HYST_PCT     1u
#define APPLE_SMC_CHARGE_LIMIT_MAX_HYST_PCT     20u
#define APPLE_SMC_CHARGE_LIMIT_FLAG_SYNC_LED    0x00000001u

#define APPLE_SMC_MAGSAFE_LED_AUTO              0u
#define APPLE_SMC_MAGSAFE_LED_OFF               1u
#define APPLE_SMC_MAGSAFE_LED_GREEN             2u
#define APPLE_SMC_MAGSAFE_LED_AMBER             3u
#define APPLE_SMC_MAGSAFE_LED_ERROR_BLINK       4u
#define APPLE_SMC_MAGSAFE_LED_UNSUPPORTED       0xFFu

typedef struct {
    uint32_t limit_pct;        /* 0 = disabled, or 50..100 */
    uint32_t hysteresis_pct;   /* 1..20 (default 5) */
    uint32_t flags;            /* bit 0 = APPLE_SMC_CHARGE_LIMIT_FLAG_SYNC_LED */
    bool     inhibiting;       /* True while CH0C/CHTE actively inhibiting charge */
    bool     ch0c_modified;    /* True if driver wrote CH0C/CHTE!=0 (fail-safe clear on unload) */
    bool     chte_mode;        /* True when SMC firmware uses 4-byte CHTE instead of 1-byte CH0C */
    bool     ch0b_mode;        /* True when SMC firmware uses 1-byte CH0B fallback */
    bool     aclc_probed;      /* True after ACLC key support probed */
    bool     aclc_supported;   /* True if ACLC key exists on this Mac */
    bool     aclc_modified;    /* True if driver wrote ACLC!=0 (fail-safe restore on unload) */
    bool     aclc_manual;      /* True while user holds manual MagSafe LED override */
    uint8_t  ch0c_raw;         /* Last read/written CH0C byte */
    uint8_t  aclc_raw;         /* Last read/written ACLC byte (0xFF if unsupported) */
    uint32_t last_soc_pct;     /* Last observed battery SoC % */
    bool     initialized;
} apple_charge_limit_t;

/* ==========================================================================
 * Keyboard Auto-Backlight Manual Override (F5/F6) Yield Tracker
 * ========================================================================== */
typedef struct {
    bool     auto_enabled;
    bool     last_written_valid;
    uint8_t  last_written_level;
    uint32_t manual_yield_count;
} apple_kbd_auto_bl_t;

/* ==========================================================================
 * Public API
 * ========================================================================== */

/* FourCC string helper (writes 4 chars + NUL into out[5]). */
void apple_smc_fourcc_to_str(uint32_t key, char out[5]);

/* Pure-integer SMC value codecs (no FPU instructions). */
bool     apple_smc_decode_sp78_dc(const uint8_t bytes[2], int32_t *out_deci_c);
bool     apple_smc_decode_flt_dc(const uint8_t bytes[4], int32_t *out_deci_c);
bool     apple_smc_decode_flt_u32(const uint8_t bytes[4], uint32_t *out_val);
void     apple_smc_encode_flt_u32(uint32_t val, uint8_t out_bytes[4]);
uint32_t apple_smc_dc_to_deci_kelvin(int32_t deci_c);

/* EMA smoothing + 5-sample sustained >= 120.0 C critical guard for EL2 ACPI TMPC (0xF4008018). */
void     apple_thermal_acpi_filter_init(apple_thermal_acpi_filter_t *flt);
uint32_t apple_thermal_filter_acpi_dk(apple_thermal_acpi_filter_t *flt, int32_t raw_dc);
uint32_t apple_thermal_filter_get_acpi_dk(const apple_thermal_acpi_filter_t *flt);

/* Core SMC RTKit session & key operations. */
apple_smc_status_t apple_smc_init(apple_smc_dev_t *smc, const apple_smc_transport_ops_t *ops);

/*
 * Warm-attach to an already-running SMC RTKit (e.g., booted by m1n1 for MTP GPIO gP08).
 * NEVER resets the SMC ASC CPU. Drains stale I2A messages (acknowledging RTKit SYSLOG/
 * IOREPORT so firmware never stalls) and either validates a known SRAM window via
 * lightweight key probe or sends idempotent SMC_CMD_INITIALIZE if known_shmem_addr == 0.
 */
apple_smc_status_t apple_smc_attach_running(apple_smc_dev_t *smc,
                                            const apple_smc_transport_ops_t *ops,
                                            uint64_t known_shmem_addr);

/*
 * Locate the exact SMC shared-memory buffer address inside a mapped SRAM aperture
 * (e.g., 0x23E050000..0x23E053FFF on T8112) using read-only SMC_CMD_GET_KEY_INFO
 * probes so warm-attach never relies on shmem living at offset 0 and never has to
 * disturb m1n1's running SMC session with a duplicate SMC_CMD_INITIALIZE.
 */
apple_smc_status_t apple_smc_resolve_shmem_in_window(apple_smc_dev_t *smc,
                                                     uint64_t sram_base,
                                                     size_t sram_size);

apple_smc_status_t apple_smc_get_key_info(apple_smc_dev_t *smc,
                                          uint32_t key,
                                          apple_smc_key_info_t *out_info);
apple_smc_status_t apple_smc_read_key(apple_smc_dev_t *smc,
                                      uint32_t key,
                                      void *buf,
                                      size_t buf_len,
                                      size_t *out_read_len);
apple_smc_status_t apple_smc_write_key(apple_smc_dev_t *smc,
                                       uint32_t key,
                                       const void *buf,
                                       size_t len);

/* High-level Battery, Lid Switch & Thermal Telemetry. */
apple_smc_status_t apple_smc_read_battery(apple_smc_dev_t *smc, apple_battery_status_t *out_batt);
apple_smc_status_t apple_smc_read_lid_state(apple_smc_dev_t *smc, bool *out_lid_closed);
apple_smc_status_t apple_smc_read_thermals(apple_smc_dev_t *smc, apple_thermal_snapshot_t *out_therm);

/* Non-blocking drain of unsolicited RTKit system messages & SMC async notifications (for IRQ DPC/WI). */
apple_smc_status_t apple_smc_drain_notifications(apple_smc_dev_t *smc, uint32_t *out_drained);

/* Decode SMC async lid (0x7203xxxx / legacy 0x720100xx) and button (0x7201xxxx) notifications. */
bool apple_smc_decode_lid_notification(uint32_t note, bool *out_lid_closed);
bool apple_smc_decode_btn_notification(uint32_t note, uint8_t *out_subtype, bool *out_pressed);

/* Enable async SMC HID/button notifications (NTAP = 1) and read live Touch ID button (bHLD bit 0). */
apple_smc_status_t apple_smc_enable_notifications(apple_smc_dev_t *smc);
apple_smc_status_t apple_smc_read_pwrbtn_held(apple_smc_dev_t *smc, bool *out_held);

/* Touch ID mechanical power button edge & debounce tracker (0 -> 1 triggers ONE PWRB pulse). */
void apple_smc_pwrbtn_init(apple_smc_pwrbtn_t *pb, bool enabled, uint32_t debounce_ms);
void apple_smc_pwrbtn_seed_baseline(apple_smc_pwrbtn_t *pb, bool initial_held);
bool apple_smc_pwrbtn_update(apple_smc_pwrbtn_t *pb, bool is_held, uint64_t now_ms);
bool apple_smc_pwrbtn_on_notification(apple_smc_pwrbtn_t *pb, uint32_t note, uint64_t now_ms);

/* Battery Charge Limit (CH0C) + MagSafe 3 LED (ACLC) hysteresis & fail-safe restore controller. */
void               apple_charge_limit_init(apple_charge_limit_t *clim);
void               apple_charge_limit_probe_hw(apple_charge_limit_t *clim, apple_smc_dev_t *smc);
apple_smc_status_t apple_charge_limit_configure(apple_charge_limit_t *clim,
                                                apple_smc_dev_t *smc,
                                                uint32_t limit_pct,
                                                uint32_t hysteresis_pct,
                                                uint32_t flags);
apple_smc_status_t apple_charge_limit_update(apple_charge_limit_t *clim,
                                             apple_smc_dev_t *smc,
                                             bool ac_online,
                                             uint32_t soc_pct);
apple_smc_status_t apple_charge_limit_set_magsafe_led(apple_charge_limit_t *clim,
                                                      apple_smc_dev_t *smc,
                                                      uint32_t mode);
apple_smc_status_t apple_charge_limit_failsafe_restore(apple_charge_limit_t *clim,
                                                       apple_smc_dev_t *smc);

/* Keyboard auto-backlight yield helper (detects manual F5/F6 change on EL2 0xF4008004). */
void apple_kbd_auto_bl_init(apple_kbd_auto_bl_t *bl, bool auto_enabled);
void apple_kbd_auto_bl_set_enabled(apple_kbd_auto_bl_t *bl, bool auto_enabled);
void apple_kbd_auto_bl_record_write(apple_kbd_auto_bl_t *bl, uint8_t written_level);
bool apple_kbd_auto_bl_check_yield(apple_kbd_auto_bl_t *bl, uint32_t current_hw_raw);

/* Evaluate Windows BATTERY_NOTIFY thresholds against newly polled battery status. */
bool apple_smc_battery_should_notify(bool notify_enabled,
                                     uint32_t notify_power_state,
                                     uint32_t notify_low_cap_mwh,
                                     uint32_t notify_high_cap_mwh,
                                     bool prev_valid,
                                     uint32_t prev_power_state,
                                     uint32_t prev_cap_mwh,
                                     uint32_t cur_power_state,
                                     uint32_t cur_cap_mwh);

/* Keyboard Backlight Control (LKSB 2B BE 0x0000..0x0FFF + LKSF fade ms, KSB0 fallback). */
uint16_t           apple_smc_kbd_level_to_raw12(uint8_t level_0_255);
uint8_t            apple_smc_kbd_raw12_to_level(uint16_t raw12);
apple_smc_status_t apple_smc_set_kbd_backlight(apple_smc_dev_t *smc,
                                               uint8_t level_0_255,
                                               uint16_t fade_ms);
apple_smc_status_t apple_smc_get_kbd_backlight(apple_smc_dev_t *smc,
                                               uint8_t *out_level_0_255);
apple_smc_status_t apple_smc_kbd_backlight_suspend(apple_smc_dev_t *smc, uint16_t fade_ms);
apple_smc_status_t apple_smc_kbd_backlight_resume(apple_smc_dev_t *smc, uint16_t fade_ms);
apple_smc_status_t apple_smc_sync_lid_backlight(apple_smc_dev_t *smc,
                                                bool lid_closed,
                                                uint16_t fade_ms);

/* Ambient Light Sensor (ALSL / ALSC / ALI0 with absent-key cache) & Auto-Backlight Curve. */
apple_smc_status_t apple_smc_read_als_lux(apple_smc_dev_t *smc, uint32_t *out_lux);
uint8_t            apple_smc_compute_auto_kbd_level(uint32_t lux);
uint8_t            apple_smc_compute_auto_display_level(uint32_t lux);

/* Dual-Fan PID Controller + Fail-Safe Max-RPM + Fanless Thermal Throttling. */
void apple_fan_ctrl_default_config(apple_fan_pid_config_t *cfg);
void apple_fan_ctrl_config_for_soc(apple_fan_pid_config_t *cfg, uint32_t soc_chip_id);

apple_smc_status_t apple_fan_ctrl_init(apple_fan_ctrl_t *ctrl,
                                       apple_smc_dev_t *smc,
                                       const apple_fan_pid_config_t *cfg);

/* Update CPU/GPU EMA temperatures and return weighted effective temp:
 * max(cpu_ema, gpu_ema - 5.0 C) when both CPU & GPU are valid. */
int32_t apple_fan_ctrl_update_ema_temp(apple_fan_ctrl_t *ctrl,
                                       const apple_thermal_snapshot_t *therm);

/* Evaluate fanless thermal curve using EMA-smoothed, GPU-weighted thermal snapshot. */
uint32_t apple_fan_ctrl_eval_fanless_snapshot(apple_fan_ctrl_t *ctrl,
                                              const apple_thermal_snapshot_t *therm,
                                              bool sensor_failed);

/* Restore SMC automatic firmware fan control (F*Md = 0); no-op on fanless Macs. */
apple_smc_status_t apple_fan_ctrl_restore_auto(apple_fan_ctrl_t *ctrl,
                                               apple_smc_dev_t *smc);

/*
 * Run one thermal control step:
 *  - Reads CPU/GPU/Battery thermals via SMC
 *  - If fan_count > 0: runs PID or immediately engages FAIL-SAFE MAX-RPM if
 *    sensor read fails OR peak temperature >= critical_temp_dc (95.0 C).
 *  - At >= hard_guard_temp_dc (105.0 C): engages hard thermal guard floor.
 *  - If fan_count == 0 (fanless M2 Air): skips all fan writes and computes
 *    progressive DVFS thermal ceiling (0..100%).
 */
apple_smc_status_t apple_fan_ctrl_step(apple_fan_ctrl_t *ctrl,
                                       apple_smc_dev_t *smc,
                                       apple_thermal_snapshot_t *out_therm);

/*
 * Evaluate the macOS-grade fanless DVFS ceiling curve (85 -> 95 -> 102 -> 106 C
 * with recovery hysteresis) directly from an external temperature reading (e.g.,
 * EL2 telemetry fallback when SMC RTKit attach fails).
 */
uint32_t apple_fan_ctrl_eval_fanless_temp(apple_fan_ctrl_t *ctrl,
                                          int32_t peak_deci_c,
                                          bool sensor_failed);

/* Lookup explicit per-SoC SMC profile by chip ID (0x8112/0x8132/0x6040/0x6041) or ASC/Mailbox PA. */
const apple_smc_soc_profile_t *apple_smc_get_soc_profile(uint32_t soc_chip_id);
const apple_smc_soc_profile_t *apple_smc_lookup_profile_by_pa(uint64_t asc_or_mbox_pa);

/*
 * Validate whether a raw ACPI interrupt vector for SMC0 is a true I2A
 * recv-not-empty IRQ (T8112 SPI 501, T6040/T6041 SPI 999, or M4 EL2 remapped
 * SPI 725) rather than a send-side or *_empty level-high-at-idle storm line
 * (499/500/502 or 996..998) or an out-of-range GICv3 vector (>1019).
 */
bool apple_smc_is_valid_rx_irq(uint64_t asc_or_mbox_pa, uint32_t raw_irq_vector);
bool apple_smc_is_valid_rx_irq_for_soc(uint32_t soc_chip_id,
                                       uint64_t asc_or_mbox_pa,
                                       uint32_t raw_irq_vector);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_SMC_CORE_H_ */
