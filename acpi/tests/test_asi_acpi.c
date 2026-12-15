/* SPDX-License-Identifier: MIT
 *
 * test_asi_acpi.c — Comprehensive C11 unit tests & ABI layout _Static_asserts
 * for the freestanding asi_acpi dynamic multi-SoC ACPI table generator.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "asi_acpi.h"

/* ---- Compile-time ACPI 6.5 binary layout verification ---- */
_Static_assert(sizeof(asi_acpi_sdt_header)     == 36,  "SDT header must be 36 bytes");
_Static_assert(offsetof(asi_acpi_sdt_header, checksum) == 9, "SDT checksum offset");
_Static_assert(sizeof(asi_acpi_madt_header)    == 44,  "MADT header must be 44 bytes");
_Static_assert(sizeof(asi_acpi_gicc)           == 82,  "GICC rev 6 must be 82 bytes");
_Static_assert(offsetof(asi_acpi_gicc, acpi_processor_uid)               == 8,  "GICC UID offset");
_Static_assert(offsetof(asi_acpi_gicc, vgic_maintenance_interrupt)       == 56, "GICC vGIC maint offset");
_Static_assert(offsetof(asi_acpi_gicc, gicr_base_address)                == 60, "GICC GICR offset");
_Static_assert(offsetof(asi_acpi_gicc, mpidr)                            == 68, "GICC MPIDR offset");
_Static_assert(offsetof(asi_acpi_gicc, processor_power_efficiency_class) == 76, "GICC efficiency offset");
_Static_assert(sizeof(asi_acpi_gicd)           == 24,  "GICD must be 24 bytes");
_Static_assert(offsetof(asi_acpi_gicd, physical_base_address)            == 8,  "GICD base offset");
_Static_assert(sizeof(asi_acpi_gicr)           == 16,  "GICR must be 16 bytes");
_Static_assert(offsetof(asi_acpi_gicr, discovery_range_base)             == 4,  "GICR base offset");
_Static_assert(offsetof(asi_acpi_gicr, discovery_range_length)           == 12, "GICR length offset");
_Static_assert(sizeof(asi_acpi_gic_msi)        == 24,  "GIC MSI Frame must be 24 bytes");
_Static_assert(offsetof(asi_acpi_gic_msi, physical_base_address)         == 8,  "MSI base offset");
_Static_assert(offsetof(asi_acpi_gic_msi, spi_count)                     == 20, "MSI spi_count offset");
_Static_assert(offsetof(asi_acpi_gic_msi, spi_base)                      == 22, "MSI spi_base offset");
_Static_assert(sizeof(asi_acpi_gtdt)           == 104, "GTDT rev 3 must be 104 bytes");
_Static_assert(offsetof(asi_acpi_gtdt, nonsecure_pl1_gsiv)               == 56, "GTDT NS EL1 offset");
_Static_assert(offsetof(asi_acpi_gtdt, virtual_timer_gsiv)               == 64, "GTDT virt timer offset");
_Static_assert(offsetof(asi_acpi_gtdt, platform_timer_count)             == 88, "GTDT plat timers offset");
_Static_assert(sizeof(asi_acpi_pptt_processor) == 20,  "PPTT processor node must be 20 bytes");
_Static_assert(sizeof(asi_acpi_pptt_cache)     == 28,  "PPTT cache node rev 3 must be 28 bytes");
_Static_assert(offsetof(asi_acpi_pptt_cache, next_level_of_cache)        == 8,  "PPTT cache next_level offset");
_Static_assert(offsetof(asi_acpi_pptt_cache, cache_id)                   == 24, "PPTT cache_id offset");
_Static_assert(sizeof(asi_acpi_mcfg_header)    == 44,  "MCFG header must be 44 bytes");
_Static_assert(sizeof(asi_acpi_mcfg_entry)     == 16,  "MCFG entry must be 16 bytes");
_Static_assert(sizeof(asi_acpi_gas)            == 12,  "GAS must be 12 bytes");
_Static_assert(sizeof(asi_acpi_dbg2_header)    == 44,  "DBG2 header must be 44 bytes");
_Static_assert(sizeof(asi_acpi_dbg2_dev_info)  == 22,  "DBG2 dev_info must be 22 bytes");
_Static_assert(sizeof(asi_acpi_spcr)           == 80,  "SPCR rev 2 must be 80 bytes");
_Static_assert(offsetof(asi_acpi_spcr, interface_type)          == 36, "SPCR interface_type offset");
_Static_assert(offsetof(asi_acpi_spcr, base_address)            == 40, "SPCR base_address offset");
_Static_assert(offsetof(asi_acpi_spcr, interrupt_type)          == 52, "SPCR interrupt_type offset");
_Static_assert(offsetof(asi_acpi_spcr, irq)                     == 53, "SPCR irq offset");
_Static_assert(offsetof(asi_acpi_spcr, global_system_interrupt) == 54, "SPCR gsiv offset");
_Static_assert(offsetof(asi_acpi_spcr, baud_rate)               == 58, "SPCR baud_rate offset");
_Static_assert(offsetof(asi_acpi_spcr, terminal_type)           == 62, "SPCR terminal_type offset");
_Static_assert(offsetof(asi_acpi_spcr, pci_device_id)           == 64, "SPCR pci_device_id offset");
_Static_assert(offsetof(asi_acpi_spcr, pci_vendor_id)           == 66, "SPCR pci_vendor_id offset");
_Static_assert(sizeof(asi_acpi_tpm2)           == 64,  "TPM2 rev 4 CRB table must be 64 bytes");
_Static_assert(offsetof(asi_acpi_tpm2, platform_class)       == 36, "TPM2 platform_class offset");
_Static_assert(offsetof(asi_acpi_tpm2, control_area_address) == 40, "TPM2 control_area_address offset");
_Static_assert(offsetof(asi_acpi_tpm2, start_method)         == 48, "TPM2 start_method offset");
_Static_assert(offsetof(asi_acpi_tpm2, start_method_params)  == 52, "TPM2 start_method_params offset");

static int tests_run    = 0;
static int tests_failed = 0;

#define CHECK(cond, msg)                                                          \
    do {                                                                          \
        tests_run++;                                                              \
        if (!(cond)) {                                                            \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));     \
            tests_failed++;                                                       \
        }                                                                         \
    } while (0)

static uint16_t rd16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static uint64_t rd64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static void test_gicv3_window_selection(void)
{
    uint64_t d = 0, r = 0;
    asi_acpi_resolve_gicv3_window(36, &d, &r);
    CHECK(d == 0xF00000000ULL, "36-bit GICD base == 0xF00000000");
    CHECK(r == 0xF10000000ULL, "36-bit GICR base == 0xF10000000");

    asi_acpi_resolve_gicv3_window(32, &d, &r);
    CHECK(d == 0xF00000000ULL && r == 0xF10000000ULL, "<=36-bit selects low window");

    asi_acpi_resolve_gicv3_window(40, &d, &r);
    CHECK(d == 0x5000000000ULL, "40-bit GICD base == 0x5000000000");
    CHECK(r == 0x5100000000ULL, "40-bit GICR base == 0x5100000000");

    asi_acpi_resolve_gicv3_window(42, &d, &r);
    CHECK(d == 0x5000000000ULL && r == 0x5100000000ULL, "42-bit selects high window");
}

static void test_madt_invariants_and_errors(void)
{
    uint8_t buf[8192];
    const asi_soc_topology *p16 = asi_profile_find("t6041-16c");
    const asi_soc_topology *p14 = asi_profile_find("t6041-14c");
    CHECK(p16 != NULL && p14 != NULL, "t6041-16c and t6041-14c profiles exist");

    int64_t n16 = asi_build_madt(buf, sizeof buf, p16);
    CHECK(n16 > 0, "t6041-16c MADT builds");
    CHECK(memcmp(buf, "APIC", 4) == 0, "MADT signature is APIC");
    CHECK(buf[8] == 6, "MADT revision is 6");
    CHECK(asi_acpi_checksum(buf, (size_t)n16) == 0, "MADT checksum valid");

    int64_t n14 = asi_build_madt(buf, sizeof buf, p14);
    CHECK(n14 > 0, "t6041-14c MADT builds");
    CHECK(n16 - n14 == (int64_t)(2 * sizeof(asi_acpi_gicc)),
          "16c vs 14c MADT differs by exactly 2 GICCs (164 bytes)");

    /* Buffer too small */
    CHECK(asi_build_madt(buf, (size_t)n14 - 1, p14) == ASI_ACPI_E_SMALL,
          "MADT rejects undersized buffer");

    /* Duplicate MPIDR rejection */
    asi_soc_topology bad = *p16;
    bad.clusters[2].mpidr_base = bad.clusters[1].mpidr_base;
    CHECK(asi_build_madt(buf, sizeof buf, &bad) == ASI_ACPI_E_INVAL,
          "MADT rejects duplicate MPIDRs across clusters");

    /* MSI SPI window out of architectural range (> 1019) */
    bad = *p16;
    bad.msi_spi_base  = 900;
    bad.msi_spi_count = 121; /* 900 + 121 - 1 = 1020 > 1019 */
    CHECK(asi_build_madt(buf, sizeof buf, &bad) == ASI_ACPI_E_INVAL,
          "MADT rejects MSI window exceeding SPI 1019");

    /* MSI SPI base < 32 */
    bad = *p16;
    bad.msi_spi_base  = 16;
    bad.msi_spi_count = 32;
    CHECK(asi_build_madt(buf, sizeof buf, &bad) == ASI_ACPI_E_INVAL,
          "MADT rejects MSI SPI base < 32");

    /* Boot CPU index out of range */
    bad = *p16;
    bad.boot_cpu_index = 16;
    CHECK(asi_build_madt(buf, sizeof buf, &bad) == ASI_ACPI_E_INVAL,
          "MADT rejects boot_cpu_index >= ncpus");

    /* Non-zero boot_cpu_index places boot CPU first */
    bad = *p14;
    bad.boot_cpu_index = 4;
    int64_t nb = asi_build_madt(buf, sizeof buf, &bad);
    CHECK(nb == n14 && asi_acpi_checksum(buf, (size_t)nb) == 0,
          "MADT builds with non-zero boot_cpu_index");
    /* GICD is first (24B at off 44), so first GICC is at 44 + 24 = 68 */
    CHECK(rd32(buf + 68 + 8) == 4, "First GICC has boot_cpu_index UID == 4");
}

static void test_pptt_caches_and_hierarchy(void)
{
    uint8_t buf[8192];
    const asi_soc_topology *p16 = asi_profile_find("t6041-16c");
    int64_t len = asi_build_pptt(buf, sizeof buf, p16);
    CHECK(len > 0, "t6041-16c PPTT builds");
    CHECK(memcmp(buf, "PPTT", 4) == 0, "PPTT signature is PPTT");
    CHECK(buf[8] == 3, "PPTT revision is 3");
    CHECK(asi_acpi_checksum(buf, (size_t)len) == 0, "PPTT checksum valid");

    /* Walk every node and validate processor hierarchy + L1I/L1D/L2 caches */
    size_t off = 36;
    int proc_nodes = 0, cache_nodes = 0;
    int l1i_cnt = 0, l1d_cnt = 0, l2_cnt = 0;
    uint32_t seen_cache_ids[64];
    size_t n_cache_ids = 0;

    while (off < (size_t)len) {
        uint8_t type = buf[off];
        uint8_t nlen = buf[off + 1];
        CHECK(nlen >= 20 && off + nlen <= (size_t)len, "PPTT node bounds valid");
        if (type == ASI_PPTT_TYPE_PROCESSOR) {
            proc_nodes++;
            uint32_t parent = rd32(buf + off + 8);
            uint32_t npriv  = rd32(buf + off + 16);
            CHECK(nlen == 20 + 4 * npriv, "PPTT proc length matches private resource count");
            if (proc_nodes == 1) {
                CHECK(parent == 0, "Root package has parent == 0");
                CHECK(npriv == 0, "Root package has 0 private resources");
            } else {
                CHECK(parent >= 36 && parent < (uint32_t)len, "Proc parent offset in bounds");
                CHECK(buf[parent] == ASI_PPTT_TYPE_PROCESSOR, "Proc parent is processor node");
            }
            for (uint32_t r = 0; r < npriv; r++) {
                uint32_t roff = rd32(buf + off + 20 + 4 * r);
                CHECK(roff >= 36 && roff < (uint32_t)len, "Private resource offset in bounds");
                CHECK(buf[roff] == ASI_PPTT_TYPE_CACHE, "Private resource is cache node");
            }
        } else if (type == ASI_PPTT_TYPE_CACHE) {
            cache_nodes++;
            CHECK(nlen == 28, "PPTT rev 3 cache node is 28 bytes");
            uint32_t flags = rd32(buf + off + 4);
            uint32_t next  = rd32(buf + off + 8);
            uint32_t csize = rd32(buf + off + 12);
            uint32_t sets  = rd32(buf + off + 16);
            uint8_t  assoc = buf[off + 20];
            uint8_t  attr  = buf[off + 21];
            uint16_t line  = rd16(buf + off + 22);
            uint32_t cid   = rd32(buf + off + 24);
            CHECK(flags == ASI_PPTT_CACHE_ALL_VALID, "Cache node has all rev 3 flags valid");
            CHECK(csize == sets * assoc * line, "Cache size == sets * assoc * line_size");
            CHECK(cid != 0, "Cache ID is non-zero");
            for (size_t j = 0; j < n_cache_ids; j++)
                CHECK(seen_cache_ids[j] != cid, "Cache ID is unique");
            if (n_cache_ids < 64)
                seen_cache_ids[n_cache_ids++] = cid;

            uint8_t ctype = (attr >> 2) & 0x3u;
            if (ctype == 1) {
                l1i_cnt++;
                CHECK(next != 0 && buf[next] == ASI_PPTT_TYPE_CACHE, "L1I points to L2 cache");
            } else if (ctype == 0) {
                l1d_cnt++;
                CHECK(next != 0 && buf[next] == ASI_PPTT_TYPE_CACHE, "L1D points to L2 cache");
            } else if (ctype == 2) {
                l2_cnt++;
                CHECK(next == 0, "L2 has next_level == 0");
            }
        } else {
            CHECK(0, "Unexpected PPTT node type");
        }
        off += nlen;
    }

    CHECK(proc_nodes == 1 + 3 + 16, "t6041-16c PPTT has 20 processor nodes (1+3+16)");
    CHECK(l2_cnt == 3, "t6041-16c PPTT has 3 shared L2 cache nodes");
    CHECK(l1i_cnt == 16, "t6041-16c PPTT has 16 private L1I cache nodes");
    CHECK(l1d_cnt == 16, "t6041-16c PPTT has 16 private L1D cache nodes");
    CHECK(cache_nodes == 35, "t6041-16c PPTT has 35 total cache nodes");

    /* Invalid cache geometry rejected */
    asi_soc_topology bad = *p16;
    bad.clusters[0].l2.size = 1000; /* Not divisible by 16 * 128 = 2048 */
    CHECK(asi_build_pptt(buf, sizeof buf, &bad) == ASI_ACPI_E_INVAL,
          "PPTT rejects non-divisible cache geometry");
}

static void test_gtdt_and_fadt_variants(void)
{
    uint8_t buf[512];
    asi_soc_topology topo = *asi_profile_find("t6041-16c");

    /* Standard ARM PPIs */
    asi_topology_set_timer_preset(&topo, ASI_TIMER_STANDARD_ARM);
    int64_t gn = asi_build_gtdt(buf, sizeof buf, &topo);
    CHECK(gn == 104 && asi_acpi_checksum(buf, (size_t)gn) == 0, "GTDT rev 3 104B valid");
    CHECK(rd32(buf + 48) == 29, "GTDT standard Sec EL1 == 29");
    CHECK(rd32(buf + 56) == 30, "GTDT standard NS EL1 == 30");
    CHECK((rd32(buf + 60) & ASI_GTDT_TIMER_ALWAYS_ON) != 0, "GTDT NS EL1 ALWAYS_ON set");
    CHECK(rd32(buf + 64) == 27, "GTDT standard Virt == 27");
    CHECK(rd32(buf + 72) == 26, "GTDT standard NS EL2 == 26");

    /* NTASP timer convention */
    asi_topology_set_timer_preset(&topo, ASI_TIMER_NTASP);
    gn = asi_build_gtdt(buf, sizeof buf, &topo);
    CHECK(gn == 104 && asi_acpi_checksum(buf, (size_t)gn) == 0, "GTDT NTASP valid");
    CHECK(rd32(buf + 56) == 17, "GTDT NTASP NS EL1 == 17");
    CHECK(rd32(buf + 64) == 18, "GTDT NTASP Virt == 18");

    /* FADT PSCI SMC vs HVC + enforced HW_REDUCED_ACPI */
    topo.fadt.flags = 0; /* Builder must still set HW_REDUCED_ACPI */
    asi_topology_set_psci_conduit(&topo, ASI_PSCI_SMC);
    int64_t fn = asi_build_fadt(buf, sizeof buf, &topo);
    CHECK(fn == 276 && asi_acpi_checksum(buf, (size_t)fn) == 0, "FADT SMC 276B valid");
    CHECK(buf[8] == 6 && buf[131] == 5, "FADT rev 6.5");
    CHECK((rd32(buf + 112) & ASI_FADT_HW_REDUCED_ACPI) != 0, "FADT enforces HW_REDUCED_ACPI");
    CHECK(rd16(buf + 129) == ASI_FADT_ARM_PSCI_COMPLIANT, "FADT SMC conduit clears HVC bit");

    asi_topology_set_psci_conduit(&topo, ASI_PSCI_HVC);
    fn = asi_build_fadt(buf, sizeof buf, &topo);
    CHECK(fn == 276 && asi_acpi_checksum(buf, (size_t)fn) == 0, "FADT HVC 276B valid");
    CHECK(rd16(buf + 129) == (ASI_FADT_ARM_PSCI_COMPLIANT | ASI_FADT_ARM_PSCI_USE_HVC),
          "FADT HVC conduit sets PSCI_COMPLIANT | PSCI_USE_HVC");

    /* S0ix Modern Standby (LOW_POWER_S0_IDLE_CAPABLE bit 21) */
    CHECK(!topo.enable_s0ix, "enable_s0ix defaults to false");
    CHECK((rd32(buf + 112) & ASI_FADT_LOW_POWER_S0) == 0,
          "FADT LOW_POWER_S0_IDLE_CAPABLE clear by default");

    /* Direct enable_s0ix = true sets bit 21 in fadt.c */
    topo.enable_s0ix = true;
    fn = asi_build_fadt(buf, sizeof buf, &topo);
    CHECK(fn == 276 && asi_acpi_checksum(buf, (size_t)fn) == 0, "FADT S0ix 276B valid");
    CHECK((rd32(buf + 112) & ASI_FADT_HW_REDUCED_ACPI) != 0,
          "FADT S0ix preserves HW_REDUCED_ACPI");
    CHECK((rd32(buf + 112) & ASI_FADT_LOW_POWER_S0) != 0,
          "FADT S0ix sets LOW_POWER_S0_IDLE_CAPABLE (bit 21)");

    /* Helper toggle back off clears bit 21 */
    asi_topology_set_s0ix_enabled(&topo, false);
    fn = asi_build_fadt(buf, sizeof buf, &topo);
    CHECK(fn == 276 && asi_acpi_checksum(buf, (size_t)fn) == 0, "FADT S0ix-off 276B valid");
    CHECK((rd32(buf + 112) & ASI_FADT_LOW_POWER_S0) == 0,
          "FADT S0ix disabled clears LOW_POWER_S0_IDLE_CAPABLE");

    /* FADT PM Profile checks: Mobile (2) for MacBook profiles, Desktop (1) for Desktop/QEMU */
    {
        static const char *mobile_profiles[] = {
            "t8112-8c", "t8132-10c", "t6041-16c", "t6041-14c", "t6021-12c", "t8103-8c"
        };
        static const char *desktop_profiles[] = {
            "qemu-m4max"
        };
        for (size_t i = 0; i < sizeof(mobile_profiles) / sizeof(mobile_profiles[0]); i++) {
            const asi_soc_topology *mp = asi_profile_find(mobile_profiles[i]);
            CHECK(mp != NULL, "Mobile profile exists");
            if (mp) {
                int64_t mfn = asi_build_fadt(buf, sizeof buf, mp);
                CHECK(mfn == 276 && asi_acpi_checksum(buf, (size_t)mfn) == 0,
                      "Mobile profile FADT valid");
                CHECK(buf[45] == ASI_FADT_PM_MOBILE,
                      "MacBook profile FADT preferred_pm_profile == ASI_FADT_PM_MOBILE (2)");
            }
        }
        for (size_t i = 0; i < sizeof(desktop_profiles) / sizeof(desktop_profiles[0]); i++) {
            const asi_soc_topology *dp = asi_profile_find(desktop_profiles[i]);
            CHECK(dp != NULL, "Desktop/QEMU profile exists");
            if (dp) {
                int64_t dfn = asi_build_fadt(buf, sizeof buf, dp);
                CHECK(dfn == 276 && asi_acpi_checksum(buf, (size_t)dfn) == 0,
                      "Desktop/QEMU profile FADT valid");
                CHECK(buf[45] == ASI_FADT_PM_DESKTOP,
                      "Desktop/QEMU profile FADT preferred_pm_profile == ASI_FADT_PM_DESKTOP (1)");
            }
        }
    }
}

static void test_mcfg_dbg2_and_dynamic_sku(void)
{
    uint8_t buf[8192];
    static char asl[131072];

    /* Build a custom runtime 20-core Ultra-like topology (4E + 8P + 8P) */
    asi_soc_topology dyn = *asi_profile_find("t6041-16c");
    dyn.name = "custom-20c";
    dyn.clusters[1].ncores = 8;
    dyn.clusters[2].ncores = 8;
    CHECK(asi_topology_cpu_count(&dyn) == 20, "Dynamic 20c topology reports 20 CPUs");

    int64_t mn = asi_build_madt(buf, sizeof buf, &dyn);
    CHECK(mn > 0 && asi_acpi_checksum(buf, (size_t)mn) == 0, "Dynamic 20c MADT builds");
    /* Verify GICR length == 20 * 0x20000 = 0x280000 */
    size_t gicr_off = 44 + 24 + 20 * 82;
    CHECK(buf[gicr_off] == ASI_MADT_TYPE_GICR, "20c GICR entry at expected offset");
    CHECK(rd32(buf + gicr_off + 12) == 20u * 0x20000u, "20c GICR length == 0x280000");

    int64_t pn = asi_build_pptt(buf, sizeof buf, &dyn);
    CHECK(pn > 0 && asi_acpi_checksum(buf, (size_t)pn) == 0, "Dynamic 20c PPTT builds");

    int64_t an = asi_build_dsdt_asl(asl, sizeof asl, &dyn);
    CHECK(an > 0, "Dynamic 20c DSDT ASL builds");
    CHECK(strstr(asl, "Device (CP13)") != NULL, "20c DSDT emits 4-char CP13 for CPU 19");
    CHECK(strstr(asl, "Device (XHC1)") != NULL, "T6041 DSDT emits XHC1 (PNP0D10)");
    CHECK(strstr(asl, "Name (_CID, \"APPL0003\")") != NULL, "T6041 DSDT emits ANS0 _CID APPL0003");
    CHECK(strstr(asl, "0x000000044DCC0000") != NULL, "T6041 ANS0 uses unified reg[9] 0x44DCC0000");
    CHECK(strstr(asl, "0x000000040DCC0000") == NULL, "T6041 ANS0 omits faulting reg[3] 0x40DCC0000");
    CHECK(strstr(asl, "Device (AUD0)") != NULL, "T6041 DSDT emits AUD0");
    CHECK(strstr(asl, "Device (PEP0)") != NULL, "T6041 DSDT emits PEP0");
    CHECK(strstr(asl, "Device (SMC0)") != NULL, "T6041 DSDT emits SMC0");
    CHECK(strstr(asl, "Device (UCM0)") != NULL, "T6041 DSDT emits UCM0");
    CHECK(strstr(asl, "Device (CAM0)") != NULL, "T6041 DSDT emits CAM0");
    CHECK(strstr(asl, "Name (_HID, \"APC06041\")") != NULL, "T6041 CAM0 _HID is APC06041");
    CHECK(strstr(asl, "Name (_CID, \"APPL000B\")") != NULL, "T6041 CAM0 _CID is APPL000B");
    CHECK(strstr(asl, "Device (ATC0)") != NULL, "T6041 DSDT emits ATC0");
    CHECK(strstr(asl, "Device (ATC1)") != NULL, "T6041 DSDT emits ATC1");
    CHECK(strstr(asl, "Name (_HID, \"APPL000C\")") != NULL, "T6041 ATC0/ATC1 _HID is APPL000C");
    CHECK(strstr(asl, "0x0000000382A90000") != NULL, "T6041 ATC0 has real atc-phy0 MMIO 0x382A90000");
    CHECK(strstr(asl, "0x000000038AA90000") != NULL, "T6041 ATC1 has real atc-phy1 MMIO 0x38AA90000");
    CHECK(strstr(asl, "Name (_LPI,") == NULL, "Default DSDT omits _LPI when enable_s0ix is false");
    CHECK(strstr(asl, "Device (TPM0)") != NULL, "T6041 DSDT emits TPM0");
    CHECK(strstr(asl, "Name (_HID, \"MSFT0101\")") != NULL, "TPM0 _HID is MSFT0101");
    CHECK(strstr(asl, "Name (TPMF, 0x54504D30)") != NULL, "TPM0 defaults to disabled TPMF=0x54504D30");
    CHECK(strstr(asl, "Method (_DSM, 4, Serialized)") != NULL, "TPM0 emits _DSM method");
    CHECK(strstr(asl, "3DDDFAA6-361B-4EB4-A424-8D10089D1653") != NULL, "TPM0 _DSM implements TCG PPI UUID");
    CHECK(strstr(asl, "376054ED-CC13-4675-901C-4756D7F2D45D") != NULL, "TPM0 _DSM implements TCG Memory Clear UUID");
    CHECK(strstr(asl, "CF8E16A5-C1E8-4E25-B712-4F54A96702C8") != NULL, "TPM0 _DSM implements TCG HINF UUID");
    CHECK(strstr(asl, "Return (\"1.3\")") != NULL, "TPM0 _DSM reports TCG PPI version 1.3");
    CHECK(dyn.msi_spi_base == 512u && dyn.msi_spi_count == 192u,
          "T6041 MADT MSI frame shrunk to 192 SPIs [512..703]");

    /* T8132 (Mac16,13 M4) live ADT parity & unified ANS0 checks */
    {
        asi_soc_topology t8132 = *asi_profile_find("t8132-10c");
        int64_t a8132 = asi_build_dsdt_asl(asl, sizeof asl, &t8132);
        CHECK(a8132 > 0, "T8132 DSDT ASL builds");
        CHECK(t8132.msi_spi_base == 512u && t8132.msi_spi_count == 192u,
              "T8132 MADT MSI frame shrunk to 192 SPIs [512..703]");
        CHECK(strstr(asl, "Name (AWFL, 0xA5000000)") != NULL, "T8132 DSDT emits EL2 AWFL marker");
        CHECK(strstr(asl, "OperationRegion (SENR, SystemMemory, 0x00000000F4008000,") != NULL,
              "T8132 DSDT emits EL2 SENR OperationRegion");
        CHECK(strstr(asl, "Device (GED0)") != NULL, "T8132 DSDT emits GED0");
        CHECK(strstr(asl, "Device (XHC0)") != NULL && strstr(asl, "Device (XHC1)") != NULL,
              "T8132 DSDT emits XHC0 + XHC1");
        {
            const char *t8132_com0 = strstr(asl, "Device (COM0)");
            const char *t8132_pci0 = strstr(asl, "Device (PCI0)");
            CHECK(t8132_com0 && t8132_pci0 && t8132_com0 < t8132_pci0,
                  "T8132 emits COM0 before PCI0");
            if (t8132_com0 && t8132_pci0) {
                CHECK(strstr(t8132_com0, "Method (_STA, 0, NotSerialized) { Return (0x00) }") != NULL &&
                      strstr(t8132_com0, "Method (_STA, 0, NotSerialized) { Return (0x00) }") < t8132_pci0,
                      "T8132 COM0 (APPL8900) _STA returns 0x00 (hides ghost S5L UART0; VUART0 PL011 unaffected)");
            }
            const char *t8132_xhc1 = strstr(asl, "Device (XHC1)");
            const char *t8132_ainp = strstr(asl, "Device (AINP)");
            CHECK(t8132_xhc1 && t8132_ainp && t8132_xhc1 < t8132_ainp,
                  "T8132 emits XHC1 before AINP");
            if (t8132_xhc1 && t8132_ainp) {
                CHECK(strstr(t8132_xhc1, "\\_SB.AWFL & 0x00008000") != NULL &&
                      strstr(t8132_xhc1, "\\_SB.AWFL & 0x00008000") < t8132_ainp,
                      "T8132 XHC1 _STA dynamically gated on ASI_ACPI_AWFL_XHC1 (0x00008000)");
            }
            const char *t8132_atc1 = strstr(asl, "Device (ATC1)");
            const char *t8132_med0 = strstr(asl, "Device (MED0)");
            CHECK(t8132_atc1 && t8132_med0 && t8132_atc1 < t8132_med0,
                  "T8132 emits ATC1 before MED0");
            if (t8132_atc1 && t8132_med0) {
                CHECK(strstr(t8132_atc1, "\\_SB.AWFL & 0x00100000") != NULL &&
                      strstr(t8132_atc1, "\\_SB.AWFL & 0x00100000") < t8132_med0,
                      "T8132 ATC1 _STA obeys AWFL_EXT_DP (0x00100000) by default (no forced DP altmode on tether)");
            }
            const char *t8132_ane0 = strstr(asl, "Device (ANE0)");
            const char *t8132_tpm0 = strstr(asl, "Device (TPM0)");
            CHECK(t8132_ane0 && t8132_tpm0 && t8132_ane0 < t8132_tpm0,
                  "T8132 emits ANE0 before TPM0");
            if (t8132_ane0 && t8132_tpm0) {
                CHECK(strstr(t8132_ane0, "0x0000000500000000") < t8132_tpm0 &&
                      strstr(t8132_ane0, "0x0000000501800000") < t8132_tpm0 &&
                      strstr(t8132_ane0, "0x0000000501820000") < t8132_tpm0 &&
                      strstr(t8132_ane0, "0x0000000501840000") < t8132_tpm0 &&
                      strstr(t8132_ane0, "0x0000000501810000") < t8132_tpm0 &&
                      strstr(t8132_ane0, "0x0000000380724000") < t8132_tpm0 &&
                      strstr(t8132_ane0, "0x0000000501850000") < t8132_tpm0 &&
                      strstr(t8132_ane0, "0x0000000501FFFFFF") < t8132_tpm0 &&
                      strstr(t8132_ane0, "0x00000000007B0000") < t8132_tpm0,
                      "T8132 ANE0 exposes BAR0..BAR6 including upper aperture 0x501850000+0x7B0000");
            }
        }
        CHECK(strstr(asl, "Name (_HID, \"APPL8132\")") != NULL, "T8132 ANS0 _HID is APPL8132");
        CHECK(strstr(asl, "0x00000004C5CC0000") != NULL, "T8132 ANS0 uses unified reg[9] 0x4C5CC0000");
        CHECK(strstr(asl, "0x0000000485CC0000") == NULL, "T8132 ANS0 omits faulting reg[3] 0x485CC0000");
        CHECK(strstr(asl, "Name (_HID, \"APG08132\")") != NULL, "T8132 AGX0 _HID is APG08132");
        CHECK(strstr(asl, "Name (_HID, \"APA08132\")") != NULL, "T8132 AUD0 _HID is APA08132");
        {
            const char *t8132_agx = strstr(asl, "Device (AGX0)");
            const char *t8132_aud = strstr(asl, "Device (AUD0)");
            const char *t8132_pep = strstr(asl, "Device (PEP0)");
            CHECK(t8132_agx && t8132_aud && t8132_pep && t8132_agx < t8132_aud && t8132_aud < t8132_pep,
                  "T8132 emits AGX0 -> AUD0 -> PEP0 in order");
            if (t8132_agx && t8132_aud && t8132_pep) {
                CHECK(strstr(t8132_agx, "0x0000000300000000") < t8132_aud &&
                      strstr(t8132_agx, "0x0000000302600000") < t8132_aud &&
                      strstr(t8132_agx, "{ 714 }") < t8132_aud &&
                      strstr(t8132_agx, "{ 718 }") < t8132_aud &&
                      strstr(t8132_agx, "\\_SB.AWFL & 0x00010000") < t8132_aud,
                      "T8132 AGX0 exposes sgx + gfx-asc MMIO, SPIs 714 + 718, and AWFL bit 16 gate");
                CHECK(strstr(t8132_aud, "0x0000000393800000") < t8132_pep &&
                      strstr(t8132_aud, "0x0000000393300000") < t8132_pep &&
                      strstr(t8132_aud, "0x00000003AD014000") < t8132_pep &&
                      strstr(t8132_aud, "0x00000003AD01C000") < t8132_pep &&
                      strstr(t8132_aud, "{ 475 }") < t8132_pep &&
                      strstr(t8132_aud, "{ 478 }") < t8132_pep &&
                      strstr(t8132_aud, "\\_SB.AWFL & 0x00040000") < t8132_pep,
                      "T8132 AUD0 exposes admac-base-ns, admac-leap-ns, i2c1, i2c3, IRQs 475+478, and AWFL bit 18 gate");
            }
        }
        CHECK(strstr(asl, "Name (_HID, \"APP08132\")") != NULL, "T8132 PEP0 _HID is APP08132");
        CHECK(strstr(asl, "Name (_HID, \"APC08132\")") != NULL, "T8132 CAM0 _HID is APC08132");
        CHECK(strstr(asl, "0x0000000388908000") != NULL, "T8132 UCM0 exposes nub-spmi-a0 0x388908000");
        CHECK(strstr(asl, "0x0000000402A90000") != NULL && strstr(asl, "0x000000040AA90000") != NULL,
              "T8132 ATC0/ATC1 expose real Mac16,13 atc-phy0/1 MMIO");
        /* Live-verified safe Mac16,13 M4 CPPC OPP caps (aligned with EL2 hv_win_cppc) */
        CHECK(t8132.clusters[0].cppc.highest_perf == 2808u &&
              t8132.clusters[0].cppc.nominal_perf == 2808u &&
              t8132.clusters[0].cppc.lowest_nonlinear_perf == 1476u &&
              t8132.clusters[0].cppc.lowest_perf == 900u &&
              t8132.clusters[0].cppc.nominal_freq_mhz == 2808u &&
              t8132.clusters[0].cppc.lowest_freq_mhz == 900u,
              "T8132 E-cluster CPPC OPP matches safe EL2 cap (900..2808 MHz, Nom/Ref=2808)");
        CHECK(t8132.clusters[1].cppc.highest_perf == 4104u &&
              t8132.clusters[1].cppc.nominal_perf == 2808u &&
              t8132.clusters[1].cppc.lowest_nonlinear_perf == 1800u &&
              t8132.clusters[1].cppc.lowest_perf == 912u &&
              t8132.clusters[1].cppc.nominal_freq_mhz == 2808u &&
              t8132.clusters[1].cppc.lowest_freq_mhz == 912u,
              "T8132 P-cluster CPPC OPP matches safe EL2 cap (912..4104 MHz, Nom/Ref=2808)");
        CHECK(t8132.cppc_emit_psd, "T8132 profile enables per-cluster _PSD (HW_ALL)");
        asi_topology_set_cppc_enabled(&t8132, true);
        a8132 = asi_build_dsdt_asl(asl, sizeof asl, &t8132);
        CHECK(a8132 > 0, "T8132 DSDT ASL with CPPC enabled builds");
        {
            const char *c0 = strstr(asl, "Device (CPU0)");
            const char *c6 = strstr(asl, "Device (CPU6)");
            const char *c7 = strstr(asl, "Device (CPU7)");
            CHECK(c0 && c6 && c7 && c0 < c6 && c6 < c7, "T8132 CPU0/CPU6/CPU7 present in order");
            if (c0 && c6 && c7) {
                CHECK(strstr(c0, "2808,") < c6 &&
                      strstr(c0, "1476,") < c6 &&
                      strstr(c0, "900,") < c6 &&
                      strstr(c0, "0x00000000F4009018") == NULL,
                      "T8132 CPU0 (E-core) _CPC emits safe 2808/2808/1476/900 OPP bounds with _CPC[6] NULL");
                CHECK(strstr(c0,
                             "ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },\n"
                             "                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },\n"
                             "                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },\n"
                             "                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009008, 0x04) },") != NULL &&
                      strstr(c0,
                             "ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },\n"
                             "                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },\n"
                             "                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },\n"
                             "                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009008, 0x04) },") < c6,
                      "T8132 CPU0 _CPC[10..12] (including CounterWraparoundTime) are NULL SystemMemory GAS (no fxppm Event ID 54)");
                CHECK(strstr(c6, "4104,") < c7 &&
                      strstr(c6, "2808,") < c7 &&
                      strstr(c6, "1800,") < c7 &&
                      strstr(c6, "912,") < c7 &&
                      strstr(c6, "0x00000000F4009198") == NULL,
                      "T8132 CPU6 (P-core) _CPC emits safe 4104/2808/1800/912 OPP bounds with _CPC[6] NULL");
                const char *psd0 = strstr(c0, "Name (_PSD, Package (0x01)");
                const char *psd6 = strstr(c6, "Name (_PSD, Package (0x01)");
                CHECK(psd0 != NULL && psd0 < c6 &&
                      strstr(psd0, "0xFE,") != NULL && strstr(psd0, "0xFE,") < c6 &&
                      strstr(psd0, "6\n") != NULL && strstr(psd0, "6\n") < c6,
                      "T8132 CPU0 (E-cluster) emits _PSD Domain 0, CoordType=0xFE (HW_ALL), 6 cores");
                CHECK(psd6 != NULL && psd6 < c7 &&
                      strstr(psd6, "0xFE,") != NULL && strstr(psd6, "0xFE,") < c7 &&
                      strstr(psd6, "4\n") != NULL && strstr(psd6, "4\n") < c7,
                      "T8132 CPU6 (P-cluster) emits _PSD Domain 1, CoordType=0xFE (HW_ALL), 4 cores");
            }
            CHECK(strstr(asl, "ThermalZone (TZ00)") != NULL &&
                  strstr(asl, "Name (_CRT, 3982)") != NULL &&
                  strstr(asl, "Name (_HOT, 3932)") != NULL &&
                  strstr(asl, "Name (_PSV, 3732)") != NULL,
                  "T8132 TZ00 emits Apple M4 ADT trips (_PSV=3732/100C, _HOT=3932/120C, _CRT=3982/125C)");
            const char *tz_pos = strstr(asl, "ThermalZone (TZ00)");
            const char *lid_pos = strstr(asl, "Device (LID0)");
            CHECK(tz_pos && lid_pos && tz_pos < lid_pos &&
                  strstr(tz_pos, "Name (_PSL, Package ()") != NULL &&
                  strstr(tz_pos, "Name (_PSL, Package ()") < lid_pos &&
                  strstr(tz_pos, "\\_SB.DIE0.CLU0.CPU0") < lid_pos &&
                  strstr(tz_pos, "\\_SB.DIE0.CLU1.CPU9") < lid_pos,
                  "T8132 TZ00 emits _PSL listing all 10 CPUs (CLU0.CPU0..CLU1.CPU9)");
            const char *cam_pos = strstr(asl, "Device (CAM0)");
            const char *atc_pos = strstr(asl, "Device (ATC0)");
            CHECK(cam_pos && atc_pos && cam_pos < atc_pos &&
                  strstr(cam_pos, "0x000000048E920000") < atc_pos &&
                  strstr(cam_pos, "0x000000048E927FFF") < atc_pos &&
                  strstr(cam_pos, "0x0000000000008000") < atc_pos,
                  "T8132 CAM0 BAR2 spans 0x48E920000..0x48E927FFF (0x8000) covering M4 ISP17 MBOX @ +0x4000");
        }
        /* Multi-cluster profiles (t6041-16c, t6041-14c, t8112-8c) enable _PSD */
        CHECK(asi_profile_find("t6041-16c")->cppc_emit_psd &&
              asi_profile_find("t6041-14c")->cppc_emit_psd &&
              asi_profile_find("t8112-8c")->cppc_emit_psd,
              "Multi-cluster profiles (t6041-16c, t6041-14c, t8112-8c) enable per-cluster _PSD");
    }

    /* TPM2 table + --enable-tpm / --enable-cam toggle checks */
    asi_soc_topology t8112 = *asi_profile_find("t8112-8c");
    int64_t tn = asi_build_tpm2(buf, sizeof buf, &t8112);
    CHECK(tn == 64 && memcmp(buf, "TPM2", 4) == 0 && buf[8] == 4, "TPM2 rev 4 64B header valid");
    CHECK(asi_acpi_checksum(buf, (size_t)tn) == 0, "TPM2 checksum valid");
    CHECK(rd16(buf + 36) == 0 && rd16(buf + 38) == 0, "TPM2 platform_class=0 reserved=0");
    CHECK(rd64(buf + 40) == 0x00000000F4000040ULL, "TPM2 control_area_address == 0xF4000040");
    CHECK(rd32(buf + 48) == 7u, "TPM2 start_method == 7 (CRB)");
    CHECK(asi_build_tpm2(buf, 63, &t8112) == ASI_ACPI_E_SMALL, "TPM2 rejects undersized buffer");
    asi_topology_set_tpm_enabled(&t8112, true);
    asi_topology_set_device_enabled(&t8112, "CAM0", true);
    an = asi_build_dsdt_asl(asl, sizeof asl, &t8112);
    CHECK(an > 0, "T8112 DSDT with TPM0 + CAM0 enabled builds");
    CHECK(strstr(asl, "Name (TPMF, 0x54504D31)") != NULL, "TPM0 enabled sets TPMF=0x54504D31");
    CHECK(strstr(asl, "Name (_HID, \"APC08112\")") != NULL, "T8112 CAM0 _HID is APC08112");
    CHECK(strstr(asl, "Device (ATC0)") != NULL, "T8112 DSDT emits ATC0");
    CHECK(strstr(asl, "Device (ATC1)") != NULL, "T8112 DSDT emits ATC1");
    CHECK(strstr(asl, "0x0000000382A90000") != NULL, "T8112 ATC0 has real atc-phy0 MMIO 0x382A90000");
    CHECK(strstr(asl, "0x0000000502A90000") != NULL, "T8112 ATC1 has real atc-phy1 MMIO 0x502A90000");

    /* T8112 AUD0 6-BAR + 2-IRQ, CAM0 dart-isp, SENR @ 0xF4008000, TZ00, LID0, GED0, AWFL dynamic _STA */
    {
        const asi_soc_topology *t8112_def = asi_profile_find("t8112-8c");
        int64_t tn_def = asi_build_dsdt_asl(asl, sizeof asl, t8112_def);
        CHECK(tn_def > 0, "T8112 default DSDT builds");
        /* SENR OperationRegion & all 15 EL2 sensor fields */
        CHECK(strstr(asl, "OperationRegion (SENR, SystemMemory, 0x00000000F4008000, 0x00000100)") != NULL,
              "T8112 DSDT emits SENR OperationRegion @ 0xF4008000 size 0x100");
        CHECK(strstr(asl, "BLDP,   32,") != NULL && strstr(asl, "BLKB,   32,") != NULL &&
              strstr(asl, "ALSL,   32,") != NULL && strstr(asl, "SCAP,   32,") != NULL &&
              strstr(asl, "LIDC,   32,") != NULL && strstr(asl, "HANG,   32,") != NULL &&
              strstr(asl, "TMPC,   32,") != NULL && strstr(asl, "TMPG,   32,") != NULL &&
              strstr(asl, "TMPB,   32,") != NULL && strstr(asl, "ACON,   32,") != NULL &&
              strstr(asl, "EVTS,   32,") != NULL && strstr(asl, "Offset (0x30),") != NULL &&
              strstr(asl, "AMIC,   32,") != NULL && strstr(asl, "ASTS,   32,") != NULL &&
              strstr(asl, "Offset (0x40),") != NULL && strstr(asl, "FLGL,   32,") != NULL &&
              strstr(asl, "FLGH,   32") != NULL,
              "T8112 SENR defines all 15 DWord fields at exact offsets +0x00..+0x44");
        /* TZ00 ThermalZone with mandatory _TMP safety clamp */
        CHECK(strstr(asl, "ThermalZone (TZ00)") != NULL, "T8112 DSDT emits ThermalZone TZ00");
        CHECK(strstr(asl, "Name (_TZP, 50)") != NULL &&
              strstr(asl, "Name (_CRT, 3832)") != NULL &&
              strstr(asl, "Name (_HOT, 3782)") != NULL &&
              strstr(asl, "Name (_PSV, 3682)") != NULL &&
              strstr(asl, "Name (_TC1, 1)") != NULL &&
              strstr(asl, "Name (_TC2, 2)") != NULL &&
              strstr(asl, "Name (_TSP, 50)") != NULL,
              "TZ00 defines _TZP/_CRT/_HOT/_PSV/_TC1/_TC2/_TSP");
        CHECK(strstr(asl, "If ((Local0 < 2732) || (Local0 > 4032))") != NULL &&
              strstr(asl, "Return (3082)") != NULL,
              "TZ00._TMP implements 2732..4032 (0..130C) safety clamp above _CRT (3832 / 110C)");
        /* LID0, PWRB, ADP0 & GED0 (events 0x01 LID, 0x02 AC, 0x04 THERM_TRIP, 0x08 PWRB) */
        CHECK(strstr(asl, "Device (LID0)") != NULL && strstr(asl, "Name (_HID, \"PNP0C0D\")") != NULL &&
              strstr(asl, "If (\\_SB.LIDC == 1)") != NULL,
              "T8112 DSDT emits LID0 (PNP0C0D) reading LIDC");
        CHECK(strstr(asl, "Device (PWRB)") != NULL && strstr(asl, "Name (_HID, \"PNP0C0C\")") != NULL,
              "T8112 DSDT emits PWRB (PNP0C0C) power button for S0ix wake");
        CHECK(strstr(asl, "Device (ADP0)") != NULL && strstr(asl, "Name (_HID, \"ACPI0003\")") != NULL &&
              strstr(asl, "Method (_PSR, 0, NotSerialized)") != NULL &&
              strstr(asl, "If (\\_SB.ACON != 0)") != NULL,
              "T8112 DSDT emits ADP0 (ACPI0003) reading ACON");
        CHECK(strstr(asl, "Device (GED0)") != NULL && strstr(asl, "Name (_HID, \"ACPI0013\")") != NULL &&
              strstr(asl, "Interrupt (ResourceConsumer, Edge, ActiveHigh, ExclusiveAndWake) { 716 }") != NULL &&
              strstr(asl, "Notify (\\_SB.LID0, 0x80)") != NULL &&
              strstr(asl, "Notify (\\_SB.ADP0, 0x80)") != NULL &&
              strstr(asl, "Notify (\\_SB.SMC0, 0x80)") != NULL &&
              strstr(asl, "Notify (\\_SB.TZ00, 0x80)") != NULL &&
              strstr(asl, "Notify (\\_SB.PWRB, 0x80)") != NULL,
              "T8112 DSDT emits wake-capable GED0 dispatching 0x01 LID0, 0x02 ADP0/SMC0, 0x04 TZ00, 0x08 PWRB");
        /* PEP0 0x80000 E/P-cluster DVFS MMIO, AGX0 SGX+gfx-asc, ATC1 +atc-phy1, UCM0 _UPC/_PLD, XHC0 */
        const char *xhc0_pos = strstr(asl, "Device (XHC0)");
        const char *xhc1_pos = strstr(asl, "Device (XHC1)");
        CHECK(xhc0_pos != NULL && xhc1_pos != NULL && xhc0_pos < xhc1_pos, "T8112 emits XHC0 before XHC1");
        if (xhc0_pos && xhc1_pos) {
            CHECK(strstr(xhc0_pos, "0x0000000382280000") < xhc1_pos &&
                  strstr(xhc0_pos, "{ 740 }") < xhc1_pos &&
                  strstr(xhc0_pos, "\\_SB.AWFL & 0x00200000") < xhc1_pos,
                  "T8112 XHC0 exposes 0x382280000, IRQ 740, gated by AWFL_XHC0 (bit 21, tethered=_STA 0x00)");
        }
        const char *agx0_pos = strstr(asl, "Device (AGX0)");
        const char *aud0_pos_chk = strstr(asl, "Device (AUD0)");
        CHECK(agx0_pos != NULL && aud0_pos_chk != NULL && agx0_pos < aud0_pos_chk, "T8112 emits AGX0 before AUD0");
        if (agx0_pos && aud0_pos_chk) {
            const char *sgx_m = strstr(agx0_pos, "0x0000000204000000");
            const char *asc_m = strstr(agx0_pos, "0x0000000206400000");
            CHECK(sgx_m != NULL && asc_m != NULL && sgx_m < asc_m && asc_m < aud0_pos_chk,
                  "T8112 AGX0 keeps SGX 0x204000000 at BAR0 and adds gfx-asc 0x206400000 at BAR1");
        }
        const char *pep0_pos_chk = strstr(asl, "Device (PEP0)");
        const char *smc0_pos_chk = strstr(asl, "Device (SMC0)");
        if (pep0_pos_chk && smc0_pos_chk) {
            CHECK(strstr(pep0_pos_chk, "0x0000000210E7FFFF") < smc0_pos_chk &&
                  strstr(pep0_pos_chk, "0x0000000211E7FFFF") < smc0_pos_chk &&
                  strstr(pep0_pos_chk, "0x0000000000080000") < smc0_pos_chk,
                  "T8112 PEP0 expands E-cluster and P-cluster MMIO to 0x80000");
        }
        const char *ucm0_pos = strstr(asl, "Device (UCM0)");
        const char *cam0_pos_chk = strstr(asl, "Device (CAM0)");
        if (smc0_pos_chk && ucm0_pos) {
            CHECK(strstr(smc0_pos_chk, "{ 501 }") != NULL &&
                  strstr(smc0_pos_chk, "{ 501 }") < ucm0_pos &&
                  (strstr(smc0_pos_chk, "{ 502 }") == NULL || strstr(smc0_pos_chk, "{ 502 }") > ucm0_pos),
                  "T8112 SMC0 uses I2A recv-not-empty SPI 501 (NOT recv-empty 502)");
        }
        if (ucm0_pos && cam0_pos_chk) {
            CHECK(strstr(ucm0_pos, "Name (_UPC,") < cam0_pos_chk &&
                  strstr(ucm0_pos, "Name (_PLD,") < cam0_pos_chk &&
                  strstr(ucm0_pos, "Device (CON0)") < cam0_pos_chk &&
                  strstr(ucm0_pos, "Device (CON1)") < cam0_pos_chk,
                  "T8112 UCM0 defines _UPC/_PLD and child Type-C connectors CON0 & CON1");
        }
        const char *atc1_pos_chk = strstr(asl, "Device (ATC1)");
        const char *tpm0_pos_chk = strstr(asl, "Device (TPM0)");
        if (atc1_pos_chk && tpm0_pos_chk) {
            CHECK(strstr(atc1_pos_chk, "0x0000000503000000") < tpm0_pos_chk &&
                  strstr(atc1_pos_chk, "0x000000050303FFFF") < tpm0_pos_chk,
                  "T8112 ATC1 adds non-overlapping atc-phy1 core 0x503000000 (size 0x40000)");
        }
        /* Must NOT emit duplicate BAT0 (PNP0C0A) or ACPI0008 */
        CHECK(strstr(asl, "PNP0C0A") == NULL && strstr(asl, "Device (BAT0)") == NULL,
              "DSDT does not emit duplicate BAT0 / PNP0C0A");
        CHECK(strstr(asl, "ACPI0008") == NULL,
              "DSDT does not emit ACPI0008 (ALS owned by AppleInput VHF HID Sensor)");
        /* AUD0 6 BARs + 2 IRQs (760 + 359) */
        const char *aud0_pos = strstr(asl, "Device (AUD0)");
        const char *pep0_pos = strstr(asl, "Device (PEP0)");
        CHECK(aud0_pos != NULL && pep0_pos != NULL && aud0_pos < pep0_pos, "T8112 emits AUD0 before PEP0");
        if (aud0_pos && pep0_pos) {
            CHECK(strstr(aud0_pos, "0x0000000238200000") < pep0_pos &&
                  strstr(aud0_pos, "0x0000000238400000") < pep0_pos &&
                  strstr(aud0_pos, "0x0000000235014000") < pep0_pos &&
                  strstr(aud0_pos, "0x000000023501C000") < pep0_pos &&
                  strstr(aud0_pos, "0x000000024A980000") < pep0_pos &&
                  strstr(aud0_pos, "0x0000000238300000") < pep0_pos,
                  "T8112 AUD0 exposes all 6 BARs including admac-aop-audio (0x24A980000) and mca-switch-dma (0x238300000)");
            CHECK(strstr(aud0_pos, "{ 760 }") < pep0_pos &&
                  strstr(aud0_pos, "{ 359 }") < pep0_pos,
                  "T8112 AUD0 exposes both IRQ 760 (admac-sio) and IRQ 359 (admac-aop-audio)");
            CHECK(strstr(aud0_pos, "\\_SB.AWFL & 0x00040000") < pep0_pos,
                  "T8112 AUD0 _STA dynamically gated on AWFL bit 18 (0x00040000)");
        }
        /* CAM0 BAR0..6 (isp, pmgr, gpio, CISP mbox, 3x DART-ISP T8110) + AWFL gating */
        const char *cam0_pos = strstr(asl, "Device (CAM0)");
        const char *atc0_pos_def = strstr(asl, "Device (ATC0)");
        CHECK(cam0_pos != NULL && atc0_pos_def != NULL && cam0_pos < atc0_pos_def,
              "T8112 emits CAM0 before ATC0");
        if (cam0_pos && atc0_pos_def) {
            CHECK(strstr(cam0_pos, "0x000000022A000000") < atc0_pos_def &&
                  strstr(cam0_pos, "0x000000023B700000") < atc0_pos_def &&
                  strstr(cam0_pos, "0x000000023C260000") < atc0_pos_def &&
                  strstr(cam0_pos, "0x000000022C4C4000") < atc0_pos_def &&
                  strstr(cam0_pos, "0x000000022C4A8000") < atc0_pos_def &&
                  strstr(cam0_pos, "0x000000022C4B4000") < atc0_pos_def &&
                  strstr(cam0_pos, "0x000000022C4BC000") < atc0_pos_def,
                  "T8112 CAM0 exposes BAR0..6: isp, pmgr, gpio, CISP mbox (0x22C4C4000), and 3x dart-isp (0x22C4A8000/B4000/BC000)");
            CHECK(strstr(cam0_pos, "\\_SB.AWFL & 0x00080000") < atc0_pos_def,
                  "T8112 CAM0 _STA dynamically gated on AWFL bit 19 (0x00080000)");
        }
        /* Opt-in MED0 (APM08112 / APPL000E) & ANE0 (APN08112 / APPL8900) gated on AWFL bits 22 & 23 */
        const char *med0_pos = strstr(asl, "Device (MED0)");
        const char *ane0_pos = strstr(asl, "Device (ANE0)");
        const char *tpm0_pos_w32 = strstr(asl, "Device (TPM0)");
        CHECK(med0_pos != NULL && ane0_pos != NULL && tpm0_pos_w32 != NULL &&
              med0_pos < ane0_pos && ane0_pos < tpm0_pos_w32,
              "T8112 emits opt-in MED0 and ANE0 before TPM0");
        if (med0_pos && ane0_pos) {
            CHECK(strstr(med0_pos, "Name (_HID, \"APM08112\")") < ane0_pos &&
                  strstr(med0_pos, "Name (_CID, \"APPL000E\")") < ane0_pos,
                  "T8112 MED0 declares _HID=APM08112 and _CID=APPL000E");
            CHECK(strstr(med0_pos, "0x0000000268000000") < ane0_pos &&
                  strstr(med0_pos, "0x0000000269010000") < ane0_pos &&
                  strstr(med0_pos, "0x0000000269014000") < ane0_pos &&
                  strstr(med0_pos, "0x0000000267100000") < ane0_pos &&
                  strstr(med0_pos, "0x0000000267800000") < ane0_pos &&
                  strstr(med0_pos, "0x0000000267050000") < ane0_pos &&
                  strstr(med0_pos, "0x0000000267030000") < ane0_pos &&
                  strstr(med0_pos, "0x0000000267040000") < ane0_pos &&
                  strstr(med0_pos, "0x0000000265000000") < ane0_pos &&
                  strstr(med0_pos, "0x0000000265004000") < ane0_pos &&
                  strstr(med0_pos, "0x0000000265008000") < ane0_pos &&
                  strstr(med0_pos, "0x000000026500C000") < ane0_pos,
                  "T8112 MED0 exposes non-overlapping AVD0, DART-AVD, AVE0, DART-AVE, and AJP0/1+DARTs");
            CHECK(strstr(med0_pos, "{ 719 }") < ane0_pos &&
                  strstr(med0_pos, "{ 720 }") < ane0_pos &&
                  strstr(med0_pos, "{ 721 }") < ane0_pos,
                  "T8112 MED0 uses non-colliding SPIs 719, 720, 721 (leaving 718 for GFX-ASC)");
            CHECK(strstr(med0_pos, "{ 718 }") == NULL || strstr(med0_pos, "{ 718 }") > ane0_pos,
                  "T8112 MED0 does NOT use reserved GFX-ASC SPI 718");
            CHECK(strstr(med0_pos, "\\_SB.AWFL & 0x00400000") < ane0_pos,
                  "T8112 MED0 _STA dynamically gated on opt-in AWFL bit 22 (0x00400000)");
        }
        if (ane0_pos && tpm0_pos_w32) {
            CHECK(strstr(ane0_pos, "Name (_HID, \"APN08112\")") < tpm0_pos_w32 &&
                  strstr(ane0_pos, "Name (_CID, \"APPL8900\")") < tpm0_pos_w32,
                  "T8112 ANE0 declares _HID=APN08112 and _CID=APPL8900");
            CHECK(strstr(ane0_pos, "0x000000026A000000") < tpm0_pos_w32 &&
                  strstr(ane0_pos, "0x000000026B800000") < tpm0_pos_w32 &&
                  strstr(ane0_pos, "0x000000026B810000") < tpm0_pos_w32 &&
                  strstr(ane0_pos, "0x000000026B820000") < tpm0_pos_w32 &&
                  strstr(ane0_pos, "0x000000026B804000") < tpm0_pos_w32 &&
                  strstr(ane0_pos, "0x000000023B724000") < tpm0_pos_w32,
                  "T8112 ANE0 exposes trimmed /arm-io/ane + 4x /arm-io/dart-ane + aux reg[2]");
            CHECK(strstr(ane0_pos, "{ 722 }") < tpm0_pos_w32,
                  "T8112 ANE0 uses remapped SPI 722 (outside PCIe MSI [512..703])");
            CHECK(strstr(ane0_pos, "\\_SB.AWFL & 0x00800000") < tpm0_pos_w32,
                  "T8112 ANE0 _STA dynamically gated on opt-in AWFL bit 23 (0x00800000)");
        }
        /* Opt-in enablement toggle for MED0 and ANE0 */
        asi_soc_topology t8112_opt = *t8112_def;
        asi_topology_set_device_enabled(&t8112_opt, "MED0", true);
        asi_topology_set_device_enabled(&t8112_opt, "ANE0", true);
        int64_t tn_opt = asi_build_dsdt_asl(asl, sizeof asl, &t8112_opt);
        CHECK(tn_opt > 0, "T8112 opt-in MED0+ANE0 DSDT builds");
        {
            const char *m_pos = strstr(asl, "Device (MED0)");
            const char *a_pos = strstr(asl, "Device (ANE0)");
            const char *t_pos = strstr(asl, "Device (TPM0)");
            CHECK(m_pos && a_pos && t_pos &&
                  strstr(m_pos, "Method (_STA, 0, NotSerialized) { Return (0x0F) }") < a_pos &&
                  strstr(a_pos, "Method (_STA, 0, NotSerialized) { Return (0x0F) }") < t_pos,
                  "Opt-in MED0 and ANE0 enablement emits _STA returning 0x0F");
        }
        /* Restore default T8112 ASL in buffer for subsequent checks */
        tn_def = asi_build_dsdt_asl(asl, sizeof asl, t8112_def);
        CHECK(tn_def > 0, "T8112 default DSDT rebuilds cleanly");
        atc0_pos_def = strstr(asl, "Device (ATC0)");
        /* Dynamic AWFL marker & ATC0 tether protection */
        CHECK(strstr(asl, "Name (AWFL, 0xA5000000)") != NULL,
              "T8112 DSDT emits patchable AWFL marker 0xA5000000");
        CHECK(strstr(asl, "\\_SB.AWFL & 0x00010000") != NULL &&
              strstr(asl, "\\_SB.AWFL & 0x00020000") != NULL &&
              strstr(asl, "\\_SB.AWFL & 0x00100000") != NULL,
              "T8112 DSDT gates AGX0 (bit 16), PEP0/SMC0/UCM0 (bit 17), ATC1 (bit 20) on AWFL");
        if (atc0_pos_def) {
            const char *atc1_pos_def = strstr(asl, "Device (ATC1)");
            CHECK(atc1_pos_def != NULL && atc0_pos_def < atc1_pos_def, "ATC0 precedes ATC1");
            const char *atc0_awfl = strstr(atc0_pos_def, "AWFL");
            CHECK(atc0_awfl == NULL || atc0_awfl > atc1_pos_def,
                  "ATC0 (Port 0 debug tether) is NEVER gated on AWFL");
        }
    }

    /* S0ix (_LPI) + CPPC v3 (_CPC + \_SB._OSC) + DP Alt-Mode (Port 1 ATC1 enabled, Port 0 tether ATC0 stays protected) */
    asi_soc_topology s0ix = *asi_profile_find("t8112-8c");
    CHECK(!s0ix.enable_cppc, "enable_cppc defaults to false");
    asi_topology_set_s0ix_enabled(&s0ix, true);
    asi_topology_set_cppc_enabled(&s0ix, true);
    asi_topology_set_device_enabled(&s0ix, "ATC1", true);
    an = asi_build_dsdt_asl(asl, sizeof asl, &s0ix);
    CHECK(an > 0, "T8112 DSDT with S0ix + CPPC v3 + DP Alt-Mode builds");
    CHECK(strstr(asl, "Name (_LPI, Package ()") != NULL, "S0ix DSDT emits _LPI on CPU devices");
    CHECK(strstr(asl, "0x0000000000000001") != NULL, "S0ix _LPI emits State 0 PSCI standby 0x00000001");
    CHECK(strstr(asl, "0x0000000000000002") != NULL, "S0ix _LPI emits State 1 PSCI CYC_OVRD core retention 0x00000002 (StateType=0)");
    CHECK(strstr(asl, "0x0000000000010001") == NULL, "S0ix _LPI no longer uses legacy StateType=1 power-down 0x00010001");
    CHECK(strstr(asl, "\"WFI Standby\"") != NULL, "S0ix _LPI emits WFI Standby state name");
    CHECK(strstr(asl, "\"Core Retention\"") != NULL, "S0ix _LPI emits Core Retention state name");
    const char *lpi2_pos = strstr(asl, "100,\n                            40,\n                            1,\n                            0,");
    CHECK(lpi2_pos != NULL, "S0ix _LPI State 1 (PSCI StateType=0 Core Retention) sets MinRes=100, WakeLat=40, ArchContextLost=0");
    /* CPPC v3 \_SB._OSC + patchable CPPF marker + per-CPU _CPC Rev 3 (0xF4009000 + uid * 0x40) + _PSD */
    CHECK(strstr(asl, "Name (CPPF, 0x43505031)") != NULL, "CPPC DSDT emits patchable CPPF=0x43505031");
    CHECK(strstr(asl, "0811B06E-4A27-44F9-8D60-3CBBC22E7B48") != NULL, "DSDT emits Platform-Wide \\_SB._OSC UUID");
    CHECK(strstr(asl, "CDW1 &= 0xFFFFFFE1") != NULL &&
          strstr(asl, "CDW2 &= 0xFFFFFEFF") != NULL &&
          strstr(asl, "If (CPPF != 0x43505031)") != NULL &&
          strstr(asl, "CDW2 &= 0xFFFFAF9F") != NULL &&
          strstr(asl, "CreateDWordField (Arg3, 8, CDW3)") != NULL &&
          strstr(asl, "CDW3 = 0") != NULL,
          "\\_SB._OSC clears status bits 1..4, preserves PC-LPI+CPPC (0xFFFFFEFF), gates CPPC on CPPF, and zeroes CDW3");
    {
        const char *cpu0_pos = strstr(asl, "Device (CPU0)");
        const char *cpu1_pos = strstr(asl, "Device (CPU1)");
        const char *cpu4_pos = strstr(asl, "Device (CPU4)");
        const char *cpu7_pos = strstr(asl, "Device (CPU7)");
        const char *com0_pos = strstr(asl, "Device (COM0)");
        CHECK(cpu0_pos && cpu1_pos && cpu4_pos && cpu7_pos && com0_pos, "All CPU0..CPU7 present before COM0");
        if (cpu0_pos && cpu1_pos && cpu4_pos && cpu7_pos && com0_pos) {
            CHECK(strstr(cpu0_pos, "Name (_CPC, Package ()") < cpu1_pos &&
                  strstr(cpu0_pos, "0x00000000F4009000, 0x03") < cpu1_pos &&
                  strstr(cpu0_pos, "0x00000000F4009008, 0x04") < cpu1_pos &&
                  strstr(cpu0_pos, "0x00000000F4009010, 0x04") < cpu1_pos &&
                  strstr(cpu0_pos, "0x00000000F4009018") == NULL &&
                  strstr(cpu0_pos, "0x00000000F4009028, 0x03") < cpu1_pos &&
                  strstr(cpu0_pos, "0x00000000F400902C, 0x03") < cpu1_pos &&
                  strstr(cpu0_pos, "0x00000000F4009030, 0x03") < cpu1_pos &&
                  strstr(cpu0_pos, "0x00000000F4009034, 0x03") < cpu1_pos &&
                  strstr(cpu0_pos, "Name (_PSD, Package (0x01)") < cpu1_pos,
                  "T8112 CPU0 _CPC maps all 7 EL2 CPPC v3 registers with _CPC[6] NULL & per-cluster _PSD");
            CHECK(strstr(cpu1_pos, "0x00000000F4009040, 0x03") < cpu4_pos,
                  "T8112 CPU1 _CPC uses 0x40-byte stride (0xF4009040)");
            CHECK(strstr(cpu4_pos, "3492,") < cpu7_pos &&
                  strstr(cpu4_pos, "0x00000000F4009100, 0x03") < cpu7_pos &&
                  strstr(cpu4_pos, "0x00000000F4009108, 0x04") < cpu7_pos &&
                  strstr(cpu4_pos, "0x00000000F4009110, 0x04") < cpu7_pos &&
                  strstr(cpu4_pos, "0x00000000F4009118") == NULL,
                  "T8112 CPU4 (P-core) _CPC declares HighestPerf=3492 with _CPC[6] NULL");
            CHECK(strstr(cpu7_pos, "0x00000000F40091C0, 0x03") < com0_pos &&
                  strstr(cpu7_pos, "0x00000000F40091D8") == NULL &&
                  strstr(cpu7_pos, "0x00000000F40091F4, 0x03") < com0_pos,
                  "T8112 CPU7 (P-core) _CPC maps Desired=0xF40091C0 & PerfLimited=0xF40091F4 with _CPC[6] NULL");
        }
    }
    const char *atc0_pos = strstr(asl, "Device (ATC0)");
    const char *atc1_pos = strstr(asl, "Device (ATC1)");
    CHECK(atc0_pos != NULL && atc1_pos != NULL && atc0_pos < atc1_pos,
          "DSDT emits ATC0 before ATC1");
    if (atc0_pos && atc1_pos) {
        const char *atc0_sta = strstr(atc0_pos, "Return (0x00)");
        CHECK(atc0_sta != NULL && atc0_sta < atc1_pos,
              "DP Alt-Mode safe default keeps Port 0 tether ATC0 _STA = 0x00");
        CHECK(strstr(atc1_pos, "Return (0x0F)") != NULL,
              "DP Alt-Mode enabled sets Port 1 ATC1 _STA = 0x0F");
    }

    /* MCFG single & invalid checks */
    int64_t cn = asi_build_mcfg(buf, sizeof buf, &dyn);
    CHECK(cn == 60 && asi_acpi_checksum(buf, (size_t)cn) == 0, "MCFG 1 entry == 60 bytes");
    CHECK(rd64(buf + 44) == 0x1CB0000000ULL, "MCFG ECAM == 0x1CB0000000");

    dyn.pcie[0].bus_min = 5;
    dyn.pcie[0].bus_max = 4;
    CHECK(asi_build_mcfg(buf, sizeof buf, &dyn) == ASI_ACPI_E_INVAL,
          "MCFG rejects bus_min > bus_max");

    /* DBG2 PL011 check on qemu-m4max */
    const asi_soc_topology *q = asi_profile_find("qemu-m4max");
    int64_t dn = asi_build_dbg2(buf, sizeof buf, q);
    CHECK(dn > 0 && asi_acpi_checksum(buf, (size_t)dn) == 0, "DBG2 builds for qemu-m4max");
    CHECK(rd16(buf + 44 + 14) == ASI_DBG2_SUBTYPE_PL011, "qemu-m4max DBG2 subtype is PL011");
    CHECK(rd64(buf + 44 + 22 + 4) == 0x09000000ULL, "qemu-m4max DBG2 GAS base == 0x09000000");

    /* SPCR + PL011 DBG2 for Wave 1 EL2 VUART0 @ 0xF400C000 (SPI 717) */
    {
        CHECK(ASI_PLAT_VUART0_SPI == 717u, "ASI_PLAT_VUART0_SPI == 717");
        CHECK(ASI_VUART0_BASE == 0xF400C000ULL, "ASI_VUART0_BASE == 0xF400C000");
        CHECK(SENR_CAP_VUART_PL011 == (1u << 8), "SENR_CAP_VUART_PL011 == BIT(8)");
        CHECK(SENR_CAP_STANDALONE_XHC0 == (1u << 9), "SENR_CAP_STANDALONE_XHC0 == BIT(9)");
        CHECK(SENR_CAP_XHC0_LIVE == (1u << 10), "SENR_CAP_XHC0_LIVE == BIT(10)");
        CHECK(SENR_CAP_XHC1_LIVE == (1u << 12), "SENR_CAP_XHC1_LIVE == BIT(12) (0x1000)");
        CHECK(ASI_ACPI_AWFL_XHC1 == (1u << 15), "ASI_ACPI_AWFL_XHC1 == BIT(15) (0x8000)");
        CHECK((ASI_ACPI_AWFL_ALL_OPTIN & ASI_ACPI_AWFL_XHC1) == 0u,
              "ASI_ACPI_AWFL_XHC1 is excluded from NVRAM/FLGL opt-in mask");
        CHECK(ASI_ACPI_AWFL_PATCH_MASK == (ASI_ACPI_AWFL_ALL_OPTIN | ASI_ACPI_AWFL_XHC1),
              "ASI_ACPI_AWFL_PATCH_MASK covers both opt-in [23:16] and XHC1 bit 15");
        CHECK(ASI_ACPI_AWFL_XHC0 == (1u << 21), "ASI_ACPI_AWFL_XHC0 == BIT(21)");
        CHECK(ASI_ACPI_AWFL_MEDIA == (1u << 22), "ASI_ACPI_AWFL_MEDIA == BIT(22)");
        CHECK(ASI_ACPI_AWFL_ANE == (1u << 23), "ASI_ACPI_AWFL_ANE == BIT(23)");

        /* Stage-2 AWFL interlock tests for XHC0 / XHC1 / EXT_DP / NVRAM lockout */
        {
            uint32_t req = 0u;
            /* Live Mac16,13 tethered on Port 1: XHC0_LIVE=1, XHC1_LIVE=0, EXT_DP=0 */
            uint32_t awfl_tether1 = asi_acpi_resolve_el2_awfl(0x01CF13BFu, 0x424C0DDBu, 0u, &req);
            CHECK((awfl_tether1 & ASI_ACPI_AWFL_XHC0) != 0u &&
                  (awfl_tether1 & ASI_ACPI_AWFL_XHC1) == 0u &&
                  (awfl_tether1 & ASI_ACPI_AWFL_EXT_DP) == 0u &&
                  (awfl_tether1 & ASI_ACPI_AWFL_ANE) != 0u &&
                  (awfl_tether1 & ASI_ACPI_AWFL_MEDIA) != 0u,
                  "Mac16,13 Port-1 tether: XHC0=1, XHC1=0 (protected), EXT_DP=0, ANE/MEDIA=1");
            /* Untethered standalone: XHC0_LIVE=1 and XHC1_LIVE=1 (SCAP bit 12) */
            uint32_t awfl_free = asi_acpi_resolve_el2_awfl(0x01CF1BBFu, 0x424C1EDBu, 0u, &req);
            CHECK((awfl_free & ASI_ACPI_AWFL_XHC0) != 0u &&
                  (awfl_free & ASI_ACPI_AWFL_XHC1) != 0u,
                  "Mac16,13 standalone untethered: BOTH XHC0 (bit 21) and XHC1 (bit 15) enabled");
            /* Tethered on Port 0, Port 1 free: XHC0_LIVE=0, XHC1_LIVE=1 */
            uint32_t awfl_tether0 = asi_acpi_resolve_el2_awfl(ASI_EL2_FLGL_XHCI,
                                                              0x424C0000u | SENR_CAP_VUART_PL011 | SENR_CAP_XHC1_LIVE,
                                                              0u, &req);
            CHECK(awfl_tether0 == ASI_ACPI_AWFL_XHC1,
                  "Port-0 tether with SCAP_XHC1_LIVE: XHC0=0, XHC1=0x8000");
            /* FLGL_XHCI=0 blocks XHC1 even if SCAP bit 12 is set */
            CHECK((asi_acpi_resolve_el2_awfl(0u, 0x424C0000u | SENR_CAP_XHC1_LIVE, 0xFFFFFFFFu, &req) &
                   (ASI_ACPI_AWFL_XHC0 | ASI_ACPI_AWFL_XHC1)) == 0u,
                  "Stage-2 FLGL_XHCI=0 and NVRAM 0xFFFFFFFF can NEVER enable XHC0 or XHC1");
            /* NVRAM cannot force XHC1 when Port 1 is tethered (SCAP bit 12 = 0) */
            CHECK((asi_acpi_resolve_el2_awfl(0x01CF13BFu, 0x424C0DDBu, 0xFFFFFFFFu, &req) &
                   (ASI_ACPI_AWFL_XHC1 | ASI_ACPI_AWFL_EXT_DP)) == 0u,
                  "NVRAM 0xFFFFFFFF cannot bypass Port-1 XHC1 tether lockout or Stage-2 EXT_DP=0");
        }
        CHECK(ASI_GIC_PLAT_GFX_ASC_SPI == 718u, "ASI_GIC_PLAT_GFX_ASC_SPI == 718");
        CHECK(ASI_GIC_PLAT_AVD0_SPI == 719u, "ASI_GIC_PLAT_AVD0_SPI == 719");
        CHECK(ASI_GIC_PLAT_AVE0_SPI == 720u, "ASI_GIC_PLAT_AVE0_SPI == 720");
        CHECK(ASI_GIC_PLAT_AJP0_SPI == 721u, "ASI_GIC_PLAT_AJP0_SPI == 721");
        CHECK(ASI_GIC_PLAT_ANE0_SPI == 722u, "ASI_GIC_PLAT_ANE0_SPI == 722");

        asi_soc_topology vu = *asi_profile_find("t8112-8c");
        asi_topology_set_vuart_pl011(&vu);
        int64_t sn = asi_build_spcr(buf, sizeof buf, &vu);
        CHECK(sn == 80, "SPCR rev 2 is 80 bytes");
        CHECK(memcmp(buf, "SPCR", 4) == 0 && buf[8] == 2, "SPCR signature & rev 2 valid");
        CHECK(asi_acpi_checksum(buf, (size_t)sn) == 0, "SPCR checksum valid");
        CHECK(buf[36] == ASI_SPCR_IFACE_PL011, "SPCR interface type is 0x03 (ARM PL011)");
        CHECK(buf[40] == 0 && buf[41] == 32 && buf[42] == 0 && buf[43] == 3,
              "SPCR GAS is 32-bit DWORD SystemMemory");
        CHECK(rd64(buf + 44) == 0xF400C000ULL, "SPCR GAS base == 0xF400C000");
        CHECK(buf[52] == ASI_SPCR_INT_ARMH_GIC && buf[53] == 0, "SPCR uses ARMH GIC interrupt (IRQ=0)");
        CHECK(rd32(buf + 54) == 717u, "SPCR GSIV == 717");
        CHECK(buf[58] == 7u && buf[59] == 0u && buf[60] == 1u && buf[61] == 0u && buf[62] == 1u,
              "SPCR is 115200 8N1 no-flow VT100+");
        CHECK(rd16(buf + 64) == 0xFFFFu && rd16(buf + 66) == 0xFFFFu,
              "SPCR marks non-PCI device (0xFFFF/0xFFFF)");
        CHECK(asi_build_spcr(buf, 79, &vu) == ASI_ACPI_E_SMALL, "SPCR rejects undersized buffer");

        int64_t vdn = asi_build_dbg2(buf, sizeof buf, &vu);
        CHECK(vdn > 44 && asi_acpi_checksum(buf, (size_t)vdn) == 0, "VUART DBG2 builds & checksums");
        CHECK(rd16(buf + 44 + 14) == ASI_DBG2_SUBTYPE_PL011, "VUART DBG2 subtype is PL011 (0x0003)");
        CHECK(rd64(buf + 44 + 22 + 4) == 0xF400C000ULL, "VUART DBG2 GAS base == 0xF400C000");
        CHECK(rd32(buf + 44 + 34) == ASI_VUART0_SIZE, "VUART DBG2 address size == 0x1000");
    }

    /* DSDT rejects invalid mmio32_host < mmio32_bus */
    asi_soc_topology bad_pci = *asi_profile_find("t6041-16c");
    bad_pci.pcie[0].mmio32_host = 0x10000000ULL;
    bad_pci.pcie[0].mmio32_bus  = 0x80000000ULL;
    CHECK(asi_build_dsdt_asl(asl, sizeof asl, &bad_pci) == ASI_ACPI_E_INVAL,
          "DSDT rejects negative PCIe _TRA (host < bus)");
    CHECK(asi_build_dsdt_asl(asl, 64, q) == ASI_ACPI_E_SMALL,
          "DSDT rejects undersized ASL buffer");
}

static void test_all_builtin_profiles(void)
{
    uint8_t buf[16384];
    static char asl[131072];
    CHECK(asi_profile_count() == 7, "7 built-in profiles registered");

    for (size_t i = 0; i < asi_profile_count(); i++) {
        const asi_soc_topology *p = asi_profile_at(i);
        CHECK(p != NULL && p->name != NULL, "Profile entry valid");
        CHECK(asi_profile_find(p->name) == p, "Profile lookup by name works");

        int64_t n;
        n = asi_build_madt(buf, sizeof buf, p);
        CHECK(n > 0 && asi_acpi_checksum(buf, (size_t)n) == 0, "Profile MADT ok");
        n = asi_build_pptt(buf, sizeof buf, p);
        CHECK(n > 0 && asi_acpi_checksum(buf, (size_t)n) == 0, "Profile PPTT ok");
        n = asi_build_gtdt(buf, sizeof buf, p);
        CHECK(n == 104 && asi_acpi_checksum(buf, (size_t)n) == 0, "Profile GTDT ok");
        n = asi_build_fadt(buf, sizeof buf, p);
        CHECK(n == 276 && asi_acpi_checksum(buf, (size_t)n) == 0, "Profile FADT ok");
        n = asi_build_mcfg(buf, sizeof buf, p);
        CHECK(n >= 60 && asi_acpi_checksum(buf, (size_t)n) == 0, "Profile MCFG ok");
        n = asi_build_dbg2(buf, sizeof buf, p);
        CHECK(n > 44 && asi_acpi_checksum(buf, (size_t)n) == 0, "Profile DBG2 ok");
        n = asi_build_tpm2(buf, sizeof buf, p);
        CHECK(n == 64 && asi_acpi_checksum(buf, (size_t)n) == 0, "Profile TPM2 ok");
        n = asi_build_dsdt_asl(asl, sizeof asl, p);
        CHECK(n > 0, "Profile DSDT ASL ok");
    }
}

static void test_no_mmio_overlaps_all_profiles(void)
{
    typedef struct {
        uint64_t    base;
        uint64_t    end;
        const char *owner;
    } mmio_span;

    for (size_t i = 0; i < asi_profile_count(); i++) {
        const asi_soc_topology *p = asi_profile_at(i);
        mmio_span spans[128];
        size_t nspans = 0;

        uint64_t gicd = 0, gicr = 0;
        asi_acpi_resolve_gicv3_window(p->vaddr_bits, &gicd, &gicr);
        if (p->gicd_override) gicd = p->gicd_override;
        if (p->gicr_override) gicr = p->gicr_override;
        uint32_t ncpus = asi_topology_cpu_count(p);
        uint32_t stride = p->gicr_stride ? p->gicr_stride : ASI_GICR_STRIDE_DEFAULT;

        spans[nspans++] = (mmio_span){ gicd, gicd + 0x10000ULL - 1ULL, "GICD" };
        spans[nspans++] = (mmio_span){ gicr, gicr + (uint64_t)ncpus * stride - 1ULL, "GICR" };
        if (p->msi_doorbell)
            spans[nspans++] = (mmio_span){ p->msi_doorbell, p->msi_doorbell + 0x1000ULL - 1ULL, "MSI" };

        if (p->has_uart && p->uart.size)
            spans[nspans++] = (mmio_span){ p->uart.base, p->uart.base + p->uart.size - 1ULL, "COM0" };

        for (uint32_t k = 0; k < p->npcie; k++) {
            const asi_pcie_desc *pc = &p->pcie[k];
            spans[nspans++] = (mmio_span){ pc->ecam_base, pc->ecam_base + pc->ecam_size - 1ULL, "PCI_ECAM" };
            if (pc->mmio32_size)
                spans[nspans++] = (mmio_span){ pc->mmio32_host, pc->mmio32_host + pc->mmio32_size - 1ULL, "PCI_MMIO32" };
            if (pc->mmio64_size)
                spans[nspans++] = (mmio_span){ pc->mmio64_base, pc->mmio64_base + pc->mmio64_size - 1ULL, "PCI_MMIO64" };
        }

        for (uint32_t s = 0; s < p->nstubs && s < ASI_ACPI_MAX_STUBS; s++) {
            const asi_device_stub *st = &p->stubs[s];
            const uint64_t bases[7] = {
                st->mmio_base, st->mmio2_base, st->mmio3_base,
                st->mmio4_base, st->mmio5_base, st->mmio6_base,
                st->mmio7_base
            };
            const uint64_t sizes[7] = {
                st->mmio_size, st->mmio2_size, st->mmio3_size,
                st->mmio4_size, st->mmio5_size, st->mmio6_size,
                st->mmio7_size
            };
            for (int r = 0; r < 7; r++) {
                if (sizes[r] > 0) {
                    CHECK(bases[r] <= UINT64_MAX - sizes[r], "Stub MMIO does not overflow 64-bit");
                    spans[nspans++] = (mmio_span){ bases[r], bases[r] + sizes[r] - 1ULL, st->name };
                }
            }
        }

        if (p->media.present) {
            for (uint32_t r = 0; r < p->media.nbars && r < ASI_ACPI_MAX_ACCEL_BARS; r++) {
                if (p->media.bars[r].size > 0) {
                    CHECK(p->media.bars[r].base <= UINT64_MAX - p->media.bars[r].size,
                          "MED0 MMIO does not overflow 64-bit");
                    spans[nspans++] = (mmio_span){
                        p->media.bars[r].base,
                        p->media.bars[r].base + p->media.bars[r].size - 1ULL,
                        p->media.name ? p->media.name : "MED0"
                    };
                }
            }
        }

        if (p->ane.present) {
            for (uint32_t r = 0; r < p->ane.nbars && r < ASI_ACPI_MAX_ACCEL_BARS; r++) {
                if (p->ane.bars[r].size > 0) {
                    CHECK(p->ane.bars[r].base <= UINT64_MAX - p->ane.bars[r].size,
                          "ANE0 MMIO does not overflow 64-bit");
                    spans[nspans++] = (mmio_span){
                        p->ane.bars[r].base,
                        p->ane.bars[r].base + p->ane.bars[r].size - 1ULL,
                        p->ane.name ? p->ane.name : "ANE0"
                    };
                }
            }
        }

        if (p->tpm.present) {
            uint64_t tbase = p->tpm.base ? p->tpm.base : ASI_TPM2_DEFAULT_BASE;
            uint64_t tsize = p->tpm.size ? p->tpm.size : ASI_TPM2_DEFAULT_SIZE;
            spans[nspans++] = (mmio_span){ tbase, tbase + tsize - 1ULL, "TPM0" };
        }

        if (p->el2_sensor.present) {
            uint64_t sbase = p->el2_sensor.base ? p->el2_sensor.base : ASI_EL2_SENSOR_MMIO_BASE;
            uint64_t ssize = p->el2_sensor.size ? p->el2_sensor.size : ASI_EL2_SENSOR_MMIO_SIZE;
            spans[nspans++] = (mmio_span){ sbase, sbase + ssize - 1ULL, "SENR" };
            spans[nspans++] = (mmio_span){ ASI_VUART0_BASE, ASI_VUART0_BASE + 0x4000ULL - 1ULL, "VUART0" };
        }

        for (size_t a = 0; a < nspans; a++) {
            for (size_t b = a + 1; b < nspans; b++) {
                bool overlap = (spans[a].base <= spans[b].end) && (spans[b].base <= spans[a].end);
                if (overlap) {
                    fprintf(stderr, "OVERLAP in %s: %s [0x%llx..0x%llx] <-> %s [0x%llx..0x%llx]\n",
                            p->name, spans[a].owner,
                            (unsigned long long)spans[a].base, (unsigned long long)spans[a].end,
                            spans[b].owner,
                            (unsigned long long)spans[b].base, (unsigned long long)spans[b].end);
                }
                CHECK(!overlap, "Profile has zero cross-device and intra-device MMIO overlaps");
            }
        }
    }
}

static void test_no_irq_msi_collisions_all_profiles(void)
{
    typedef struct {
        uint32_t    irq;
        const char *owner;
    } irq_entry;

    CHECK(ASI_GIC_PLAT_AGX0_SPI == 714u, "ASI_GIC_PLAT_AGX0_SPI == 714");
    CHECK(ASI_GIC_PLAT_CAM0_SPI == 715u, "ASI_GIC_PLAT_CAM0_SPI == 715");
    CHECK(ASI_GIC_PLAT_GED0_SPI == 716u, "ASI_GIC_PLAT_GED0_SPI == 716");
    CHECK(ASI_PLAT_VUART0_SPI == 717u, "ASI_PLAT_VUART0_SPI == 717");
    CHECK(ASI_GIC_PLAT_XHCI0_SPI == 740u, "ASI_GIC_PLAT_XHCI0_SPI == 740");

    for (size_t i = 0; i < asi_profile_count(); i++) {
        const asi_soc_topology *p = asi_profile_at(i);
        irq_entry irqs[ASI_ACPI_MAX_STUBS * 2u + ASI_ACPI_MAX_ACCEL_IRQS * 2u + 8u];
        size_t nirqs = 0;

        bool has_msi = (p->msi_doorbell != 0ULL && p->msi_spi_count > 0u);
        uint32_t msi_lo = p->msi_spi_base;
        uint32_t msi_hi = (uint32_t)p->msi_spi_base + (uint32_t)p->msi_spi_count - 1u;

        if (p->has_uart && p->uart.irq != 0u)
            irqs[nirqs++] = (irq_entry){ p->uart.irq, "COM0" };

        if (p->el2_sensor.present) {
            uint32_t ged_irq = p->el2_sensor.ged_irq ? p->el2_sensor.ged_irq
                                                     : ASI_GIC_PLAT_GED0_SPI;
            irqs[nirqs++] = (irq_entry){ ged_irq, "GED0" };
            irqs[nirqs++] = (irq_entry){ ASI_PLAT_VUART0_SPI, "VUART0" };
            if (strcmp(p->name, "t8112-8c") == 0) {
                /* SPI 718 is reserved by T8112 GFX-ASC WDDM mailbox and must never collide */
                irqs[nirqs++] = (irq_entry){ ASI_GIC_PLAT_GFX_ASC_SPI, "GFX_ASC_RESERVED" };
            }
        }

        if (p->media.present) {
            for (uint32_t r = 0; r < p->media.nirqs && r < ASI_ACPI_MAX_ACCEL_IRQS; r++) {
                if (p->media.irqs[r] != 0u)
                    irqs[nirqs++] = (irq_entry){ p->media.irqs[r], p->media.name ? p->media.name : "MED0" };
            }
        }

        if (p->ane.present) {
            for (uint32_t r = 0; r < p->ane.nirqs && r < ASI_ACPI_MAX_ACCEL_IRQS; r++) {
                if (p->ane.irqs[r] != 0u)
                    irqs[nirqs++] = (irq_entry){ p->ane.irqs[r], p->ane.name ? p->ane.name : "ANE0" };
            }
        }

        /* Inspect ALL stubs regardless of enabled/_STA state (enabled AND disabled). */
        for (uint32_t s = 0; s < p->nstubs && s < ASI_ACPI_MAX_STUBS; s++) {
            const asi_device_stub *st = &p->stubs[s];
            if (st->irq != 0u)
                irqs[nirqs++] = (irq_entry){ st->irq, st->name ? st->name : "STUB" };
            if (st->irq2 != 0u)
                irqs[nirqs++] = (irq_entry){ st->irq2, st->name ? st->name : "STUB" };

            if (strcmp(p->name, "t8112-8c") == 0 && st->name && strcmp(st->name, "AGX0") == 0) {
                CHECK(st->irq == ASI_GIC_PLAT_AGX0_SPI,
                      "t8112-8c AGX0 IRQ remapped to ASI_GIC_PLAT_AGX0_SPI (714)");
            }
            if (strcmp(p->name, "t8112-8c") == 0 && st->name && strcmp(st->name, "SMC0") == 0) {
                CHECK(st->irq == 501u,
                      "t8112-8c SMC0 uses I2A recv-not-empty SPI 501 (NOT recv-empty 502)");
            }
            if (strcmp(p->name, "t8132-10c") == 0 && st->name) {
                if (strcmp(st->name, "ANS0") == 0) {
                    CHECK(st->irq == ASI_GIC_PLAT_ANS0_SPI,
                          "t8132-10c ANS0 IRQ remapped to ASI_GIC_PLAT_ANS0_SPI (712)");
                } else if (strcmp(st->name, "AGX0") == 0) {
                    CHECK(st->irq == ASI_GIC_PLAT_AGX0_SPI,
                          "t8132-10c AGX0 IRQ remapped to ASI_GIC_PLAT_AGX0_SPI (714)");
                    CHECK(st->irq2 == ASI_GIC_PLAT_GFX_ASC_SPI,
                          "t8132-10c AGX0 secondary IRQ exposes GFX-ASC ASI_GIC_PLAT_GFX_ASC_SPI (718)");
                } else if (strcmp(st->name, "CAM0") == 0) {
                    CHECK(st->irq == ASI_GIC_PLAT_CAM0_SPI,
                          "t8132-10c CAM0 IRQ remapped to ASI_GIC_PLAT_CAM0_SPI (715)");
                } else if (strcmp(st->name, "AINP") == 0) {
                    CHECK(st->irq == ASI_GIC_PLAT_AINP_SPI,
                          "t8132-10c AINP IRQ remapped to ASI_GIC_PLAT_AINP_SPI (723)");
                } else if (strcmp(st->name, "SMC0") == 0) {
                    CHECK(st->irq == ASI_GIC_PLAT_SMC0_SPI,
                          "t8132-10c SMC0 IRQ remapped to ASI_GIC_PLAT_SMC0_SPI (725)");
                }
            }
            if ((strcmp(p->name, "t6041-16c") == 0 || strcmp(p->name, "t6041-14c") == 0) &&
                st->name && strcmp(st->name, "SMC0") == 0) {
                CHECK(st->irq == 999u,
                      "t6041 SMC0 uses I2A recv-not-empty SPI 999 (NOT legacy 996)");
            }
            if ((strcmp(p->name, "t6041-16c") == 0 || strcmp(p->name, "t6041-14c") == 0) &&
                st->name && strcmp(st->name, "CAM0") == 0) {
                CHECK(st->irq == ASI_GIC_PLAT_CAM0_SPI,
                      "t6041 CAM0 IRQ remapped to ASI_GIC_PLAT_CAM0_SPI (715)");
            }
        }

        for (size_t a = 0; a < nirqs; a++) {
            if (has_msi) {
                bool collides = (irqs[a].irq >= msi_lo && irqs[a].irq <= msi_hi);
                if (collides) {
                    fprintf(stderr,
                            "IRQ-MSI COLLISION in %s: %s IRQ %u overlaps PCIe MSI frame [%u..%u]\n",
                            p->name, irqs[a].owner, irqs[a].irq, msi_lo, msi_hi);
                }
                CHECK(!collides,
                      "Platform device IRQ (enabled or disabled) does not collide with PCIe MSI frame");
            }
            for (size_t b = a + 1; b < nirqs; b++) {
                bool dup = (irqs[a].irq == irqs[b].irq);
                if (dup) {
                    fprintf(stderr, "DUPLICATE IRQ in %s: %s and %s share IRQ %u\n",
                            p->name, irqs[a].owner, irqs[b].owner, irqs[a].irq);
                }
                CHECK(!dup, "Profile platform device IRQs are unique");
            }
        }
    }
}

int main(void)
{
    test_gicv3_window_selection();
    test_madt_invariants_and_errors();
    test_pptt_caches_and_hierarchy();
    test_gtdt_and_fadt_variants();
    test_mcfg_dbg2_and_dynamic_sku();
    test_all_builtin_profiles();
    test_no_mmio_overlaps_all_profiles();
    test_no_irq_msi_collisions_all_profiles();

    printf("C unit tests: %d assertions, %d failed\n", tests_run, tests_failed);
    return tests_failed ? 1 : 0;
}
