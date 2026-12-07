/* SPDX-License-Identifier: MIT
 *
 * fadt.c — FADT rev 6.5 generator (276 bytes, ACPI 6.5 Table 5.9).
 *
 * Enforces HW_REDUCED_ACPI (bit 20) for ARM64 and supports configurable
 * PSCI_USE_HVC / PSCI_USE_SMC conduit in ARM_BOOT_ARCH (offset 129).
 */
#include "internal.h"

#define FADT_OFF_PM_PROFILE    45u
#define FADT_OFF_FLAGS         112u
#define FADT_OFF_ARM_BOOT_ARCH 129u
#define FADT_OFF_MINOR_VERSION 131u
#define FADT_OFF_X_DSDT        140u

int64_t asi_build_fadt(uint8_t *buf, size_t cap, const asi_soc_topology *topo)
{
    if (!buf || !topo)
        return ASI_ACPI_E_INVAL;
    if (cap < ASI_FADT_LENGTH)
        return ASI_ACPI_E_SMALL;

    const asi_fadt_cfg *c = &topo->fadt;
    uint8_t  pm_profile = c->preferred_pm_profile ? c->preferred_pm_profile
                                                  : ASI_FADT_PM_DESKTOP;
    uint32_t flags      = c->flags | ASI_FADT_HW_REDUCED_ACPI;
    if (topo->enable_s0ix)
        flags |= ASI_FADT_LOW_POWER_S0;
    uint16_t boot_arch  = c->arm_boot_arch;
    uint64_t x_dsdt     = c->x_dsdt;

    asi_memset(buf, 0, ASI_FADT_LENGTH);
    buf[FADT_OFF_PM_PROFILE]    = pm_profile;
    asi_memcpy(buf + FADT_OFF_FLAGS, &flags, sizeof flags);
    asi_memcpy(buf + FADT_OFF_ARM_BOOT_ARCH, &boot_arch, sizeof boot_arch);
    buf[FADT_OFF_MINOR_VERSION] = ASI_FADT_MINOR_VERSION;
    asi_memcpy(buf + FADT_OFF_X_DSDT, &x_dsdt, sizeof x_dsdt);

    asi_finish_sdt(buf, ASI_FADT_LENGTH, "FACP", ASI_FADT_REVISION, &topo->oem);
    return (int64_t)ASI_FADT_LENGTH;
}
