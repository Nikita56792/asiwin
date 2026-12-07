/* SPDX-License-Identifier: MIT
 *
 * mcfg.c — Dynamic MCFG rev 1 generator (PCI Firmware Spec 3.x).
 */
#include "internal.h"

int64_t asi_build_mcfg(uint8_t *buf, size_t cap, const asi_soc_topology *topo)
{
    if (!buf || !topo || topo->npcie == 0 || topo->npcie > ASI_ACPI_MAX_ECAMS)
        return ASI_ACPI_E_INVAL;

    for (uint32_t i = 0; i < topo->npcie; i++) {
        const asi_pcie_desc *p = &topo->pcie[i];
        if (p->ecam_base == 0 || p->ecam_size == 0 || p->bus_min > p->bus_max)
            return ASI_ACPI_E_INVAL;
        if (p->mmio32_size > 0 && p->mmio32_host < p->mmio32_bus)
            return ASI_ACPI_E_INVAL;
    }

    size_t total = sizeof(asi_acpi_mcfg_header) +
                   (size_t)topo->npcie * sizeof(asi_acpi_mcfg_entry);
    if (total > cap)
        return ASI_ACPI_E_SMALL;

    asi_memset(buf, 0, total);
    size_t off = sizeof(asi_acpi_mcfg_header);

    for (uint32_t i = 0; i < topo->npcie; i++) {
        const asi_pcie_desc *p = &topo->pcie[i];
        asi_acpi_mcfg_entry e;
        asi_memset(&e, 0, sizeof e);
        e.base_address      = p->ecam_base;
        e.pci_segment_group = p->segment;
        e.start_bus_number  = p->bus_min;
        e.end_bus_number    = p->bus_max;
        e.reserved          = 0;
        asi_memcpy(buf + off, &e, sizeof e);
        off += sizeof e;
    }

    asi_finish_sdt(buf, off, "MCFG", ASI_MCFG_REVISION, &topo->oem);
    return (int64_t)off;
}
