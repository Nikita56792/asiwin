/* SPDX-License-Identifier: MIT
 *
 * gtdt.c — GTDT rev 3 generator (ACPI 6.5 sec. 5.2.24, 104 bytes).
 */
#include "internal.h"

int64_t asi_build_gtdt(uint8_t *buf, size_t cap, const asi_soc_topology *topo)
{
    if (!buf || !topo)
        return ASI_ACPI_E_INVAL;
    if (cap < sizeof(asi_acpi_gtdt))
        return ASI_ACPI_E_SMALL;

    const asi_gtdt_cfg *c = &topo->gtdt;
    asi_acpi_gtdt t;
    asi_memset(&t, 0, sizeof t);

    t.cnt_control_base      = c->cnt_control_base;
    t.secure_pl1_gsiv       = c->secure_pl1_gsiv;
    t.secure_pl1_flags      = c->secure_pl1_flags;
    t.nonsecure_pl1_gsiv    = c->nonsecure_pl1_gsiv;
    t.nonsecure_pl1_flags   = c->nonsecure_pl1_flags;
    t.virtual_timer_gsiv    = c->virtual_gsiv;
    t.virtual_timer_flags   = c->virtual_flags;
    t.nonsecure_pl2_gsiv    = c->nonsecure_pl2_gsiv;
    t.nonsecure_pl2_flags   = c->nonsecure_pl2_flags;
    t.cnt_read_base         = c->cnt_read_base;
    t.platform_timer_count  = 0;
    t.platform_timer_offset = 0;
    t.virtual_pl2_gsiv      = c->virtual_pl2_gsiv;
    t.virtual_pl2_flags     = c->virtual_pl2_flags;

    asi_memcpy(buf, &t, sizeof t);
    asi_finish_sdt(buf, sizeof t, "GTDT", ASI_GTDT_REVISION, &topo->oem);
    return (int64_t)sizeof t;
}
