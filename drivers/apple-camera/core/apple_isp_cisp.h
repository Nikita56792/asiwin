/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_isp_cisp.h - Real Apple Silicon ASC7 CISP & Multi-DART-T8110 Core
 *
 * Implements the real Apple T8112 (Mac14,2 / J413 FaceTime HD 1080p IMX558)
 * and T8103/T6020 ISP hardware protocol matching upstream Asahi Linux
 * drivers/media/platform/apple/isp/:
 *   1. 2-level Multi-DART-T8110 (isp_dart0 / isp_dart1 / isp_dart2, SID 0)
 *      16 KiB page-table manager with fixed firmware segments (__TEXT, __DATA,
 *      Heap) and bottom-up IOVA allocation above heap_top.
 *   2. EL2 HV_WIN_HVC_CAM_INFO (0xC6000036) boot-segment handoff contract.
 *   3. T8112 14-domain PMGR power sequencing (ps_rmx1, ps_isp_sys, ps_isp_set0..12).
 *   4. 3-stage ASC7 GPIO firmware boot handshake (0x08042006 / 0xF7FBDFF9).
 *   5. 7-channel shared-surface IPC ring engine (TERMINAL, IO, DEBUG, BUF_H2T,
 *      BUF_T2H, SHAREDMALLOC, IO_T2H) with 64-byte descriptors.
 *   6. Real CISP_CMD_* command processor, IMX558 sensor detection, J413 1080p/720p
 *      NV12 capture pipeline setup, buffer exchange (isp_buflist), and shutdown.
 *
 * Freestanding C11: zero libc dependencies, zero floating-point operations,
 * MSVC ARM64 + Clang/GCC clean.
 */

#ifndef APPLE_ISP_CISP_H_
#define APPLE_ISP_CISP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "apple_isp_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Compile-time Assertion Helper (MSVC + Clang + GCC C11 safe)
 * ========================================================================== */

#define APPLE_ISP_CISP_STATIC_ASSERT(cond, name) \
    typedef char apple_isp_cisp_assert_##name[(cond) ? 1 : -1]

/* ==========================================================================
 * T8112 / T8103 / T6020 Real Hardware Register Offsets (Asahi isp-regs.h)
 * ========================================================================== */

/* Coprocessor bank (APPLE_ISP_BANK_ISP: T8112 0x22A000000, size 0x2000000) */
#define ISP_CISP_COPROC_FABRIC_0      0x00000738u
#define ISP_CISP_COPROC_FABRIC_1      0x00000798u
#define ISP_CISP_COPROC_FABRIC_2      0x000007F8u
#define ISP_CISP_COPROC_FABRIC_3      0x00000858u
#define ISP_CISP_COPROC_FABRIC_WAIT0  0x00000818u
#define ISP_CISP_COPROC_FABRIC_WAIT1  0x0000081Cu

#define ISP_CISP_COPROC_EDPRCR        0x01010310u
#define ISP_CISP_COPROC_RVBAR         0x01050000u
#define ISP_CISP_COPROC_CONTROL       0x01400044u
#define ISP_CISP_COPROC_STATUS        0x01400048u
#define ISP_CISP_COPROC_IN_WFI        0x00000003u

#define ISP_CISP_COPROC_IRQ_MASK_0    0x01400A00u
#define ISP_CISP_COPROC_IRQ_MASK_1    0x01400A04u
#define ISP_CISP_COPROC_IRQ_MASK_2    0x01400A08u
#define ISP_CISP_COPROC_IRQ_MASK_3    0x01400A0Cu
#define ISP_CISP_COPROC_IRQ_MASK_4    0x01400A10u
#define ISP_CISP_COPROC_IRQ_MASK_5    0x01400A14u
#define ISP_CISP_COPROC_ASC_VERSION   0x01800000u /* Live M2 T8112: 0x000C1090 */

/* CISP MBOX/GPIO/MBOX2 & Multi-DART physical addresses */
#define ISP_CISP_MBOX_PHYS_T8112      0x22C4C4000ULL
#define ISP_CISP_MBOX_BAR0_OFFSET     0x024C4000u /* Offset within untrimmed ADT reg[0] */
#define ISP_CISP_MBOX_BAR0_OFFSET_M4  0x02920000u /* Offset within untrimmed M4 reg[0] (0x3FF0000) */
#define ISP_CISP_MBOX_PHYS_T8132      0x48E920000ULL
#define ISP_CISP_MBOX_PHYS_T6040      0x582920000ULL
#define ISP_CISP_MBOX_PHYS_T6041      0x582920000ULL
#define ISP_CISP_DART0_PHYS_T8112     0x22C4A8000ULL
#define ISP_CISP_DART1_PHYS_T8112     0x22C4B4000ULL
#define ISP_CISP_DART2_PHYS_T8112     0x22C4BC000ULL
#define ISP_CISP_DART0_PHYS_T8132     0x48E8C0000ULL
#define ISP_CISP_DART1_PHYS_T8132     0x48E8E0000ULL
#define ISP_CISP_DART2_PHYS_T8132     0x48E900000ULL
#define ISP_CISP_DART0_PHYS_T6041     0x5828C0000ULL
#define ISP_CISP_DART1_PHYS_T6041     0x5828E0000ULL
#define ISP_CISP_DART2_PHYS_T6041     0x582900000ULL
#define ISP_CISP_AUX_PMGR_PHYS_T8132  0x380700000ULL
#define ISP_CISP_AUX_PMGR_PHYS_T6041  0x502280000ULL
#define ISP_CISP_PLATFORM_ID_T8132    0x18u /* Live Mac16,13 ADT isp sensor-type = 0x18 (24) */
#define ISP_CISP_PLATFORM_ID_T6041    5u /* Live Mac16,5 IODT isp0 sensor-type = 0x05 */

#define ISP_CISP_MBOX_OFF             0x0000u
#define ISP_CISP_MBOX_IRQ_INTERRUPT   (ISP_CISP_MBOX_OFF + 0x00u)
#define ISP_CISP_MBOX_IRQ_ENABLE      (ISP_CISP_MBOX_OFF + 0x04u)
#define ISP_CISP_MBOX_IRQ_ENABLE_M3   (ISP_CISP_MBOX_OFF + 0x08u)

#define ISP_CISP_GPIO_OFF             0x01B0u
#define ISP_CISP_GPIO_0               (ISP_CISP_GPIO_OFF + 0x00u)
#define ISP_CISP_GPIO_1               (ISP_CISP_GPIO_OFF + 0x04u)
#define ISP_CISP_GPIO_2               (ISP_CISP_GPIO_OFF + 0x08u)
#define ISP_CISP_GPIO_3               (ISP_CISP_GPIO_OFF + 0x0Cu)
#define ISP_CISP_GPIO_4               (ISP_CISP_GPIO_OFF + 0x10u)
#define ISP_CISP_GPIO_5               (ISP_CISP_GPIO_OFF + 0x14u)
#define ISP_CISP_GPIO_6               (ISP_CISP_GPIO_OFF + 0x18u)
#define ISP_CISP_GPIO_7               (ISP_CISP_GPIO_OFF + 0x1Cu)
#define ISP_CISP_GPIO_CLOCK_EN        (ISP_CISP_GPIO_OFF + 0x20u)

#define ISP_CISP_MBOX2_OFF            0x0430u
#define ISP_CISP_MBOX2_IRQ_DOORBELL   (ISP_CISP_MBOX2_OFF + 0x00u)
#define ISP_CISP_MBOX2_IRQ_ACK        (ISP_CISP_MBOX2_OFF + 0x0Cu)

/* Boot handshake magic values (Asahi isp-fw.c) */
#define ISP_CISP_BOOT_MAGIC_FW_READY  0x08042006u
#define ISP_CISP_BOOT_MAGIC_HOST_GO   0xF7FBDFF9u
#define ISP_CISP_BOOT_MAGIC_SHUTDOWN  0xFEEDBABEu

/* PMGR power-state register bits (m1n1 src/pmgr.c + t8112-pmgr.dtsi) */
#define ISP_CISP_PMGR_RESET           (1u << 31)
#define ISP_CISP_PMGR_AUTO_ENABLE     (1u << 28)
#define ISP_CISP_PMGR_PARENT_OFF      (1u << 11)
#define ISP_CISP_PMGR_DEV_DISABLE     (1u << 10)
#define ISP_CISP_PMGR_WAS_CLKGATED    (1u << 9)
#define ISP_CISP_PMGR_WAS_PWRGATED    (1u << 8)
#define ISP_CISP_PMGR_PS_ACTUAL_MASK  0x000000F0u
#define ISP_CISP_PMGR_PS_ACTUAL_SHIFT 4u
#define ISP_CISP_PMGR_PS_TARGET_MASK  0x0000000Fu
#define ISP_CISP_PMGR_PS_ACTIVE       0xFu
#define ISP_CISP_PMGR_PS_OFF          0x0u

#define ISP_CISP_PMGR_T8112_RMX1      0x0358u /* Parent of ps_isp_sys (never powered off) */
#define ISP_CISP_PMGR_T8112_ISP_SYS   0x0438u /* Primary domain (powers ISP + isp_dart0..2) */
#define ISP_CISP_PMGR_SUBDOMAIN_COUNT 13u
#define ISP_CISP_PMGR_M4_SYS          0x4000u /* M4 aux_pmgr [0x4000..0x402C) primary ISP domain */
#define ISP_CISP_PMGR_M4_SUBDOMAIN_COUNT 6u   /* M4 ISP sub-domains (0x4000..0x4028 inside 0x402C) */

/* Surface sizes & limits */
#define ISP_CISP_IPC_SURF_SIZE        0x0001C000u
#define ISP_CISP_DATA_SURF_SIZE       0x00028000u
#define ISP_CISP_META_SIZE_T8103      0x00004640u
#define ISP_CISP_META_SIZE_T8112      0x00004840u
#define ISP_CISP_META_SIZE_T6031      0x00004A40u
#define ISP_CISP_META_SURF_ALLOC_SIZE 0x00008000u /* 2 x 16 KiB pages (> 0x4A40) */
#define ISP_CISP_BT_SURF_SIZE         0x0000C000u /* "MISC" 0xC000 bt_surf */

#define ISP_CISP_IPC_MSG_SIZE         64u
#define ISP_CISP_IPC_FLAG_ACK         0x1ULL
#define ISP_CISP_IPC_FLAG_TERM_ACK    0x3ULL
#define ISP_CISP_IPC_CHAN_CMD         0u
#define ISP_CISP_IPC_CHAN_REPLY       1u
#define ISP_CISP_IPC_CHAN_REPORT      2u
#define ISP_CISP_MAX_IPC_CHANS        8u

#define ISP_CISP_BUFEXC_STAT_SIZE     0x280u
#define ISP_CISP_BUFEXC_FLAG_RENDER   0x10000000ULL
#define ISP_CISP_BUFEXC_FLAG_COMMAND  0x30000000ULL
#define ISP_CISP_BUFEXC_FLAG_ACK      0x80000000ULL
#define ISP_CISP_BUFLIST_FLAG_DEFAULT 0x40000000u

#define ISP_CISP_META_BUF_COUNT       16u
#define ISP_CISP_MAX_FRAME_SLOTS      8u
#define ISP_CISP_MAX_GC_SURFACES      48u
#define ISP_CISP_DEFAULT_VM_SIZE      0xA0000000ULL /* 2.5 GiB (t8112.dtsi) */

/* Sensor & Setfile constants (Mac14,2 J413 IMX558) */
#define ISP_CISP_SENSOR_IMX248        0x0248u
#define ISP_CISP_SENSOR_IMX364        0x0364u
#define ISP_CISP_SENSOR_IMX558        0x0558u
#define ISP_CISP_SETFILE_J413_MAGIC   0x19210106u /* Big-endian header of isp_1921_01XX.dat */
#define ISP_CISP_SETFILE_J413_SIZE    0xAD40u

/* ==========================================================================
 * CISP Command Opcodes & Pool Types (Asahi isp-cmd.h)
 * ========================================================================== */

#define CISP_OPCODE_VAL(op)           (((uint64_t)(op)) << 32u)

#define CISP_OP_START                         0x0000u
#define CISP_OP_STOP                          0x0001u
#define CISP_OP_CONFIG_GET                    0x0003u
#define CISP_OP_PRINT_ENABLE                  0x0004u
#define CISP_OP_POWER_DOWN                    0x0010u
#define CISP_OP_SET_ISP_PMU_BASE              0x0011u
#define CISP_OP_PMP_CTRL_SET                  0x001Cu
#define CISP_OP_SUSPEND                       0x0021u
#define CISP_OP_FLICKER_SENSOR_SET            0x0024u

#define CISP_OP_CH_START                      0x0100u
#define CISP_OP_CH_STOP                       0x0101u
#define CISP_OP_CH_BUFFER_RETURN              0x0104u
#define CISP_OP_CH_CAMERA_CONFIG_SELECT       0x0107u
#define CISP_OP_CH_INFO_GET                   0x010Du
#define CISP_OP_CH_BUFFER_RECYCLE_MODE_SET    0x010Eu
#define CISP_OP_CH_BUFFER_RECYCLE_START       0x010Fu
#define CISP_OP_CH_SET_FILE_LOAD              0x0111u
#define CISP_OP_CH_SIF_PIXEL_FORMAT_SET       0x0115u
#define CISP_OP_CH_BUFFER_POOL_CONFIG_SET     0x0117u
#define CISP_OP_CH_PROPERTY_WRITE             0x0122u
#define CISP_OP_CH_PROPERTY_READ              0x0123u
#define CISP_OP_CH_SBS_ENABLE                 0x013Bu
#define CISP_OP_CH_AE_FRAME_RATE_MAX_SET      0x0208u
#define CISP_OP_CH_AE_FRAME_RATE_MIN_SET      0x020Au
#define CISP_OP_CH_AE_STABILITY_SET           0x021Au
#define CISP_OP_CH_AE_STABILITY_TO_STABLE_SET 0x0229u
#define CISP_OP_CH_LPDP_HS_RECEIVER_TUNING    0x051Bu
#define CISP_OP_CH_CROP_SET                   0x0801u
#define CISP_OP_CH_CROP_SCL1_SET              0x080Cu
#define CISP_OP_CH_CNR_START                  0x0A2Fu
#define CISP_OP_CH_MBNR_ENABLE                0x0A3Au
#define CISP_OP_CH_OUTPUT_CONFIG_SET          0x0B01u
#define CISP_OP_CH_OUTPUT_CONFIG_SCL1_SET     0x0B09u
#define CISP_OP_CH_PREVIEW_STREAM_SET         0x0B0Du
#define CISP_OP_SET_DSID_CLR_REG_BASE2        0x3204u
#define CISP_OP_SET_DSID_CLR_REG_BASE         0x3205u
#define CISP_OP_APPLE_CH_AE_METERING_MODE     0x8206u
#define CISP_OP_APPLE_CH_AE_FD_SCENE_METERING 0x820Eu
#define CISP_OP_APPLE_CH_TEMP_FILTER_START    0xC100u
#define CISP_OP_APPLE_CH_MOTION_HIST_START    0xC102u
#define CISP_OP_APPLE_CH_TEMP_FILTER_ENABLE   0xC113u

#define CISP_POOL_META                        0x0u
#define CISP_POOL_RENDERED                    0x1u
#define CISP_POOL_META_CAPTURE                0x8u
#define CISP_POOL_RENDERED_SCL1               0x9u

#define CISP_COLORSPACE_BT709                 0x1u
#define CISP_OUT_FMT_YUV_2PLANE               0x0u /* NV12 */
#define CISP_RECYCLE_MODE_EMPTY_ONLY          0x1u
#define CISP_MBNR_ENABLE_VAL                  0x1u
#define CISP_FPS_MAX_DEN                      7680u /* 30 fps (256/7680) */
#define CISP_FPS_MIN_DEN                      3840u /* 15 fps (256/3840) */

/* CISP Property IDs for CISP_OP_CH_PROPERTY_WRITE / READ */
#define CISP_PROP_EXPOSURE_US                 0x0001u
#define CISP_PROP_AUTO_EXPOSURE               0x0002u
#define CISP_PROP_ISO_GAIN                    0x0003u
#define CISP_PROP_WB_TEMP_KELVIN              0x0004u
#define CISP_PROP_AUTO_WB                     0x0005u
#define CISP_PROP_BRIGHTNESS                  0x0006u
#define CISP_PROP_CONTRAST                    0x0007u
#define CISP_PROP_BACKLIGHT_COMP              0x0008u
#define CISP_PROP_ZOOM                        0x0009u
#define CISP_PROP_PAN                         0x000Au
#define CISP_PROP_TILT                        0x000Bu
#define CISP_PROP_FOCUS                       0x000Cu
#define CISP_PROP_CENTER_STAGE                0x000Du

#define ISP_CISP_CTRL_FLAG_AUTO               0x0001u
#define ISP_CISP_CTRL_FLAG_MANUAL             0x0002u

/* ==========================================================================
 * EL2 HVC Camera Boot-Info Contract (HV_WIN_HVC_CAM_INFO = 0xC6000036)
 * ========================================================================== */

#define APPLE_ISP_EL2_HVC_CAM_INFO    0xC6000036ULL
#define APPLE_ISP_EL2_CAM_INFO_MAGIC  0x43414D31u /* "CAM1" */
#define APPLE_ISP_EL2_CAM_INFO_VER    1u

#define APPLE_ISP_EL2_FLAG_DART_READY (1u << 0) /* EL2 pre-mapped FW in isp_dart0..2 */
#define APPLE_ISP_EL2_FLAG_FW_LOADED  (1u << 1) /* seg0/seg1/heap physical addrs valid */
#define APPLE_ISP_EL2_FLAG_DAPF_INIT  (1u << 2) /* dapf_init("/arm-io/dart-isp", 5) done */

#pragma pack(push, 1)

typedef struct apple_isp_el2_cam_info {
    uint32_t magic;
    uint32_t version;
    uint32_t flags;
    uint32_t platform_id;
    uint64_t seg0_phys;
    uint64_t seg0_iova;
    uint64_t seg0_size;
    uint64_t seg1_phys;
    uint64_t seg1_iova;
    uint64_t seg1_size;
    uint64_t heap_phys;
    uint64_t heap_iova;
    uint64_t heap_size;
    uint64_t heap_top;
    uint64_t vm_size;
    uint32_t dart_count;
    uint32_t reserved;
} apple_isp_el2_cam_info_t;

APPLE_ISP_CISP_STATIC_ASSERT(sizeof(apple_isp_el2_cam_info_t) == 0x70u, el2_cam_info_sz);

/* ==========================================================================
 * Wire-Exact CISP Firmware Structures (Asahi isp-fw.c / isp-cmd.h / isp-v4l2.c)
 * ========================================================================== */

typedef struct apple_isp_cisp_bootargs {
    uint32_t pad_0[2];
    uint64_t ipc_iova;
    uint64_t shared_base;
    uint64_t shared_size;
    uint64_t extra_iova;
    uint64_t extra_size;
    uint32_t platform_id;
    uint32_t pad_40;
    uint64_t logbuf_addr;
    uint64_t logbuf_size;
    uint64_t logbuf_entsize;
    uint32_t ipc_size;
    uint32_t pad_60[5];
    uint32_t unk5;
    uint32_t pad_7c[13];
    uint32_t pad_b0;
    uint32_t unk7;
    uint32_t pad_b8[5];
    uint32_t unk_iova1; /* 32-bit M1/M2 field at 0xBC (before pad_c0 @ 0xC0); never truncate >4 GiB M4 IOVAs */
    uint32_t pad_c0[47];
    uint32_t unk9;
} apple_isp_cisp_bootargs_t;

APPLE_ISP_CISP_STATIC_ASSERT(sizeof(apple_isp_cisp_bootargs_t) == 0x180u, bootargs_sz);

typedef struct apple_isp_cisp_chan_desc {
    char     name[64];
    uint32_t type;
    uint32_t src;
    uint32_t num;
    uint32_t pad;
    uint64_t iova;
    uint32_t padding[0x2Au];
} apple_isp_cisp_chan_desc_t;

APPLE_ISP_CISP_STATIC_ASSERT(sizeof(apple_isp_cisp_chan_desc_t) == 0x100u, chan_desc_sz);

typedef struct apple_isp_cisp_msg {
    uint64_t arg0;
    uint64_t arg1;
    uint64_t arg2;
    uint64_t arg3;
    uint64_t arg4;
    uint64_t arg5;
    uint64_t arg6;
    uint64_t arg7;
} apple_isp_cisp_msg_t;

APPLE_ISP_CISP_STATIC_ASSERT(sizeof(apple_isp_cisp_msg_t) == 64u, cisp_msg_sz);

typedef struct apple_isp_cisp_buflist_entry {
    uint64_t iovas[4];
    uint32_t flags[4];
    uint32_t num_planes;
    uint32_t pool_type;
    uint32_t tag;
    uint32_t pad;
} apple_isp_cisp_buflist_entry_t;

APPLE_ISP_CISP_STATIC_ASSERT(sizeof(apple_isp_cisp_buflist_entry_t) == 0x40u, buflist_entry_sz);

typedef struct apple_isp_cisp_buflist_hdr {
    uint64_t type;
    uint64_t num_buffers;
} apple_isp_cisp_buflist_hdr_t;

APPLE_ISP_CISP_STATIC_ASSERT(sizeof(apple_isp_cisp_buflist_hdr_t) == 0x10u, buflist_hdr_sz);

/* Packed CISP Command Payloads (verified byte-exact against Asahi isp-cmd.h) */
typedef struct cisp_cmd_u32 {
    uint64_t opcode;
    uint32_t val;
} cisp_cmd_u32_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_u32_t) == 0x0Cu, cmd_u32_sz);

typedef struct cisp_cmd_empty {
    uint64_t opcode;
} cisp_cmd_empty_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_empty_t) == 0x08u, cmd_empty_sz);

typedef struct cisp_cmd_config_get {
    uint64_t opcode;
    uint32_t timestamp_freq;
    uint32_t num_channels;
    uint32_t unk_10;
    uint32_t unk_14;
    uint32_t unk_18;
} cisp_cmd_config_get_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_config_get_t) == 0x1Cu, cmd_cfg_get_sz);

typedef struct cisp_cmd_set_pmu_base {
    uint64_t opcode;
    uint64_t pmu_base;
} cisp_cmd_set_pmu_base_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_set_pmu_base_t) == 0x10u, cmd_pmu_base_sz);

typedef struct cisp_cmd_set_dsid_base {
    uint64_t opcode;
    uint64_t dsid_clr_base;
    uint32_t dsid_clr_range;
} cisp_cmd_set_dsid_base_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_set_dsid_base_t) == 0x14u, cmd_dsid1_sz);

typedef struct cisp_cmd_set_dsid_base2 {
    uint64_t opcode;
    uint64_t dsid_clr_base0;
    uint64_t dsid_clr_base1;
    uint64_t dsid_clr_base2;
    uint64_t dsid_clr_base3;
    uint32_t dsid_clr_range0;
    uint32_t dsid_clr_range1;
    uint32_t dsid_clr_range2;
    uint32_t dsid_clr_range3;
} cisp_cmd_set_dsid_base2_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_set_dsid_base2_t) == 0x38u, cmd_dsid2_sz);

typedef struct cisp_cmd_pmp_ctrl_set {
    uint64_t opcode;
    uint64_t clock_scratch;
    uint64_t clock_base;
    uint8_t  clock_bit;
    uint8_t  clock_size;
    uint16_t clock_pad;
    uint64_t bandwidth_scratch;
    uint64_t bandwidth_base;
    uint8_t  bandwidth_bit;
    uint8_t  bandwidth_size;
    uint16_t bandwidth_pad;
} cisp_cmd_pmp_ctrl_set_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_pmp_ctrl_set_t) == 0x30u, cmd_pmp_ctrl_sz);

typedef struct cisp_cmd_ch_info {
    uint64_t opcode;
    uint32_t chan;
    uint32_t unk_c;
    uint32_t unk_10;
    uint32_t unk_14;
    uint32_t unk_18;
    uint32_t unk_1c;
    uint32_t version;
    uint32_t unk_24;
    uint32_t unk_28;
    uint32_t unk_2c;
    uint32_t pad_30[7];
    uint32_t unk_4c;
    uint32_t unk_50;
    uint32_t unk_54;
    uint32_t unk_58;
    uint32_t unk_5c;
    uint32_t num_presets;
    uint32_t unk_64;
    uint32_t unk_68;
    uint32_t unk_6c;
    uint32_t unk_70;
    uint32_t unk_74;
    uint32_t unk_78;
    uint32_t unk_7c;
    uint32_t unk_80;
    uint32_t pad_84[2];
    uint32_t unk_8c;
    uint32_t pad_90[2];
    uint32_t timestamp_freq;
    uint16_t pad_9c;
    char     module_sn[20];
    uint16_t pad_b0;
    uint32_t unk_b4;
    uint32_t pad_b8[2];
    uint32_t unk_c0;
    uint32_t unk_c4;
    uint32_t unk_c8;
    uint32_t pad_cc[4];
    uint32_t unk_dc;
    uint32_t unk_e0;
    uint32_t unk_e4;
    uint32_t unk_e8;
    uint32_t unk_ec;
    uint32_t unk_f0;
    uint32_t unk_f4;
    uint32_t pad_f8[6];
    uint32_t unk_110;
    uint32_t unk_114;
} cisp_cmd_ch_info_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_ch_info_t) == 0x118u, cmd_ch_info_sz);

typedef struct cisp_cmd_ch_u32 {
    uint64_t opcode;
    uint32_t chan;
    uint32_t val;
} cisp_cmd_ch_u32_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_ch_u32_t) == 0x10u, cmd_ch_u32_sz);

typedef struct cisp_cmd_ch_set_file_load64 {
    uint64_t opcode;
    uint32_t chan;
    uint64_t addr;
    uint32_t size;
} cisp_cmd_ch_set_file_load64_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_ch_set_file_load64_t) == 0x18u, cmd_setfile64_sz);

typedef struct cisp_cmd_ch_crop_set {
    uint64_t opcode;
    uint32_t chan;
    uint32_t x1;
    uint32_t y1;
    uint32_t x2;
    uint32_t y2;
} cisp_cmd_ch_crop_set_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_ch_crop_set_t) == 0x1Cu, cmd_crop_sz);

typedef struct cisp_cmd_ch_output_config_set {
    uint64_t opcode;
    uint32_t chan;
    uint32_t width;
    uint32_t height;
    uint32_t colorspace;
    uint32_t format;
    uint32_t strides[3];
    uint32_t padding_rows;
    uint32_t unk_h0;
    uint32_t compress;
    uint32_t unk_w2;
} cisp_cmd_ch_output_config_set_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_ch_output_config_set_t) == 0x38u, cmd_out_cfg_sz);

typedef struct cisp_cmd_ch_mbnr_enable {
    uint64_t opcode;
    uint32_t chan;
    uint32_t use_case;
    uint32_t mode;
    uint32_t enable_chroma;
} cisp_cmd_ch_mbnr_enable_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_ch_mbnr_enable_t) == 0x18u, cmd_mbnr_sz);

typedef struct cisp_cmd_ch_sif_pixel_format_set {
    uint64_t opcode;
    uint32_t chan;
    uint8_t  format;
    uint8_t  type;
    uint16_t compress;
    uint32_t unk_10;
} cisp_cmd_ch_sif_pixel_format_set_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_ch_sif_pixel_format_set_t) == 0x14u, cmd_sif_sz);

typedef struct cisp_cmd_ch_lpdp_tuning_set {
    uint64_t opcode;
    uint32_t chan;
    uint32_t unk1;
    uint32_t unk2;
} cisp_cmd_ch_lpdp_tuning_set_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_ch_lpdp_tuning_set_t) == 0x14u, cmd_lpdp_sz);

typedef struct cisp_cmd_ch_buffer_pool_config_set {
    uint64_t opcode;
    uint32_t chan;
    uint16_t type;
    uint16_t count;
    uint32_t meta_size0;
    uint32_t meta_size1;
    uint64_t unk0;
    uint64_t unk1;
    uint64_t unk2;
    uint32_t zero[0x19];
    uint32_t data_blocks;
    uint32_t compress;
} cisp_cmd_ch_buffer_pool_config_set_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_ch_buffer_pool_config_set_t) == 0x9Cu, cmd_pool_sz);

typedef struct cisp_cmd_ch_ae_fd_scene_metering {
    uint64_t opcode;
    uint32_t chan;
    uint32_t unk_c;
    uint32_t unk_10;
    uint32_t unk_14;
    uint32_t unk_18;
    uint32_t unk_1c;
    uint32_t unk_20;
} cisp_cmd_ch_ae_fd_scene_metering_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_ch_ae_fd_scene_metering_t) == 0x24u, cmd_ae_fd_sz);

typedef struct cisp_cmd_ch_temp_filter_start {
    uint64_t opcode;
    uint32_t chan;
    uint32_t unk_c;
    uint32_t unk_10;
} cisp_cmd_ch_temp_filter_start_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_ch_temp_filter_start_t) == 0x14u, cmd_tf_sz);

typedef struct cisp_cmd_ch_property {
    uint64_t opcode;
    uint32_t chan;
    uint32_t prop_id;
    int32_t  value;
    uint32_t flags;
} cisp_cmd_ch_property_t;
APPLE_ISP_CISP_STATIC_ASSERT(sizeof(cisp_cmd_ch_property_t) == 0x18u, cmd_ch_prop_sz);

#pragma pack(pop)

/* ==========================================================================
 * 2-Level Multi-DART-T8110 IOMMU Manager (isp_dart0 / isp_dart1 / isp_dart2)
 * ========================================================================== */

#define APPLE_ISP_MDART_PTES_PER_TBL  2048u /* 16 KiB / 8 bytes */
#define APPLE_ISP_MDART_L2_SPAN       (2048ULL * APPLE_ISP_PAGE_SIZE) /* 32 MiB */
#define APPLE_ISP_MDART_L0_SHIFT      36u   /* IOVA bits [46:36] -> 11-bit L0 index (64 GiB/entry) */
#define APPLE_ISP_MDART_L1_SPAN       (1ULL << APPLE_ISP_MDART_L0_SHIFT) /* 64 GiB per L1 table */
#define APPLE_ISP_MDART_VM_BASE_MASK  (~(APPLE_ISP_MDART_L1_SPAN - 1ULL))
#define APPLE_ISP_MDART_MAX_VA_BITS   41u   /* T8132 dart-isp 41-bit input address width */
#define APPLE_ISP_MDART_MAX_IOVA      (1ULL << APPLE_ISP_MDART_MAX_VA_BITS) /* 2 TiB exclusive ceiling */
#define APPLE_ISP_MDART_MAX_L2        128u  /* 128 * 32 MiB = 4 GiB (M2 2.5 GiB / M4 3.5 GiB) */
#define APPLE_ISP_MDART_MAX_MAPS      96u

#define APPLE_ISP_MDART_MASK_DART0    (1u << 0)
#define APPLE_ISP_MDART_MASK_DART1    (1u << 1)
#define APPLE_ISP_MDART_MASK_DART2    (1u << 2)
#define APPLE_ISP_MDART_MASK_ALL_T8112 \
    (APPLE_ISP_MDART_MASK_DART0 | APPLE_ISP_MDART_MASK_DART1 | APPLE_ISP_MDART_MASK_DART2)

typedef struct apple_isp_cisp_dma_ops {
    void     *ctx;
    bool    (*alloc_dma)(void *ctx, size_t size, void **virt_out, uint64_t *pa_out);
    void    (*free_dma)(void *ctx, void *virt, uint64_t pa, size_t size);
    void    (*wmb)(void *ctx);
    void    (*rmb)(void *ctx);
    uint64_t (*time_us)(void *ctx);
    void    (*on_frame)(void *ctx, uint32_t slot_idx, uint32_t seq,
                        uint64_t timestamp_us, bool error);
    void    (*on_log)(void *ctx, const char *msg, size_t len);
    void    (*sync_for_device)(void *ctx, void *virt, size_t size);
    void    (*sync_for_cpu)(void *ctx, void *virt, size_t size);
} apple_isp_cisp_dma_ops_t;

typedef struct apple_isp_mdart_region {
    bool     in_use;
    bool     fixed;
    uint64_t iova;
    uint64_t size;
    uint32_t pages;
} apple_isp_mdart_region_t;

typedef struct apple_isp_mdart {
    apple_isp_mmio_ops_t      mmio;
    apple_isp_cisp_dma_ops_t  dma;
    uint32_t                  dart_mask;       /* Bitmask of present DART banks (0..2) */
    uint32_t                  locked_mask;     /* DARTs with PROTECT_TTBR_TCR locked */
    uint32_t                  programmed_mask; /* DARTs whose stream/TTBR/TCR were installed */
    uint32_t                  sid;             /* Stream ID (0 on T8112/T8132 ISP) */
    uint64_t                  vm_base;     /* IOVA base (0 on M1/M2; 0x10000000000 on M4) */
    uint64_t                  heap_top;    /* Start of dynamic bottom-up IOVA range */
    uint64_t                  vm_size;     /* Size of IOVA aperture (0xA0000000 / 0xE0000000) */
    bool                      four_level;  /* True when vm_base >= 64 GiB (TTBR->L0->L1->L2) */
    bool                      initialized;
    bool                      activated;

    uint64_t                 *l0_virt;     /* Root L0 table when four_level == true */
    uint64_t                  l0_pa;
    uint32_t                  l0_idx;      /* (vm_base >> 36) & 0x7FF */
    uint64_t                 *l1_virt;
    uint64_t                  l1_pa;
    uint64_t                 *l2_virt[APPLE_ISP_MDART_MAX_L2];
    uint64_t                  l2_pa[APPLE_ISP_MDART_MAX_L2];
    uint32_t                  l2_count;

    apple_isp_mdart_region_t  regions[APPLE_ISP_MDART_MAX_MAPS];
    uint32_t                  active_regions;
    uint64_t                  mapped_bytes;
    uint64_t                  tlb_flushes;
} apple_isp_mdart_t;

apple_isp_status_t apple_isp_mdart_init(apple_isp_mdart_t *mdart,
                                        const apple_isp_mmio_ops_t *mmio,
                                        const apple_isp_cisp_dma_ops_t *dma,
                                        uint32_t dart_mask,
                                        uint32_t sid,
                                        uint64_t heap_top,
                                        uint64_t vm_size);
void               apple_isp_mdart_destroy(apple_isp_mdart_t *mdart);
apple_isp_status_t apple_isp_mdart_activate(apple_isp_mdart_t *mdart);
apple_isp_status_t apple_isp_mdart_flush_tlb(apple_isp_mdart_t *mdart);
apple_isp_status_t apple_isp_mdart_map_fixed(apple_isp_mdart_t *mdart,
                                             uint64_t iova,
                                             uint64_t phys,
                                             uint64_t size,
                                             uint32_t prot);
apple_isp_status_t apple_isp_mdart_map_alloc(apple_isp_mdart_t *mdart,
                                             uint64_t phys,
                                             uint64_t size,
                                             uint32_t prot,
                                             uint64_t *iova_out);
apple_isp_status_t apple_isp_mdart_unmap(apple_isp_mdart_t *mdart, uint64_t iova);
apple_isp_status_t apple_isp_mdart_walk(const apple_isp_mdart_t *mdart,
                                        uint64_t iova,
                                        uint64_t *pa_out);

/* ==========================================================================
 * CISP Hardware Table, Presets, Surfaces, Channels & Engine State
 * ========================================================================== */

typedef struct apple_isp_cisp_hw {
    apple_isp_soc_id_t soc_id;
    uint64_t           isp_base;
    uint64_t           aux_pmgr_base;
    uint64_t           dart0_base;
    uint64_t           dart1_base;
    uint64_t           dart2_base;
    uint32_t           pmgr_sys_off;
    uint32_t           pmgr_ver_off;
    uint64_t           pmu_base;
    uint32_t           dsid_count;
    uint64_t           dsid_clr_base0;
    uint64_t           dsid_clr_base1;
    uint64_t           dsid_clr_base2;
    uint64_t           dsid_clr_base3;
    uint32_t           dsid_clr_range0;
    uint32_t           dsid_clr_range1;
    uint32_t           dsid_clr_range2;
    uint32_t           dsid_clr_range3;
    uint64_t           clock_scratch;
    uint64_t           clock_base;
    uint8_t            clock_bit;
    uint8_t            clock_size;
    uint64_t           bandwidth_scratch;
    uint64_t           bandwidth_base;
    uint8_t            bandwidth_bit;
    uint8_t            bandwidth_size;
    uint32_t           mbox_irq_enable_off;
    uint32_t           meta_size;
    uint32_t           default_platform_id;
    uint32_t           default_temporal_filter;
    bool               scl1;
    bool               lpdp;
    bool               setfile_64bit;
} apple_isp_cisp_hw_t;

typedef struct apple_isp_cisp_preset {
    uint32_t config_index;
    uint32_t input_w;
    uint32_t input_h;
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t crop_w;
    uint32_t crop_h;
    uint32_t output_w;
    uint32_t output_h;
    uint32_t strides[3];
    uint32_t plane_size[2];
    uint32_t total_size;
} apple_isp_cisp_preset_t;

typedef struct apple_isp_cisp_controls {
    int32_t  exposure_ev;         /* [-13 .. -1], default -6 */
    uint32_t exposure_us;         /* [100 .. 33333], default 16667 */
    bool     auto_exposure;       /* default true */
    int32_t  zoom;                /* [100 .. 400] %, default 100 */
    int32_t  pan;                 /* [-45 .. 45] deg, default 0 */
    int32_t  tilt;                /* [-45 .. 45] deg, default 0 */
    int32_t  focus;               /* [0 .. 255], default 0 */
    bool     auto_focus;          /* default true (Center Stage toggle when supported) */
    bool     center_stage_enable; /* Valid only on M4 Center Stage SoCs */
    int32_t  brightness;          /* [-100 .. 100], default 0 */
    int32_t  contrast;            /* [0 .. 200], default 100 */
    int32_t  white_balance;       /* [2500 .. 10000] K, default 5500 */
    bool     auto_white_balance;  /* default true */
    int32_t  gain;                /* [100 .. 6400] ISO, default 200 */
    int32_t  backlight_comp;      /* [0 .. 1], default 0 */
} apple_isp_cisp_controls_t;

typedef struct apple_isp_cisp_surf {
    bool     allocated;
    bool     submitted;
    uint64_t iova;
    uint64_t phys;
    uint64_t size;
    uint64_t type_tag;
    void    *virt;
} apple_isp_cisp_surf_t;

typedef struct apple_isp_cisp_chan {
    bool     valid;
    char     name[64];
    uint32_t type;
    uint32_t src;
    uint32_t doorbell;
    uint32_t num;
    uint32_t cursor;
    uint64_t iova;
    uint64_t size;
    uint8_t *virt;
    apple_isp_cisp_msg_t req;
    apple_isp_cisp_msg_t rsp;
} apple_isp_cisp_chan_t;

typedef enum apple_isp_cisp_slot_state {
    ISP_CISP_SLOT_FREE      = 0,
    ISP_CISP_SLOT_PENDING   = 1,
    ISP_CISP_SLOT_SUBMITTED = 2,
    ISP_CISP_SLOT_COMPLETED = 3
} apple_isp_cisp_slot_state_t;

typedef struct apple_isp_cisp_frame_slot {
    apple_isp_cisp_slot_state_t state;
    apple_isp_cisp_surf_t       surf;
    uint32_t                    seq;
    uint64_t                    timestamp_us;
    bool                        error;
} apple_isp_cisp_frame_slot_t;

typedef enum apple_isp_cisp_stage {
    APPLE_ISP_STAGE_UNINIT               = 0,
    APPLE_ISP_STAGE_BARS_MAPPED          = 1,
    APPLE_ISP_STAGE_NO_MBOX_BAR          = 2,
    APPLE_ISP_STAGE_NO_FW_SEGMENTS       = 3,
    APPLE_ISP_STAGE_DART_INIT_FAILED     = 4,
    APPLE_ISP_STAGE_DART_READY           = 5,
    APPLE_ISP_STAGE_PMGR_FAILED          = 6,
    APPLE_ISP_STAGE_BOOT_STAGE1_TIMEOUT  = 7,
    APPLE_ISP_STAGE_BOOT_STAGE2_TIMEOUT  = 8,
    APPLE_ISP_STAGE_BOOT_STAGE3_TIMEOUT  = 9,
    APPLE_ISP_STAGE_CMD_PROC_FAILED      = 10,
    APPLE_ISP_STAGE_SENSOR_DETECT_FAILED = 11,
    APPLE_ISP_STAGE_READY                = 12,
    APPLE_ISP_STAGE_CONFIGURED           = 13,
    APPLE_ISP_STAGE_STREAMING            = 14,
    APPLE_ISP_STAGE_STOPPED              = 15
} apple_isp_cisp_stage_t;

typedef struct apple_isp_cisp {
    const apple_isp_cisp_hw_t *hw;
    apple_isp_mmio_ops_t       mmio;
    apple_isp_cisp_dma_ops_t   dma;
    apple_isp_mdart_t          mdart;
    apple_isp_el2_cam_info_t   el2_info;
    bool                       has_pmgr;
    bool                       has_mbox;
    uint64_t                   aux_bar_size;
    bool                       pds_active;
    bool                       fw_booted;
    bool                       streaming;

    uint32_t                   platform_id;
    uint32_t                   temporal_filter;
    uint32_t                   boot_poll_limit;
    uint32_t                   cmd_poll_limit;
    uint32_t                   poll_delay_us;

    /* Firmware static & dynamic surfaces */
    apple_isp_cisp_surf_t      ipc_surf;
    apple_isp_cisp_surf_t      data_surf;
    apple_isp_cisp_surf_t      extra_surf;
    apple_isp_cisp_surf_t      meta_surfs[ISP_CISP_META_BUF_COUNT];
    apple_isp_cisp_surf_t      gc_surfs[ISP_CISP_MAX_GC_SURFACES];
    uint32_t                   gc_count;
    apple_isp_cisp_surf_t     *log_surf;
    apple_isp_cisp_surf_t     *bt_surf;

    uint64_t                   cmd_iova;
    uint8_t                   *cmd_virt;
    uint64_t                   cmd_max_bytes;

    /* 7 IPC channels */
    uint32_t                   num_ipc_chans;
    apple_isp_cisp_chan_t      chans[ISP_CISP_MAX_IPC_CHANS];
    int32_t                    idx_tm; /* TERMINAL */
    int32_t                    idx_io; /* IO */
    int32_t                    idx_dg; /* DEBUG */
    int32_t                    idx_bh; /* BUF_H2T */
    int32_t                    idx_bt; /* BUF_T2H */
    int32_t                    idx_sm; /* SHAREDMALLOC */
    int32_t                    idx_it; /* IO_T2H */

    /* Detected sensor & active capture format */
    uint32_t                   num_cam_channels;
    uint32_t                   current_ch;
    uint32_t                   sensor_version;
    uint32_t                   sensor_presets;
    uint32_t                   timestamp_freq;
    char                       module_sn[24];
    apple_isp_cisp_preset_t    active_preset;
    bool                       has_center_stage;
    apple_isp_cisp_controls_t  controls;
    uint32_t                   control_updates;

    /* Optional external calibration setfile (copied into data_surf on capture start) */
    const uint8_t             *setfile_ptr;
    uint32_t                   setfile_size;
    bool                       setfile_loaded;

    /* Capture frame slots */
    apple_isp_cisp_frame_slot_t slots[ISP_CISP_MAX_FRAME_SLOTS];
    uint32_t                   slot_count;

    /* Diagnostics & telemetry */
    apple_isp_cisp_stage_t     stage;
    apple_isp_status_t         last_error;
    uint32_t                   asc_version;
    uint32_t                   irq_count;
    uint32_t                   ipc_cmd_sent;
    uint32_t                   ipc_cmd_ack;
    uint32_t                   frames_captured;
    uint32_t                   frames_dropped;
    uint32_t                   sm_alloc_count;
    uint32_t                   tm_msg_count;
    uint32_t                   frame_seq;

    /* Scratch command buffer (avoids >512B stack frames under ARM64 MSVC) */
    cisp_cmd_ch_info_t         scratch_ch_info;
} apple_isp_cisp_t;

/* Hardware tables & helpers */
const apple_isp_cisp_hw_t *apple_isp_cisp_get_hw(apple_isp_soc_id_t soc_id);

/* Pure-C BAR classifier shared between KMDF driver and host unit tests */
#define ISP_CISP_BAR_MAP_MAX 8u

typedef struct apple_isp_bar_map_result {
    int32_t  bank_bar_idx[7];     /* BAR index for each APPLE_ISP_BANK_* (-1 if unmapped) */
    uint32_t mbox_bar_offset;     /* Non-zero if MBOX is sub-allocated inside ISP BAR0 */
    uint32_t dart_mask;           /* APPLE_ISP_MDART_MASK_* bitmask */
    bool     has_pmgr;
    bool     has_mbox;
    uint64_t isp_base;
    uint64_t aux_size;
    uint64_t dart0_base;
    uint32_t dart0_size;
} apple_isp_bar_map_result_t;

void apple_isp_cisp_classify_bars(const apple_isp_mmio_desc_t *bars,
                                  uint32_t bar_count,
                                  apple_isp_bar_map_result_t *out);
bool apple_isp_cisp_get_j413_preset(uint32_t width, uint32_t height,
                                    apple_isp_cisp_preset_t *out_preset);
bool apple_isp_cisp_get_m4_preset(uint32_t width, uint32_t height,
                                  bool center_stage,
                                  apple_isp_cisp_preset_t *out_preset);
bool apple_isp_cisp_get_preset(apple_isp_soc_id_t soc_id,
                               uint32_t width, uint32_t height,
                               bool center_stage,
                               apple_isp_cisp_preset_t *out_preset);
void apple_isp_cisp_apply_ptz_to_preset(const apple_isp_cisp_controls_t *ctrl,
                                        apple_isp_cisp_preset_t *preset);
void apple_isp_cisp_controls_default(apple_isp_cisp_controls_t *ctrl);
apple_isp_status_t apple_isp_cisp_validate_controls(const apple_isp_cisp_t *cisp,
                                                    apple_isp_cisp_controls_t *ctrl);
apple_isp_status_t apple_isp_cisp_set_controls(apple_isp_cisp_t *cisp,
                                               const apple_isp_cisp_controls_t *ctrl);
apple_isp_status_t apple_isp_cisp_get_controls(const apple_isp_cisp_t *cisp,
                                               apple_isp_cisp_controls_t *ctrl_out);
int32_t apple_isp_cisp_exposure_ev_to_us(int32_t ev);
bool apple_isp_el2_cam_info_valid(const apple_isp_el2_cam_info_t *info);
const char *apple_isp_cisp_stage_name(apple_isp_cisp_stage_t stage);
const char *apple_isp_cisp_sensor_name(uint32_t sensor_version);

/* Lifecycle & PMGR */
apple_isp_status_t apple_isp_cisp_init(apple_isp_cisp_t *cisp,
                                       apple_isp_soc_id_t soc_id,
                                       const apple_isp_mmio_ops_t *mmio,
                                       const apple_isp_cisp_dma_ops_t *dma,
                                       uint32_t dart_mask,
                                       bool has_pmgr,
                                       bool has_mbox,
                                       const apple_isp_el2_cam_info_t *el2_info);
void               apple_isp_cisp_destroy(apple_isp_cisp_t *cisp);
apple_isp_status_t apple_isp_cisp_pmgr_power_sys(apple_isp_cisp_t *cisp, bool on);
apple_isp_status_t apple_isp_cisp_pmgr_power_subdomains(apple_isp_cisp_t *cisp, bool on);
apple_isp_status_t apple_isp_cisp_set_aux_bar_size(apple_isp_cisp_t *cisp, uint64_t aux_bar_size);
apple_isp_status_t apple_isp_cisp_set_calibration(apple_isp_cisp_t *cisp,
                                                  const uint8_t *data,
                                                  uint32_t size);

/* Firmware Boot, Detection, Capture & Shutdown */
apple_isp_status_t apple_isp_cisp_boot(apple_isp_cisp_t *cisp);
apple_isp_status_t apple_isp_cisp_detect_camera(apple_isp_cisp_t *cisp);
apple_isp_status_t apple_isp_cisp_configure_capture(apple_isp_cisp_t *cisp,
                                                    uint32_t width,
                                                    uint32_t height);
apple_isp_status_t apple_isp_cisp_alloc_frame_slots(apple_isp_cisp_t *cisp,
                                                    uint32_t count);
void               apple_isp_cisp_free_frame_slots(apple_isp_cisp_t *cisp);
apple_isp_status_t apple_isp_cisp_submit_buffers(apple_isp_cisp_t *cisp);
apple_isp_status_t apple_isp_cisp_start_streaming(apple_isp_cisp_t *cisp,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t num_slots);
apple_isp_status_t apple_isp_cisp_stop_streaming(apple_isp_cisp_t *cisp);
apple_isp_status_t apple_isp_cisp_shutdown(apple_isp_cisp_t *cisp);

/* IRQ, T2H Ring Servicing & Frame Reaping */
bool               apple_isp_cisp_isr(apple_isp_cisp_t *cisp);
apple_isp_status_t apple_isp_cisp_service_t2h(apple_isp_cisp_t *cisp);
int32_t            apple_isp_cisp_pop_completed_frame(apple_isp_cisp_t *cisp,
                                                      uint32_t *seq_out,
                                                      uint64_t *ts_us_out,
                                                      bool *error_out);
apple_isp_status_t apple_isp_cisp_requeue_frame(apple_isp_cisp_t *cisp,
                                                uint32_t slot_idx);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ISP_CISP_H_ */
