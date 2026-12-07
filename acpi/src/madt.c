/* SPDX-License-Identifier: MIT
 *
 * madt.c — Dynamic MADT rev 6 generator (ACPI 6.5 sec. 5.2.12).
 *
 * Emits GICC (0x0B, 82B), GICD (0x0C, 24B), GICR (0x0E, 16B), and optional
 * GIC MSI Frame (0x0D, 24B) dynamically from an asi_soc_topology struct.
 */
#include "internal.h"

static size_t put_gicd(uint8_t *buf, size_t off, uint64_t gicd_base)
{
    asi_acpi_gicd d;
    asi_memset(&d, 0, sizeof d);
    d.type                  = ASI_MADT_TYPE_GICD;
    d.length                = (uint8_t)sizeof d;
    d.gic_id                = 0;
    d.physical_base_address = gicd_base;
    d.system_vector_base    = 0;
    d.gic_version           = 3;
    asi_memcpy(buf + off, &d, sizeof d);
    return off + sizeof d;
}

int64_t asi_build_madt(uint8_t *buf, size_t cap, const asi_soc_topology *topo)
{
    if (!buf || !topo)
        return ASI_ACPI_E_INVAL;

    asi_cpu_desc cpus[ASI_ACPI_MAX_CPUS];
    int64_t n = asi_topology_expand_cpus(topo, cpus, ASI_ACPI_MAX_CPUS);
    if (n <= 0)
        return (n < 0) ? n : ASI_ACPI_E_INVAL;
    uint32_t ncpus = (uint32_t)n;

    if (topo->boot_cpu_index >= ncpus)
        return ASI_ACPI_E_INVAL;

    /* Validate MSI window architectural limits if MSI frame is enabled. */
    if (topo->msi_doorbell != 0) {
        if (topo->msi_spi_count == 0)
            return ASI_ACPI_E_INVAL;
        if (topo->msi_spi_base < ASI_GIC_FIRST_SPI)
            return ASI_ACPI_E_INVAL;
        uint32_t last_spi = (uint32_t)topo->msi_spi_base +
                            (uint32_t)topo->msi_spi_count - 1u;
        if (last_spi > ASI_GIC_LAST_SPI)
            return ASI_ACPI_E_INVAL;
    }

    uint64_t gicd_base = 0;
    uint64_t gicr_base = 0;
    asi_acpi_resolve_gicv3_window(topo->vaddr_bits, &gicd_base, &gicr_base);
    if (topo->gicd_override != 0)
        gicd_base = topo->gicd_override;
    if (topo->gicr_override != 0)
        gicr_base = topo->gicr_override;

    uint32_t stride = topo->gicr_stride ? topo->gicr_stride : ASI_GICR_STRIDE_DEFAULT;
    /* Guard against overflow in discovery_range_length. */
    if (stride > (0xFFFFFFFFu / ncpus))
        return ASI_ACPI_E_INVAL;
    uint32_t gicr_length = stride * ncpus;

    size_t total = sizeof(asi_acpi_madt_header) +
                   (size_t)ncpus * sizeof(asi_acpi_gicc) +
                   sizeof(asi_acpi_gicd) +
                   sizeof(asi_acpi_gicr) +
                   (topo->msi_doorbell ? sizeof(asi_acpi_gic_msi) : 0u);
    if (total > cap)
        return ASI_ACPI_E_SMALL;

    asi_memset(buf, 0, total);
    size_t off = sizeof(asi_acpi_madt_header);

    if (topo->gicd_first)
        off = put_gicd(buf, off, gicd_base);

    for (uint32_t k = 0; k < ncpus; k++) {
        uint32_t i = (k == 0) ? topo->boot_cpu_index
                              : ((k - 1u < topo->boot_cpu_index) ? (k - 1u) : k);
        asi_acpi_gicc g;
        asi_memset(&g, 0, sizeof g);
        g.type                             = ASI_MADT_TYPE_GICC;
        g.length                           = (uint8_t)sizeof g;
        g.cpu_interface_number             = i;
        g.acpi_processor_uid               = cpus[i].uid;
        g.flags                            = cpus[i].enabled ? ASI_GICC_ENABLED : 0u;
        g.parking_protocol_version         = cpus[i].parking_version;
        g.performance_interrupt_gsiv       = cpus[i].perf_gsiv;
        g.parked_address                   = cpus[i].parked_address;
        g.vgic_maintenance_interrupt       = cpus[i].vgic_maint_gsiv;
        g.gicr_base_address                = 0; /* GICR discovery range is authoritative */
        g.mpidr                            = cpus[i].mpidr;
        g.processor_power_efficiency_class = cpus[i].efficiency;
        asi_memcpy(buf + off, &g, sizeof g);
        off += sizeof g;
    }

    if (!topo->gicd_first)
        off = put_gicd(buf, off, gicd_base);

    asi_acpi_gicr r;
    asi_memset(&r, 0, sizeof r);
    r.type                   = ASI_MADT_TYPE_GICR;
    r.length                 = (uint8_t)sizeof r;
    r.discovery_range_base   = gicr_base;
    r.discovery_range_length = gicr_length;
    asi_memcpy(buf + off, &r, sizeof r);
    off += sizeof r;

    if (topo->msi_doorbell != 0) {
        asi_acpi_gic_msi m;
        asi_memset(&m, 0, sizeof m);
        m.type                  = ASI_MADT_TYPE_GIC_MSI;
        m.length                = (uint8_t)sizeof m;
        m.msi_frame_id          = 0;
        m.physical_base_address = topo->msi_doorbell;
        m.flags                 = topo->msi_flags;
        m.spi_count             = topo->msi_spi_count;
        m.spi_base              = topo->msi_spi_base;
        asi_memcpy(buf + off, &m, sizeof m);
        off += sizeof m;
    }

    asi_finish_sdt(buf, off, "APIC", ASI_MADT_REVISION, &topo->oem);
    return (int64_t)off;
}
