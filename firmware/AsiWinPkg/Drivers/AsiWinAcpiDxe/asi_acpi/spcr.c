/* SPDX-License-Identifier: MIT
 *
 * spcr.c — SPCR rev 2 generator (80-byte Microsoft Serial Port Console Redirection Table).
 *
 * Exposes the EL2 virtual ARM PL011 UART (interface type 0x03, 32-bit MMIO GAS @ 0xF400C000,
 * ARMH GIC GSIV 717, 115200 8N1, VT100+) for Windows EMS/SAC and serial console redirection.
 */
#include "internal.h"

int64_t asi_build_spcr(uint8_t *buf, size_t cap, const asi_soc_topology *topo)
{
    if (!buf || !topo || !topo->has_uart)
        return ASI_ACPI_E_INVAL;

    const asi_uart_desc *u = &topo->uart;
    if (u->base == 0 || u->dbg2_subtype > 0xFFu)
        return ASI_ACPI_E_INVAL;

    if (sizeof(asi_acpi_spcr) > cap)
        return ASI_ACPI_E_SMALL;

    asi_acpi_spcr spcr;
    asi_memset(&spcr, 0, sizeof spcr);

    spcr.interface_type                  = (uint8_t)u->dbg2_subtype;
    spcr.base_address.address_space_id   = 0u; /* SystemMemory */
    spcr.base_address.register_bit_width = u->bit_width ? u->bit_width : 32u;
    spcr.base_address.register_bit_offset = 0u;
    spcr.base_address.access_size        = u->access_size ? u->access_size : 3u; /* DWORD */
    spcr.base_address.address            = u->base;

    if (u->irq != 0u) {
        spcr.interrupt_type          = ASI_SPCR_INT_ARMH_GIC;
        spcr.irq                     = 0u; /* Must be 0 for ARMH GIC GSIV */
        spcr.global_system_interrupt = u->irq;
    } else {
        spcr.interrupt_type          = 0u; /* Polled mode */
        spcr.irq                     = 0u;
        spcr.global_system_interrupt = 0u;
    }

    spcr.baud_rate     = ASI_SPCR_BAUD_115200;
    spcr.parity        = ASI_SPCR_PARITY_NONE;
    spcr.stop_bits     = ASI_SPCR_STOP_BITS_1;
    spcr.flow_control  = ASI_SPCR_FLOW_NONE;
    spcr.terminal_type = ASI_SPCR_TERM_VT100_PLUS;
    spcr.language      = 0u;
    spcr.pci_device_id = ASI_SPCR_PCI_NONE;
    spcr.pci_vendor_id = ASI_SPCR_PCI_NONE;

    asi_memcpy(buf, &spcr, sizeof spcr);
    asi_finish_sdt(buf, sizeof spcr, "SPCR", ASI_SPCR_REVISION, &topo->oem);
    return (int64_t)sizeof spcr;
}
