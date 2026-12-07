/* SPDX-License-Identifier: MIT
 *
 * tpm2.c — TCG ACPI TPM2 rev 4 table generator (CRB StartMethod = 7).
 *
 * Emits a 64-byte TPM2 rev 4 table (36-byte SDT header + 16-byte CRB body +
 * 12-byte zeroed StartMethodParameters) pointing at the Apple Silicon EL2
 * CRB Control Area (default 0x00000000F4000040 = base 0xF4000000 + 0x40).
 */
#include "internal.h"

int64_t asi_build_tpm2(uint8_t *buf, size_t cap, const asi_soc_topology *topo)
{
    if (!buf || !topo || !topo->tpm.present)
        return ASI_ACPI_E_INVAL;

    uint64_t base = topo->tpm.base ? topo->tpm.base : ASI_TPM2_DEFAULT_BASE;
    uint64_t ctrl = topo->tpm.control_area_address
                        ? topo->tpm.control_area_address
                        : (base + ASI_TPM2_CTRL_AREA_OFFSET);
    uint32_t method = topo->tpm.start_method
                          ? topo->tpm.start_method
                          : ASI_TPM2_START_METHOD_CRB;

    if (ctrl == 0)
        return ASI_ACPI_E_INVAL;
    if (cap < sizeof(asi_acpi_tpm2))
        return ASI_ACPI_E_SMALL;

    asi_acpi_tpm2 t;
    asi_memset(&t, 0, sizeof t);
    t.platform_class       = ASI_TPM2_PLATFORM_CLIENT;
    t.reserved             = 0;
    t.control_area_address = ctrl;
    t.start_method         = method;
    /* t.start_method_params[12] remains all zeros for CRB StartMethod 7. */

    asi_memcpy(buf, &t, sizeof t);
    asi_finish_sdt(buf, sizeof t, "TPM2", ASI_TPM2_REVISION, &topo->oem);
    return (int64_t)sizeof t;
}
