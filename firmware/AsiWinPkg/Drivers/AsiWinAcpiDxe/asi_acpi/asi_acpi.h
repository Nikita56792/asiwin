/* SPDX-License-Identifier: MIT
 *
 * asi_acpi.h — Freestanding C11 Dynamic Multi-SoC ACPI Table Generator
 * for Native Windows 11 ARM64 on Apple Silicon (M1 / M2 / M4 / M4 Max).
 *
 * Solves the static-table SKU limitation (e.g., 14-core vs 16-core T6041 M4 Max,
 * 2-cluster vs 3-cluster topologies, 36-bit vs 42-bit vGIC windows) by generating
 * ACPI 6.5 tables dynamically at runtime from an SoC/CPU topology struct.
 *
 * Freestanding contract: library translation units depend only on <stddef.h>,
 * <stdint.h>, and <stdbool.h> — zero heap allocations, zero stdio/stdlib calls.
 */
#ifndef ASI_ACPI_H
#define ASI_ACPI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "asi_acpi requires a little-endian target"
#endif

#define ASI_PACKED __attribute__((packed))

/* Error codes returned as negative int64_t values by table builders. */
#define ASI_ACPI_E_SMALL (-1) /* Output buffer too small */
#define ASI_ACPI_E_INVAL (-2) /* Invalid topology or parameter */

/* 4-character little-endian signature helper (e.g. "ASIC"). */
#define ASI_ID4(a, b, c, d)                                                     \
    ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) |                   \
     ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))

/* Topology capacity limits (static stack bounds for freestanding use). */
#define ASI_ACPI_MAX_CLUSTERS 8u
#define ASI_ACPI_MAX_CPUS     64u
#define ASI_ACPI_MAX_ECAMS    8u
#define ASI_ACPI_MAX_STUBS    16u

/* ---- Common ACPI SDT Header (36 bytes, ACPI 6.5 sec. 5.2.6) ---- */
typedef struct ASI_PACKED {
    char     signature[4];
    uint32_t length;
    uint8_t  revision;
    uint8_t  checksum;
    char     oem_id[6];
    char     oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} asi_acpi_sdt_header;

typedef struct {
    char     oem_id[6];
    char     oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} asi_acpi_oem;

/* ---- MADT rev 6 (ACPI 6.5 sec. 5.2.12) ---- */
#define ASI_MADT_REVISION          6u
#define ASI_MADT_TYPE_GICC         0x0Bu
#define ASI_MADT_TYPE_GICD         0x0Cu
#define ASI_MADT_TYPE_GIC_MSI      0x0Du
#define ASI_MADT_TYPE_GICR         0x0Eu

#define ASI_GICC_ENABLED           (1u << 0)
#define ASI_GICC_INTERFACE_INVALID 0xFFFFFFFFu

/* Apple Silicon hypervisor vGICv3 MMIO windows (m1n1/NTASP/Watari contract). */
#define ASI_GICD_BASE_36BIT        0x0000000F00000000ULL
#define ASI_GICR_BASE_36BIT        0x0000000F10000000ULL
#define ASI_GICD_BASE_42BIT        0x0000005000000000ULL
#define ASI_GICR_BASE_42BIT        0x0000005100000000ULL
#define ASI_GICR_STRIDE_DEFAULT    0x20000u /* 128 KiB per CPU (RD_base + SGI_base) */

/* Architectural GIC SPI limits (ACPI 6.5 / GICv3). */
#define ASI_GIC_FIRST_SPI          32u
#define ASI_GIC_LAST_SPI           1019u
#define ASI_GIC_MSI_FLAG_OVERRIDE  (1u << 0) /* Override MSI_TYPER SPI count/base */

/* Deterministic GICv3 SPI partition (PCIe MSI vs remapped platform devices):
 *   - PCIe GICv2m MSI Frame: [512..703] (192 vectors)
 *   - Remapped platform SPIs (high-AIC >1019 or MSI-colliding): [704..767] (64 fixed slots)
 */
#define ASI_GIC_MSI_SPI_BASE       512u
#define ASI_GIC_MSI_SPI_COUNT      192u
#define ASI_GIC_PLAT_XHCI1_SPI     704u /* usb-drd1: 704..707 */
#define ASI_GIC_PLAT_XHCI2_SPI     708u /* usb-drd2: 708..711 */
#define ASI_GIC_PLAT_ANS0_SPI      712u /* T8132 (AIC3 1018) / T6041 (AIC3 2583) ANS2 */
#define ASI_GIC_PLAT_COM0_SPI      713u /* T8132 (AIC3 1046) / T6041 (AIC3 1559) UART0 */
#define ASI_GIC_PLAT_AGX0_SPI      714u /* T8112 (AIC2 697) / T8132 (AIC3 975) AGX0 */
#define ASI_GIC_PLAT_CAM0_SPI      715u /* T8132 (AIC3 369) / T6041 (AIC3 646) CAM0 */
#define ASI_GIC_PLAT_GED0_SPI      716u /* EL2 Generic Event Device (ACPI0013) */
#define ASI_GIC_PLAT_VUART0_SPI    717u /* EL2 Virtual ARM PL011 VUART0 (USB-C CDC-ACM bridge) */
#define ASI_PLAT_VUART0_SPI        ASI_GIC_PLAT_VUART0_SPI
#define ASI_GIC_PLAT_GFX_ASC_SPI   718u /* Reserved: GFX-ASC mailbox (T8112 712 / T8132 995 -> SPI 718) */
#define ASI_GIC_PLAT_AVD0_SPI      719u /* T8112 MED0 AVD0 (remapped from MSI-colliding AIC2 667..673) */
#define ASI_GIC_PLAT_AVE0_SPI      720u /* T8112 MED0 AVE0 (remapped from MSI-colliding AIC2 685..692) */
#define ASI_GIC_PLAT_AJP0_SPI      721u /* T8112 MED0 AJP0/1 (JPEG0/1 + DARTs) */
#define ASI_GIC_PLAT_ANE0_SPI      722u /* T8112 ANE0 (remapped from MSI-colliding AIC2 520) */
#define ASI_GIC_PLAT_AINP_SPI      723u /* T8132 DockChannel-MTP (AIC3 1093 -> SPI 723) */
/* SPI 724u is kept for T8112 ANS0 1:1 passthrough (T8132/T6041 ANS0 uses SPI 712u) */
#define ASI_GIC_PLAT_SMC0_SPI      725u /* T8132 SMC0 I2A recv-not-empty (irqs[2] AIC3 564 -> SPI 725) */
#define ASI_GIC_PLAT_XHCI0_SPI     740u /* usb-drd0 (standalone cable-free ONLY): 740..743 */

typedef struct ASI_PACKED {
    asi_acpi_sdt_header header;
    uint32_t            local_apic_address; /* 0 on ARM64 */
    uint32_t            flags;
} asi_acpi_madt_header;

typedef struct ASI_PACKED {
    uint8_t  type;   /* 0x0B */
    uint8_t  length; /* 82 (ACPI 6.5 rev 6) */
    uint16_t reserved;
    uint32_t cpu_interface_number;
    uint32_t acpi_processor_uid;
    uint32_t flags;
    uint32_t parking_protocol_version;
    uint32_t performance_interrupt_gsiv;
    uint64_t parked_address;
    uint64_t physical_base_address;
    uint64_t gicv;
    uint64_t gich;
    uint32_t vgic_maintenance_interrupt;
    uint64_t gicr_base_address;
    uint64_t mpidr;
    uint8_t  processor_power_efficiency_class;
    uint8_t  reserved2;
    uint16_t spe_overflow_interrupt;
    uint16_t trbe_interrupt;
} asi_acpi_gicc;

typedef struct ASI_PACKED {
    uint8_t  type;   /* 0x0C */
    uint8_t  length; /* 24 */
    uint16_t reserved1;
    uint32_t gic_id;
    uint64_t physical_base_address;
    uint32_t system_vector_base;
    uint8_t  gic_version;
    uint8_t  reserved2[3];
} asi_acpi_gicd;

typedef struct ASI_PACKED {
    uint8_t  type;   /* 0x0E */
    uint8_t  length; /* 16 */
    uint16_t reserved;
    uint64_t discovery_range_base;
    uint32_t discovery_range_length;
} asi_acpi_gicr;

typedef struct ASI_PACKED {
    uint8_t  type;   /* 0x0D */
    uint8_t  length; /* 24 */
    uint16_t reserved;
    uint32_t msi_frame_id;
    uint64_t physical_base_address;
    uint32_t flags;
    uint16_t spi_count;
    uint16_t spi_base;
} asi_acpi_gic_msi;

/* ---- GTDT rev 3 (104 bytes, ACPI 6.5 sec. 5.2.24) ---- */
#define ASI_GTDT_REVISION          3u
#define ASI_GTDT_TIMER_EDGE        (1u << 0) /* 0 = level */
#define ASI_GTDT_TIMER_ACTIVE_LOW  (1u << 1) /* 0 = active high */
#define ASI_GTDT_TIMER_ALWAYS_ON   (1u << 2)

typedef struct ASI_PACKED {
    asi_acpi_sdt_header header;
    uint64_t            cnt_control_base;
    uint32_t            reserved;
    uint32_t            secure_pl1_gsiv;
    uint32_t            secure_pl1_flags;
    uint32_t            nonsecure_pl1_gsiv;
    uint32_t            nonsecure_pl1_flags;
    uint32_t            virtual_timer_gsiv;
    uint32_t            virtual_timer_flags;
    uint32_t            nonsecure_pl2_gsiv;
    uint32_t            nonsecure_pl2_flags;
    uint64_t            cnt_read_base;
    uint32_t            platform_timer_count;
    uint32_t            platform_timer_offset;
    uint32_t            virtual_pl2_gsiv;
    uint32_t            virtual_pl2_flags;
} asi_acpi_gtdt;

typedef enum {
    ASI_TIMER_STANDARD_ARM = 0, /* Watari / ARM SBSA PPIs: Sec 29, NS EL1 30 (ALWAYS_ON), Virt 27, NS EL2 26 */
    ASI_TIMER_NTASP        = 1, /* NTASP convention: NS EL1 17 (ALWAYS_ON), Virt 18 */
} asi_timer_preset;

typedef struct {
    uint64_t cnt_control_base; /* 0xFFFFFFFFFFFFFFFFULL if absent */
    uint64_t cnt_read_base;    /* 0xFFFFFFFFFFFFFFFFULL if absent */
    uint32_t secure_pl1_gsiv;
    uint32_t secure_pl1_flags;
    uint32_t nonsecure_pl1_gsiv;
    uint32_t nonsecure_pl1_flags;
    uint32_t virtual_gsiv;
    uint32_t virtual_flags;
    uint32_t nonsecure_pl2_gsiv;
    uint32_t nonsecure_pl2_flags;
    uint32_t virtual_pl2_gsiv;
    uint32_t virtual_pl2_flags;
} asi_gtdt_cfg;

/* ---- PPTT rev 3 (ACPI 6.5 sec. 5.2.30) ---- */
#define ASI_PPTT_REVISION          3u
#define ASI_PPTT_TYPE_PROCESSOR    0u
#define ASI_PPTT_TYPE_CACHE        1u

/* Processor Hierarchy Node flags */
#define ASI_PPTT_PHYSICAL_PACKAGE  (1u << 0)
#define ASI_PPTT_ID_VALID          (1u << 1)
#define ASI_PPTT_IS_THREAD         (1u << 2)
#define ASI_PPTT_IS_LEAF           (1u << 3)
#define ASI_PPTT_IDENTICAL_IMPL    (1u << 4)

/* Cache Type Structure flags (ACPI 6.5 Table 5.158) */
#define ASI_PPTT_CACHE_SIZE_VALID  (1u << 0)
#define ASI_PPTT_CACHE_SETS_VALID  (1u << 1)
#define ASI_PPTT_CACHE_ASSOC_VALID (1u << 2)
#define ASI_PPTT_CACHE_ALLOC_VALID (1u << 3)
#define ASI_PPTT_CACHE_TYPE_VALID  (1u << 4)
#define ASI_PPTT_CACHE_WP_VALID    (1u << 5)
#define ASI_PPTT_CACHE_LINE_VALID  (1u << 6)
#define ASI_PPTT_CACHE_ID_VALID    (1u << 7)
#define ASI_PPTT_CACHE_ALL_VALID   0xFFu

/* Cache attributes encoding */
#define ASI_PPTT_ALLOC_READ        0x00u
#define ASI_PPTT_ALLOC_WRITE       0x01u
#define ASI_PPTT_ALLOC_RW          0x02u
#define ASI_PPTT_CTYPE_DATA        (0x00u << 2)
#define ASI_PPTT_CTYPE_INSTR       (0x01u << 2)
#define ASI_PPTT_CTYPE_UNIFIED     (0x02u << 2)
#define ASI_PPTT_WP_WRITE_BACK     (0x00u << 4)
#define ASI_PPTT_WP_WRITE_THROUGH  (0x01u << 4)

typedef struct ASI_PACKED {
    uint8_t  type;   /* 0 */
    uint8_t  length; /* 20 + 4 * number_of_private_resources */
    uint16_t reserved;
    uint32_t flags;
    uint32_t parent;
    uint32_t acpi_processor_id;
    uint32_t number_of_private_resources;
} asi_acpi_pptt_processor;

typedef struct ASI_PACKED {
    uint8_t  type;   /* 1 */
    uint8_t  length; /* 28 (ACPI 6.4/6.5 rev 3) */
    uint16_t reserved;
    uint32_t flags;
    uint32_t next_level_of_cache;
    uint32_t size;
    uint32_t number_of_sets;
    uint8_t  associativity;
    uint8_t  attributes;
    uint16_t line_size;
    uint32_t cache_id;
} asi_acpi_pptt_cache;

/* ---- FADT rev 6.5 (276 bytes, ACPI 6.5 Table 5.9) ---- */
#define ASI_FADT_REVISION          6u
#define ASI_FADT_MINOR_VERSION     5u
#define ASI_FADT_LENGTH            276u
#define ASI_FADT_PM_DESKTOP        1u
#define ASI_FADT_PM_MOBILE         2u
#define ASI_FADT_HW_REDUCED_ACPI   (1u << 20)
#define ASI_FADT_LOW_POWER_S0      (1u << 21)

#define ASI_FADT_ARM_PSCI_COMPLIANT (1u << 0)
#define ASI_FADT_ARM_PSCI_USE_HVC   (1u << 1)
#define ASI_FADT_ARM_PSCI_USE_SMC   (0u)

typedef enum {
    ASI_PSCI_SMC = 0, /* m1n1 / NTASP EL2 traps SMC */
    ASI_PSCI_HVC = 1, /* Watari EL2 / QEMU hypervisor HVC */
} asi_psci_conduit;

typedef struct {
    uint8_t  preferred_pm_profile; /* 0 = default (Desktop = 1) */
    uint32_t flags;                /* HW_REDUCED_ACPI is always enforced */
    uint16_t arm_boot_arch;        /* PSCI_COMPLIANT | (PSCI_USE_HVC or PSCI_USE_SMC) */
    uint64_t x_dsdt;               /* 0 if patched by firmware at install time */
} asi_fadt_cfg;

/* ---- MCFG rev 1 (PCI Firmware Spec 3.x) ---- */
#define ASI_MCFG_REVISION          1u

typedef struct ASI_PACKED {
    asi_acpi_sdt_header header;
    uint64_t            reserved;
} asi_acpi_mcfg_header;

typedef struct ASI_PACKED {
    uint64_t base_address;
    uint16_t pci_segment_group;
    uint8_t  start_bus_number;
    uint8_t  end_bus_number;
    uint32_t reserved;
} asi_acpi_mcfg_entry;

/* ---- DBG2 rev 0 (Microsoft Debug Port Table 2) ---- */
#define ASI_DBG2_REVISION          0u
#define ASI_DBG2_PORT_SERIAL       0x8000u
#define ASI_DBG2_SUBTYPE_16550     0x0000u
#define ASI_DBG2_SUBTYPE_PL011     0x0003u
#define ASI_DBG2_SUBTYPE_SBSA_32   0x000Du
#define ASI_DBG2_SUBTYPE_SBSA      0x000Eu
#define ASI_DBG2_SUBTYPE_APPLE_S5L 0x0013u /* Apple S5L8900 / Samsung UART */

typedef struct ASI_PACKED {
    uint8_t  address_space_id; /* 0 = SystemMemory */
    uint8_t  register_bit_width;
    uint8_t  register_bit_offset;
    uint8_t  access_size;      /* 3 = DWORD */
    uint64_t address;
} asi_acpi_gas;

typedef struct ASI_PACKED {
    asi_acpi_sdt_header header;
    uint32_t            offset_dbg_device_info;
    uint32_t            number_dbg_device_info;
} asi_acpi_dbg2_header;

typedef struct ASI_PACKED {
    uint8_t  revision;
    uint16_t length;
    uint8_t  num_generic_address_registers;
    uint16_t namespace_string_length;
    uint16_t namespace_string_offset;
    uint16_t oem_data_length;
    uint16_t oem_data_offset;
    uint16_t port_type;
    uint16_t port_subtype;
    uint16_t reserved;
    uint16_t base_address_register_offset;
    uint16_t address_size_offset;
} asi_acpi_dbg2_dev_info;

/* ---- SPCR rev 2 (80 bytes, Microsoft Serial Port Console Redirection Table) ---- */
#define ASI_SPCR_REVISION          2u
#define ASI_SPCR_LENGTH            80u
#define ASI_SPCR_IFACE_PL011       0x03u /* ARM PL011 UART */
#define ASI_SPCR_INT_ARMH_GIC      0x08u /* ARMH GIC interrupt (GSIV) */
#define ASI_SPCR_BAUD_115200       7u    /* 115200 baud */
#define ASI_SPCR_PARITY_NONE       0u    /* No parity (8N1) */
#define ASI_SPCR_STOP_BITS_1       1u    /* 1 stop bit (8N1) */
#define ASI_SPCR_FLOW_NONE         0u    /* No hardware/software flow control */
#define ASI_SPCR_TERM_VT100_PLUS   1u    /* VT100+ terminal type */
#define ASI_SPCR_PCI_NONE          0xFFFFu

/* EL2 Virtual PL011 VUART0 MMIO page (0xF400C000, disjoint from TPM0 and SENR) */
#define ASI_VUART0_BASE            0x00000000F400C000ULL
#define ASI_VUART0_SIZE            0x00001000u

typedef struct ASI_PACKED {
    asi_acpi_sdt_header header;
    uint8_t             interface_type;
    uint8_t             reserved1[3];
    asi_acpi_gas        base_address;
    uint8_t             interrupt_type;
    uint8_t             irq;
    uint32_t            global_system_interrupt;
    uint8_t             baud_rate;
    uint8_t             parity;
    uint8_t             stop_bits;
    uint8_t             flow_control;
    uint8_t             terminal_type;
    uint8_t             language;
    uint16_t            pci_device_id;
    uint16_t            pci_vendor_id;
    uint8_t             pci_bus_number;
    uint8_t             pci_device_number;
    uint8_t             pci_function_number;
    uint32_t            pci_flags;
    uint8_t             pci_segment;
    uint32_t            reserved2;
} asi_acpi_spcr;

/* ---- TPM2 rev 4 (TCG ACPI Specification, CRB StartMethod = 7) ---- */
#define ASI_TPM2_REVISION          4u
#define ASI_TPM2_LENGTH            64u /* 36 SDT + 16 body + 12 StartMethodParameters */
#define ASI_TPM2_PLATFORM_CLIENT   0u
#define ASI_TPM2_START_METHOD_CRB  7u
#define ASI_TPM2_DEFAULT_BASE      0x00000000F4000000ULL
#define ASI_TPM2_DEFAULT_SIZE      0x0000000000005000ULL
#define ASI_TPM2_CTRL_AREA_OFFSET  0x40ULL

typedef struct ASI_PACKED {
    asi_acpi_sdt_header header;
    uint16_t            platform_class;
    uint16_t            reserved;
    uint64_t            control_area_address;
    uint32_t            start_method;
    uint8_t             start_method_params[12];
} asi_acpi_tpm2;

typedef struct {
    uint8_t  present;              /* 1 = emit TPM0 in DSDT (supports TPM2 table) */
    uint8_t  enabled;              /* 1 = TPM0._STA returns 0x0F & emit TPM2.acpi; 0 = _STA 0x00 */
    uint64_t base;                 /* CRB MMIO base, default 0x00000000F4000000 */
    uint64_t size;                 /* CRB MMIO size, default 0x5000 */
    uint64_t control_area_address; /* 0 = base + 0x40 (0x00000000F4000040) */
    uint32_t start_method;         /* 0 = default 7 (CRB) */
} asi_tpm_desc;

/* ---- EL2 Unified Sensor/Control MMIO Page (0xF4008000, 16 KiB, disjoint from TPM0) ---- */
#define ASI_EL2_SENSOR_MMIO_BASE   0x00000000F4008000ULL
#define ASI_EL2_SENSOR_MMIO_SIZE   0x0000000000004000ULL
#define ASI_EL2_SENSOR_OPREG_SIZE  0x00000100u
#define ASI_EL2_SENSOR_OFF_SCAP    0x0Cu
#define ASI_EL2_SENSOR_OFF_FLGL    0x40u
#define ASI_EL2_SENSOR_OFF_FLGH    0x44u
#define ASI_EL2_SENSOR_MAGIC_MASK          0xFFFF0000u
#define ASI_EL2_SENSOR_MAGIC_VAL           0x424C0000u /* "BL" magic in upper 16 bits of SCAP */
#define ASI_EL2_SENSOR_CAP_VUART_PL011     (1u << 8)   /* SCAP bit 8: EL2 VUART0 PL011 @ 0xF400C000 (SPI 717) active */
#define SENR_CAP_VUART_PL011               ASI_EL2_SENSOR_CAP_VUART_PL011
#define ASI_EL2_SENSOR_CAP_STANDALONE_XHC0 (1u << 9)   /* SCAP bit 9: standalone cable-free Port 0 XHC0 handed off */
#define SENR_CAP_STANDALONE_XHC0           ASI_EL2_SENSOR_CAP_STANDALONE_XHC0
#define ASI_EL2_SENSOR_CAP_XHC0_LIVE       (1u << 10)  /* SCAP bit 10: EL2 actively handed off free Port 0 XHC0 */
#define SENR_CAP_XHC0_LIVE                 ASI_EL2_SENSOR_CAP_XHC0_LIVE
#define ASI_EL2_SENSOR_CAP_XHC1_LIVE       (1u << 12)  /* SCAP bit 12: EL2 actively handed off free Port 1 XHC1 */
#define SENR_CAP_XHC1_LIVE                 ASI_EL2_SENSOR_CAP_XHC1_LIVE
#define ASI_EL2_FLGL_XHCI                  (1u << 1)   /* FLGL bit 1: HV_WIN_FLAG_XHCI Stage-2 enabled */
#define ASI_EL2_FLGL_STANDALONE            (1u << 11)  /* FLGL bit 11: standalone cable-free boot (no Port 0 tether) */

/* ---- EL2 ACPI 6.5 CPPC v3 Dynamic CPU Frequency Feedback Page (4 KiB @ 0xF4009000) ----
 * Shares the 16 KiB Stage-2 trap page [0xF4008000, 0xF400C000) with SENR:
 *   - [0xF4008000..0xF4008FFF]: Unified Sensor/Control page (SENR)
 *   - [0xF4009000..0xF4009FFF]: Per-CPU CPPC v3 slots (0x40-byte stride, up to 64 CPUs)
 * Register layout matches m1n1 hv_win_cppc.h byte-for-byte. */
#define ASI_EL2_CPPC_MMIO_BASE             0x00000000F4009000ULL
#define ASI_EL2_CPPC_MMIO_SIZE             0x0000000000001000ULL
#define ASI_EL2_CPPC_CPU_STRIDE            0x40u       /* 64 bytes/CPU */
#define ASI_EL2_CPPC_REG_DESIRED_PERF      0x00u       /* 32-bit RW: DesiredPerformanceRegister (MHz) */
#define ASI_EL2_CPPC_REG_CURRENT_PERF      0x04u       /* 32-bit RO: live hardware cluster MHz */
#define ASI_EL2_CPPC_REG_REF_COUNTER       0x08u       /* 64-bit RO: ReferencePerformanceCounterRegister */
#define ASI_EL2_CPPC_REG_DELIV_COUNTER     0x10u       /* 64-bit RO: DeliveredPerformanceCounterRegister */
#define ASI_EL2_CPPC_REG_HIGHEST_PERF      0x18u       /* 32-bit RO: HighestPerf / GuaranteedPerformanceRegister */
#define ASI_EL2_CPPC_REG_NOMINAL_PERF      0x1Cu       /* 32-bit RO: NominalPerf */
#define ASI_EL2_CPPC_REG_LOWEST_PERF       0x20u       /* 32-bit RO: LowestPerf */
#define ASI_EL2_CPPC_REG_LOWEST_NONLINEAR  0x24u       /* 32-bit RO: LowestNonlinearPerf */
#define ASI_EL2_CPPC_REG_MIN_PERF          0x28u       /* 32-bit RW: MinimumPerformanceRegister */
#define ASI_EL2_CPPC_REG_MAX_PERF          0x2Cu       /* 32-bit RW: MaximumPerformanceRegister */
#define ASI_EL2_CPPC_REG_ENABLE            0x30u       /* 32-bit RW: CPPCEnableRegister */
#define ASI_EL2_CPPC_REG_PERF_LIMITED      0x34u       /* 32-bit RO: PerformanceLimitedRegister */
#define ASI_EL2_CPPC_REG_MAGIC             0x38u       /* 32-bit RO: "CPPC" (0x43505043) */
#define ASI_EL2_CPPC_MAGIC_VAL             0x43505043u /* "CPPC" */
#define ASI_EL2_CPPC_FLAG_ENABLED          0x43505031u /* "CPP1": patchable DSDT CPPF DWord (CPPC active) */
#define ASI_EL2_CPPC_FLAG_DISABLED         0x43505030u /* "CPP0": patchable DSDT CPPF DWord (CPPC masked on legacy m1n1) */

/* Dynamic DSDT optional-device _STA gating via patchable DWord Name (AWFL, 0xA5000000).
 * Upper byte 0xA5 guarantees a fixed 10-byte AML DWord encoding (0x08 "AWFL" 0x0C <u32>)
 * so AsiWinAcpiDxe can patch AWFL in-place from EL2 FLGL (+0x40) or UEFI NVRAM.
 * Uses high bits [23:16] so existing --flags 0x7FF WinPE boots remain 100% safe by
 * default (AWFL & 0x00FF0000 == 0 -> optional devices stay _STA = 0x00).
 * ATC0 (USB-C Port 0 debug tether) is NEVER gated on AWFL (permanently 0x00).
 * XHC0 (USB-C Port 0 xHCI) is gated on AWFL bit 21 and hard-locked OFF whenever
 * VUART/tether is active (SENR_CAP_VUART_PL011) or EL2 standalone is absent.
 */
#define ASI_ACPI_AWFL_MARKER       0xA5000000u
#define ASI_ACPI_AWFL_XHC1         (1u << 15) /* 0x00008000: XHC1 (Port 1, strictly EL2 SCAP bit 12 gated; never NVRAM opt-in) */
#define ASI_ACPI_AWFL_AGX          (1u << 16) /* 0x00010000: AGX0 */
#define ASI_ACPI_AWFL_POWER        (1u << 17) /* 0x00020000: PEP0, SMC0, UCM0 */
#define ASI_ACPI_AWFL_AUDIO        (1u << 18) /* 0x00040000: AUD0 */
#define ASI_ACPI_AWFL_CAMERA       (1u << 19) /* 0x00080000: CAM0 */
#define ASI_ACPI_AWFL_EXT_DP       (1u << 20) /* 0x00100000: ATC1 (Port 1 ONLY) */
#define ASI_ACPI_AWFL_XHC0         (1u << 21) /* 0x00200000: XHC0 (Port 0, standalone cable-free ONLY) */
#define ASI_ACPI_AWFL_MEDIA        (1u << 22) /* 0x00400000: MED0 (AVD0/AVE0/AJP0/1 hardware media, opt-in) */
#define ASI_ACPI_AWFL_ANE          (1u << 23) /* 0x00800000: ANE0 (Apple Neural Engine, opt-in) */
#define ASI_ACPI_AWFL_ALL_OPTIN    (ASI_ACPI_AWFL_AGX | ASI_ACPI_AWFL_POWER | \
                                    ASI_ACPI_AWFL_AUDIO | ASI_ACPI_AWFL_CAMERA | \
                                    ASI_ACPI_AWFL_EXT_DP | ASI_ACPI_AWFL_XHC0 | \
                                    ASI_ACPI_AWFL_MEDIA | ASI_ACPI_AWFL_ANE)
#define ASI_ACPI_AWFL_PATCH_MASK   (ASI_ACPI_AWFL_ALL_OPTIN | ASI_ACPI_AWFL_XHC1)

typedef struct {
    uint8_t  present; /* 1 = emit SENR OpRegion, AWFL, TZ00, LID0, GED0 in DSDT */
    uint64_t base;    /* EL2 Sensor/Control MMIO base, default 0x00000000F4008000 */
    uint64_t size;    /* EL2 Sensor/Control MMIO size, default 0x4000 */
    uint32_t ged_irq; /* GED0 GSIV, default ASI_GIC_PLAT_GED0_SPI (716) */
    uint32_t tz_psv;  /* TZ00 _PSV trip in dK (0 = default 3682 / 95 C; M4 ADT = 3732 / 100 C) */
    uint32_t tz_hot;  /* TZ00 _HOT trip in dK (0 = default 3782 / 105 C; M4 ADT = 3932 / 120 C) */
    uint32_t tz_crt;  /* TZ00 _CRT trip in dK (0 = default 3832 / 110 C; M4 ADT = 3982 / 125 C) */
} asi_el2_sensor_desc;

/* ---- Runtime SoC / CPU Topology Description ---- */
typedef struct {
    uint32_t size;          /* Cache size in bytes (0 = absent) */
    uint8_t  associativity; /* Ways */
    uint16_t line_size;     /* Line size in bytes (64 or 128) */
} asi_cache_desc;

typedef struct {
    uint32_t highest_perf;          /* MHz-aligned HighestPerformance (e.g. 2424 E / 3492 P on T8112) */
    uint32_t nominal_perf;          /* MHz-aligned NominalPerformance (matches m1n1 ref_counter rate) */
    uint32_t lowest_nonlinear_perf; /* MHz-aligned LowestNonlinearPerformance */
    uint32_t lowest_perf;           /* MHz-aligned LowestPerformance */
    uint32_t nominal_freq_mhz;      /* NominalFrequency (MHz) */
    uint32_t lowest_freq_mhz;       /* LowestFrequency (MHz) */
} asi_cppc_cluster_desc;

typedef struct {
    uint32_t              cluster_id;
    uint8_t               efficiency; /* 0 = E-core, 1 = P-core */
    uint32_t              ncores;
    uint64_t              mpidr_base; /* Core i receives mpidr_base + i */
    asi_cache_desc        l1i;
    asi_cache_desc        l1d;
    asi_cache_desc        l2;
    asi_cppc_cluster_desc cppc;
} asi_cluster_desc;

typedef struct {
    uint32_t uid;
    uint64_t mpidr;
    uint32_t cluster;
    uint8_t  efficiency;
    uint32_t perf_gsiv;
    uint32_t vgic_maint_gsiv;
    uint32_t parking_version;
    uint64_t parked_address;
    uint8_t  enabled;
    uint8_t  is_thread;
} asi_cpu_desc;

typedef struct {
    uint64_t ecam_base;
    uint64_t ecam_size;
    uint16_t segment;
    uint8_t  bus_min;
    uint8_t  bus_max;
    uint64_t mmio32_bus;  /* Bus address base for 32-bit window */
    uint64_t mmio32_host; /* Host physical address base (_TRA = host - bus) */
    uint64_t mmio32_size;
    uint64_t mmio64_base; /* Identity-mapped 64-bit / prefetch window */
    uint64_t mmio64_size;
} asi_pcie_desc;

typedef struct {
    uint64_t    base;
    uint32_t    size;
    uint32_t    irq;
    uint16_t    dbg2_subtype;
    uint8_t     access_size;    /* 0 = default 3 (DWORD) */
    uint8_t     bit_width;      /* 0 = default 32 */
    const char *hid;            /* e.g. "APPL8900" or "ARMH0011" */
    const char *namespace_path; /* e.g. "\\_SB.COM0" or "." */
    uint8_t     disabled;       /* 1 = COM0._STA returns 0x00 (hides unused S5L UART0; VUART0 DBG2/SPCR unaffected) */
} asi_uart_desc;

typedef struct {
    const char *name;      /* 4-char ASL NameSeg, e.g. "XHC1", "AINP", "AGX0", "ANS0" */
    const char *hid;       /* 7/8-char ACPI _HID, e.g. "PNP0D10", "APPL0004", "APPL8112" */
    const char *cid;       /* Optional 7/8-char ACPI _CID (NULL = omit _CID) */
    uint32_t    uid;
    uint64_t    mmio_base;
    uint64_t    mmio_size;
    uint64_t    mmio2_base;
    uint64_t    mmio2_size;
    uint64_t    mmio3_base;
    uint64_t    mmio3_size;
    uint64_t    mmio4_base;
    uint64_t    mmio4_size;
    uint64_t    mmio5_base;
    uint64_t    mmio5_size;
    uint64_t    mmio6_base;
    uint64_t    mmio6_size;
    uint64_t    mmio7_base;
    uint64_t    mmio7_size;
    uint32_t    irq;       /* Primary GSIV (0 = no interrupt) */
    uint32_t    irq2;      /* Optional secondary GSIV (0 = none) */
    uint32_t    awfl_mask; /* Optional ASI_ACPI_AWFL_* bit for dynamic _STA gating when enabled==0 */
    uint8_t     cca;       /* 1 = DMA coherent */
    uint8_t     enabled;   /* 1 -> _STA returns 0x0F; 0 -> dynamic AWFL gate or 0x00 */
} asi_device_stub;

/* Multi-BAR / multi-IRQ opt-in hardware accelerator node (e.g. MED0, ANE0) */
#define ASI_ACPI_MAX_ACCEL_BARS 12u
#define ASI_ACPI_MAX_ACCEL_IRQS 4u

typedef struct {
    uint64_t base;
    uint64_t size;
} asi_mmio_region;

typedef struct {
    uint8_t         present;   /* 1 = emit device node in DSDT */
    uint8_t         enabled;   /* 1 -> _STA returns 0x0F; 0 -> dynamic AWFL gate or 0x00 */
    uint8_t         cca;       /* 1 = DMA coherent */
    const char     *name;      /* 4-char ASL NameSeg, e.g. "MED0", "ANE0" */
    const char     *hid;       /* 7/8-char ACPI _HID, e.g. "APM08112", "APN08112" */
    const char     *cid;       /* Optional ACPI _CID, e.g. "APPL000E", "APPL8900" */
    uint32_t        uid;
    uint32_t        awfl_mask; /* ASI_ACPI_AWFL_MEDIA or ASI_ACPI_AWFL_ANE */
    uint32_t        nbars;
    asi_mmio_region bars[ASI_ACPI_MAX_ACCEL_BARS];
    uint32_t        nirqs;
    uint32_t        irqs[ASI_ACPI_MAX_ACCEL_IRQS];
} asi_accel_desc;

typedef struct {
    const char      *name;            /* CLI profile name, e.g. "t6041-16c" */
    const char      *soc_name;        /* Human-readable SoC description */
    asi_acpi_oem     oem;
    uint8_t          vaddr_bits;      /* <= 36 -> 0xF00000000/0xF10000000; > 36 -> 0x5000000000/0x5100000000 */
    uint64_t         gicd_override;   /* 0 = auto-select from vaddr_bits */
    uint64_t         gicr_override;   /* 0 = auto-select from vaddr_bits */
    uint32_t         gicr_stride;     /* 0 = default 0x20000 */
    uint32_t         vgic_maint_gsiv; /* e.g. 25 */
    uint8_t          gicd_first;      /* 1 = emit GICD before GICCs */
    /* GIC MSI Frame (type 0x0D) */
    uint64_t         msi_doorbell;    /* 0 = omit MSI frame */
    uint32_t         msi_flags;
    uint16_t         msi_spi_base;
    uint16_t         msi_spi_count;
    /* Dynamic cluster / CPU topology */
    uint32_t         nclusters;
    asi_cluster_desc clusters[ASI_ACPI_MAX_CLUSTERS];
    uint32_t         boot_cpu_index;
    /* Generic Timer (GTDT) */
    asi_gtdt_cfg     gtdt;
    /* Fixed ACPI Description Table (FADT) */
    asi_fadt_cfg     fadt;
    /* PCIe Root Complexes (MCFG + DSDT PCI0/RES0) */
    uint32_t         npcie;
    asi_pcie_desc    pcie[ASI_ACPI_MAX_ECAMS];
    /* Debug / Console UART (DBG2 + DSDT COM0) */
    uint8_t          has_uart;
    asi_uart_desc    uart;
    /* Apple Silicon vendor device stubs (XHC1..2, AINP, ANS0, AGX0, AUD0, PEP0, SMC0, UCM0, CAM0, ATC0..1) */
    uint32_t         nstubs;
    asi_device_stub  stubs[ASI_ACPI_MAX_STUBS];
    /* CRB fTPM 2.0 (TPM2 table + DSDT TPM0) */
    asi_tpm_desc        tpm;
    /* EL2 Unified Sensor/Control page @ 0xF4008000 (SENR OpRegion, TZ00, LID0, GED0, AWFL) */
    asi_el2_sensor_desc el2_sensor;
    /* Opt-in Hardware Media Engine (MED0: AVD0/AVE0/AJP0/1 + DARTs, gated on ASI_ACPI_AWFL_MEDIA) */
    asi_accel_desc      media;
    /* Opt-in Apple Neural Engine (ANE0: ane + dart-ane, gated on ASI_ACPI_AWFL_ANE) */
    asi_accel_desc      ane;
    /* Modern Standby S0ix (FADT LOW_POWER_S0_IDLE_CAPABLE bit 21 + CPU _LPI states) */
    bool                enable_s0ix;
    /* ACPI 6.5 CPPC v3 (_CPC on CPU0..N + \_SB._OSC negotiation + EL2 0xF4009000 page) */
    bool                enable_cppc;
    uint64_t            cppc_base;     /* Default ASI_EL2_CPPC_MMIO_BASE (0xF4009000) */
    bool                cppc_emit_psd; /* Emit per-cluster _PSD (HW_ALL) alongside _CPC */
} asi_soc_topology;

/* ---- Core Utility API ---- */

/* Checksum helper: sum of all bytes in buf[0..len-1] mod 256 (valid table == 0). */
uint8_t asi_acpi_checksum(const uint8_t *buf, size_t len);

/* Automatic GICv3 distributor/redistributor window selection by vaddr_bits. */
void asi_acpi_resolve_gicv3_window(uint8_t vaddr_bits,
                                   uint64_t *gicd_base,
                                   uint64_t *gicr_base);

/* Total CPU count across all clusters in a topology. Returns 0 if invalid. */
uint32_t asi_topology_cpu_count(const asi_soc_topology *topo);

/* Expand cluster descriptors into flat asi_cpu_desc array in ACPI UID order.
 * Returns number of CPUs written, or negative ASI_ACPI_E_* on error. */
int64_t asi_topology_expand_cpus(const asi_soc_topology *topo,
                                 asi_cpu_desc *out_cpus,
                                 size_t max_cpus);

/* Apply GTDT timer convention preset (Watari/ARM standard PPIs or NTASP PPIs). */
void asi_topology_set_timer_preset(asi_soc_topology *topo, asi_timer_preset preset);

/* Switch PSCI conduit between SMC and HVC (always keeps PSCI_COMPLIANT). */
void asi_topology_set_psci_conduit(asi_soc_topology *topo, asi_psci_conduit conduit);

/* Enable or disable CRB fTPM 2.0 (TPM0._STA and TPM2 table emission). */
void asi_topology_set_tpm_enabled(asi_soc_topology *topo, bool enabled);

/* Enable or disable a named device stub (e.g. "CAM0", "AGX0", "ATC0") in topo->stubs. */
void asi_topology_set_device_enabled(asi_soc_topology *topo, const char *name, bool enabled);

/* Enable or disable ACPI Modern Standby S0ix (FADT bit 21 + CPU _LPI idle states). */
void asi_topology_set_s0ix_enabled(asi_soc_topology *topo, bool enabled);

/* Enable or disable ACPI 6.5 CPPC v3 (_CPC on CPUs + \_SB._OSC negotiation). */
void asi_topology_set_cppc_enabled(asi_soc_topology *topo, bool enabled);

/* Retarget topology UART (DBG2 / SPCR) to EL2 virtual ARM PL011 @ 0xF400C000 (SPI 717). */
void asi_topology_set_vuart_pl011(asi_soc_topology *topo);

/* Compute Stage-2-interlocked DSDT AWFL bitmask from EL2 FLGL (+0x40), SCAP (+0x0C),
 * and optional UEFI NVRAM AsiWinDeviceMask. XHC0 (bit 21) and XHC1 (bit 15) are strictly
 * gated on EL2 FLGL_XHCI + SCAP live handoff capability bits and never NVRAM-overridable. */
uint32_t asi_acpi_resolve_el2_awfl(uint32_t flgl, uint32_t scap, uint32_t nv_mask,
                                   uint32_t *requested_out);

/* ---- Table Builders (return bytes written, or negative ASI_ACPI_E_*) ---- */

int64_t asi_build_madt(uint8_t *buf, size_t cap, const asi_soc_topology *topo);
int64_t asi_build_pptt(uint8_t *buf, size_t cap, const asi_soc_topology *topo);
int64_t asi_build_gtdt(uint8_t *buf, size_t cap, const asi_soc_topology *topo);
int64_t asi_build_fadt(uint8_t *buf, size_t cap, const asi_soc_topology *topo);
int64_t asi_build_mcfg(uint8_t *buf, size_t cap, const asi_soc_topology *topo);
int64_t asi_build_dbg2(uint8_t *buf, size_t cap, const asi_soc_topology *topo);
int64_t asi_build_spcr(uint8_t *buf, size_t cap, const asi_soc_topology *topo);
int64_t asi_build_tpm2(uint8_t *buf, size_t cap, const asi_soc_topology *topo);

/* Dynamic DSDT ASL text builder (freestanding; writes NUL-terminated ASL into buf).
 * Returns length written (excluding NUL), or negative ASI_ACPI_E_* on error. */
int64_t asi_build_dsdt_asl(char *buf, size_t cap, const asi_soc_topology *topo);

/* ---- Built-in SoC Profiles (src/profiles.c) ---- */
const asi_soc_topology *asi_profile_find(const char *name);
size_t                  asi_profile_count(void);
const asi_soc_topology *asi_profile_at(size_t index);

#endif /* ASI_ACPI_H */
