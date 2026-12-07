/* SPDX-License-Identifier: MIT
 *
 * dbg2.c — DBG2 rev 0 generator (Microsoft Debug Port Table 2).
 *
 * Supports virtual PL011 (0x0003), SBSA UART (0x000E), 16550 (0x0000),
 * and Apple S5L8900 UART (0x0013).
 */
#include "internal.h"

int64_t asi_build_dbg2(uint8_t *buf, size_t cap, const asi_soc_topology *topo)
{
    if (!buf || !topo || !topo->has_uart)
        return ASI_ACPI_E_INVAL;

    const asi_uart_desc *u = &topo->uart;
    if (u->base == 0 || u->size == 0)
        return ASI_ACPI_E_INVAL;

    const char *ns = (u->namespace_path && u->namespace_path[0] != '\0')
                         ? u->namespace_path
                         : ".";
    size_t ns_len = asi_strlen(ns) + 1u; /* include NUL terminator */
    if (ns_len > 256u)
        return ASI_ACPI_E_INVAL;

    uint16_t dev_hdr_len = (uint16_t)sizeof(asi_acpi_dbg2_dev_info); /* 22 */
    uint16_t gas_off     = dev_hdr_len;
    uint16_t sz_off      = (uint16_t)(gas_off + sizeof(asi_acpi_gas)); /* 34 */
    uint16_t ns_off      = (uint16_t)(sz_off + 4u);                    /* 38 */
    uint16_t dev_len     = (uint16_t)(ns_off + ns_len);

    size_t total = sizeof(asi_acpi_dbg2_header) + (size_t)dev_len;
    if (total > cap)
        return ASI_ACPI_E_SMALL;

    asi_memset(buf, 0, total);

    asi_acpi_dbg2_header hdr;
    asi_memset(&hdr, 0, sizeof hdr);
    hdr.offset_dbg_device_info = (uint32_t)sizeof(asi_acpi_dbg2_header); /* 44 */
    hdr.number_dbg_device_info = 1u;
    asi_memcpy(buf, &hdr, sizeof hdr);

    uint8_t *d = buf + sizeof(asi_acpi_dbg2_header);

    asi_acpi_dbg2_dev_info info;
    asi_memset(&info, 0, sizeof info);
    info.revision                      = 0;
    info.length                        = dev_len;
    info.num_generic_address_registers = 1u;
    info.namespace_string_length       = (uint16_t)ns_len;
    info.namespace_string_offset       = ns_off;
    info.oem_data_length               = 0;
    info.oem_data_offset               = 0;
    info.port_type                     = ASI_DBG2_PORT_SERIAL;
    info.port_subtype                  = u->dbg2_subtype;
    info.reserved                      = 0;
    info.base_address_register_offset  = gas_off;
    info.address_size_offset           = sz_off;
    asi_memcpy(d, &info, sizeof info);

    asi_acpi_gas gas;
    asi_memset(&gas, 0, sizeof gas);
    gas.address_space_id    = 0; /* SystemMemory */
    gas.register_bit_width  = u->bit_width ? u->bit_width : 32u;
    gas.register_bit_offset = 0;
    gas.access_size         = u->access_size ? u->access_size : 3u; /* DWORD */
    gas.address             = u->base;
    asi_memcpy(d + gas_off, &gas, sizeof gas);

    uint32_t addr_sz = u->size;
    asi_memcpy(d + sz_off, &addr_sz, sizeof addr_sz);
    asi_memcpy(d + ns_off, ns, ns_len);

    asi_finish_sdt(buf, total, "DBG2", ASI_DBG2_REVISION, &topo->oem);
    return (int64_t)total;
}
