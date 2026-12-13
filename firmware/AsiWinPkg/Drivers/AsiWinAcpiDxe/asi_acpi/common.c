/* SPDX-License-Identifier: MIT
 *
 * common.c — Freestanding SDT header, checksum, GICv3 window resolution,
 * and dynamic CPU topology expansion helpers.
 */
#include "internal.h"

void asi_memset(void *dst, uint8_t val, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++)
        p[i] = val;
}

void asi_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t       *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
}

size_t asi_strlen(const char *s)
{
    size_t n = 0;
    if (!s)
        return 0;
    while (s[n] != '\0')
        n++;
    return n;
}

int asi_strcmp(const char *a, const char *b)
{
    if (!a || !b)
        return (a == b) ? 0 : (a ? 1 : -1);
    while (*a && (*a == *b)) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

uint8_t asi_acpi_checksum(const uint8_t *buf, size_t len)
{
    uint8_t sum = 0;
    for (size_t i = 0; i < len; i++)
        sum = (uint8_t)(sum + buf[i]);
    return sum;
}

static const asi_acpi_oem default_oem = {
    .oem_id           = {'A', 'P', 'P', 'L', 'E', ' '},
    .oem_table_id     = {'A', 'S', 'I', 'W', '1', '1', ' ', ' '},
    .oem_revision     = 1,
    .creator_id       = ASI_ID4('A', 'S', 'I', 'A'),
    .creator_revision = 1,
};

static bool oem_is_empty(const asi_acpi_oem *oem)
{
    if (!oem)
        return true;
    for (size_t i = 0; i < 6; i++) {
        if (oem->oem_id[i] != '\0')
            return false;
    }
    return true;
}

void asi_finish_sdt(uint8_t *buf, size_t len, const char sig[4], uint8_t rev,
                    const asi_acpi_oem *oem)
{
    asi_acpi_sdt_header h;
    if (oem_is_empty(oem))
        oem = &default_oem;

    asi_memcpy(h.signature, sig, 4);
    h.length           = (uint32_t)len;
    h.revision         = rev;
    h.checksum         = 0;
    asi_memcpy(h.oem_id, oem->oem_id, 6);
    asi_memcpy(h.oem_table_id, oem->oem_table_id, 8);
    h.oem_revision     = oem->oem_revision;
    h.creator_id       = oem->creator_id;
    h.creator_revision = oem->creator_revision;

    asi_memcpy(buf, &h, sizeof h);
    buf[9] = (uint8_t)(0u - asi_acpi_checksum(buf, len));
}

void asi_acpi_resolve_gicv3_window(uint8_t vaddr_bits,
                                   uint64_t *gicd_base,
                                   uint64_t *gicr_base)
{
    uint64_t d = (vaddr_bits <= 36u) ? ASI_GICD_BASE_36BIT : ASI_GICD_BASE_42BIT;
    uint64_t r = (vaddr_bits <= 36u) ? ASI_GICR_BASE_36BIT : ASI_GICR_BASE_42BIT;
    if (gicd_base)
        *gicd_base = d;
    if (gicr_base)
        *gicr_base = r;
}

uint32_t asi_topology_cpu_count(const asi_soc_topology *topo)
{
    if (!topo || topo->nclusters == 0 || topo->nclusters > ASI_ACPI_MAX_CLUSTERS)
        return 0;
    uint32_t total = 0;
    for (uint32_t c = 0; c < topo->nclusters; c++) {
        uint32_t nc = topo->clusters[c].ncores;
        if (nc == 0 || total + nc > ASI_ACPI_MAX_CPUS)
            return 0;
        total += nc;
    }
    return total;
}

int64_t asi_topology_expand_cpus(const asi_soc_topology *topo,
                                 asi_cpu_desc *out_cpus,
                                 size_t max_cpus)
{
    if (!topo || !out_cpus)
        return ASI_ACPI_E_INVAL;
    uint32_t total = asi_topology_cpu_count(topo);
    if (total == 0)
        return ASI_ACPI_E_INVAL;
    if ((size_t)total > max_cpus)
        return ASI_ACPI_E_SMALL;

    uint32_t uid = 0;
    for (uint32_t c = 0; c < topo->nclusters; c++) {
        const asi_cluster_desc *cl = &topo->clusters[c];
        for (uint32_t k = 0; k < cl->ncores; k++) {
            asi_cpu_desc *cpu = &out_cpus[uid];
            asi_memset(cpu, 0, sizeof *cpu);
            cpu->uid             = uid;
            cpu->mpidr           = cl->mpidr_base + (uint64_t)k;
            cpu->cluster         = c;
            cpu->efficiency      = cl->efficiency;
            cpu->perf_gsiv       = 0;
            cpu->vgic_maint_gsiv = topo->vgic_maint_gsiv;
            cpu->parking_version = 0;
            cpu->parked_address  = 0;
            cpu->enabled         = 1;
            cpu->is_thread       = 0;
            uid++;
        }
    }

    /* Validate uniqueness of MPIDRs across all clusters. */
    for (uint32_t i = 0; i < total; i++) {
        for (uint32_t j = 0; j < i; j++) {
            if (out_cpus[i].mpidr == out_cpus[j].mpidr)
                return ASI_ACPI_E_INVAL;
        }
    }
    return (int64_t)total;
}

void asi_topology_set_timer_preset(asi_soc_topology *topo, asi_timer_preset preset)
{
    if (!topo)
        return;
    asi_memset(&topo->gtdt, 0, sizeof topo->gtdt);
    topo->gtdt.cnt_control_base = 0xFFFFFFFFFFFFFFFFULL;
    topo->gtdt.cnt_read_base    = 0xFFFFFFFFFFFFFFFFULL;
    if (preset == ASI_TIMER_NTASP) {
        topo->gtdt.secure_pl1_gsiv     = 0;
        topo->gtdt.secure_pl1_flags    = 0;
        topo->gtdt.nonsecure_pl1_gsiv  = 17;
        topo->gtdt.nonsecure_pl1_flags = ASI_GTDT_TIMER_ALWAYS_ON;
        topo->gtdt.virtual_gsiv        = 18;
        topo->gtdt.virtual_flags       = 0;
        topo->gtdt.nonsecure_pl2_gsiv  = 0;
        topo->gtdt.nonsecure_pl2_flags = 0;
    } else {
        /* Standard ARM / Watari EL2 PPIs */
        topo->gtdt.secure_pl1_gsiv     = 29;
        topo->gtdt.secure_pl1_flags    = 0;
        topo->gtdt.nonsecure_pl1_gsiv  = 30;
        topo->gtdt.nonsecure_pl1_flags = ASI_GTDT_TIMER_ALWAYS_ON;
        topo->gtdt.virtual_gsiv        = 27;
        topo->gtdt.virtual_flags       = 0;
        topo->gtdt.nonsecure_pl2_gsiv  = 26;
        topo->gtdt.nonsecure_pl2_flags = 0;
    }
}

void asi_topology_set_psci_conduit(asi_soc_topology *topo, asi_psci_conduit conduit)
{
    if (!topo)
        return;
    topo->fadt.arm_boot_arch = ASI_FADT_ARM_PSCI_COMPLIANT |
                               ((conduit == ASI_PSCI_HVC) ? ASI_FADT_ARM_PSCI_USE_HVC
                                                          : ASI_FADT_ARM_PSCI_USE_SMC);
}

void asi_topology_set_tpm_enabled(asi_soc_topology *topo, bool enabled)
{
    if (!topo)
        return;
    if (enabled) {
        topo->tpm.present = 1u;
        if (topo->tpm.base == 0)
            topo->tpm.base = ASI_TPM2_DEFAULT_BASE;
        if (topo->tpm.size == 0)
            topo->tpm.size = ASI_TPM2_DEFAULT_SIZE;
        if (topo->tpm.control_area_address == 0)
            topo->tpm.control_area_address = topo->tpm.base + ASI_TPM2_CTRL_AREA_OFFSET;
        if (topo->tpm.start_method == 0)
            topo->tpm.start_method = ASI_TPM2_START_METHOD_CRB;
    }
    topo->tpm.enabled = enabled ? 1u : 0u;
}

void asi_topology_set_device_enabled(asi_soc_topology *topo, const char *name, bool enabled)
{
    if (!topo || !name)
        return;
    for (uint32_t i = 0; i < topo->nstubs && i < ASI_ACPI_MAX_STUBS; i++) {
        if (topo->stubs[i].name && asi_strcmp(topo->stubs[i].name, name) == 0) {
            topo->stubs[i].enabled = enabled ? 1u : 0u;
        }
    }
    if (topo->media.present && topo->media.name && asi_strcmp(topo->media.name, name) == 0) {
        topo->media.enabled = enabled ? 1u : 0u;
    }
    if (topo->ane.present && topo->ane.name && asi_strcmp(topo->ane.name, name) == 0) {
        topo->ane.enabled = enabled ? 1u : 0u;
    }
}

void asi_topology_set_s0ix_enabled(asi_soc_topology *topo, bool enabled)
{
    if (!topo)
        return;
    topo->enable_s0ix = enabled;
    if (enabled)
        topo->fadt.flags |= ASI_FADT_LOW_POWER_S0;
    else
        topo->fadt.flags &= ~ASI_FADT_LOW_POWER_S0;
}

void asi_topology_set_cppc_enabled(asi_soc_topology *topo, bool enabled)
{
    if (!topo)
        return;
    topo->enable_cppc = enabled;
    if (enabled && topo->cppc_base == 0ULL)
        topo->cppc_base = ASI_EL2_CPPC_MMIO_BASE;
}

void asi_topology_set_vuart_pl011(asi_soc_topology *topo)
{
    if (!topo)
        return;
    topo->has_uart            = 1u;
    topo->uart.base           = ASI_VUART0_BASE;
    topo->uart.size           = ASI_VUART0_SIZE;
    topo->uart.irq            = ASI_PLAT_VUART0_SPI;
    topo->uart.dbg2_subtype   = ASI_DBG2_SUBTYPE_PL011;
    topo->uart.access_size    = 3u; /* DWORD */
    topo->uart.bit_width      = 32u;
    topo->uart.hid            = "ARMH0011";
    topo->uart.namespace_path = ".";
    topo->uart.disabled       = 0u;
}

uint32_t asi_acpi_resolve_el2_awfl(uint32_t flgl, uint32_t scap, uint32_t nv_mask,
                                   uint32_t *requested_out)
{
    uint32_t requested = flgl & ASI_ACPI_AWFL_ALL_OPTIN;
    uint32_t allowed   = 0u;

    /* Optional NVRAM override: never allow NVRAM to bypass USB-C Port 0/1 tether lockouts. */
    requested |= (nv_mask & (ASI_ACPI_AWFL_ALL_OPTIN & ~ASI_ACPI_AWFL_XHC0));
    if (requested_out)
        *requested_out = requested;

    /* Stage-2 safety interlock for opt-in devices [23:16]. */
    if ((requested & ASI_ACPI_AWFL_AGX) != 0u && (flgl & (1u << 4)) != 0u)
        allowed |= ASI_ACPI_AWFL_AGX;
    if ((requested & ASI_ACPI_AWFL_POWER) != 0u && (flgl & (1u << 7)) != 0u)
        allowed |= ASI_ACPI_AWFL_POWER;
    if ((requested & ASI_ACPI_AWFL_AUDIO) != 0u && (flgl & (1u << 8)) != 0u)
        allowed |= ASI_ACPI_AWFL_AUDIO;
    if ((requested & ASI_ACPI_AWFL_CAMERA) != 0u && (flgl & (1u << 9)) != 0u)
        allowed |= ASI_ACPI_AWFL_CAMERA;
    if ((requested & ASI_ACPI_AWFL_EXT_DP) != 0u && (flgl & (1u << 10)) != 0u)
        allowed |= ASI_ACPI_AWFL_EXT_DP;
    if ((requested & ASI_ACPI_AWFL_MEDIA) != 0u && (flgl & ASI_ACPI_AWFL_MEDIA) != 0u)
        allowed |= ASI_ACPI_AWFL_MEDIA;
    if ((requested & ASI_ACPI_AWFL_ANE) != 0u && (flgl & ASI_ACPI_AWFL_ANE) != 0u)
        allowed |= ASI_ACPI_AWFL_ANE;

    /* USB-C Port 0 (XHC0) safety interlock: require FLGL_XHCI and live Port 0 handoff or
     * verified cable-free standalone mode. */
    if ((flgl & ASI_EL2_FLGL_XHCI) != 0u &&
        ((scap & SENR_CAP_XHC0_LIVE) != 0u ||
         ((scap & SENR_CAP_VUART_PL011) == 0u &&
          ((scap & SENR_CAP_STANDALONE_XHC0) != 0u ||
           ((requested & ASI_ACPI_AWFL_XHC0) != 0u && (flgl & ASI_EL2_FLGL_STANDALONE) != 0u))))) {
        allowed |= ASI_ACPI_AWFL_XHC0;
    }

    /* USB-C Port 1 (XHC1) safety interlock: require FLGL_XHCI and explicit EL2 confirmation
     * via SENR_CAP_XHC1_LIVE (SCAP bit 12 = 0x1000) that Port 1 is handed off (untethered
     * or tethered on another port). When Port 1 is the active VLink tether, SCAP bit 12 = 0
     * keeps AWFL bit 15 clear so XHC1._STA returns 0x00 with zero Device Manager error. */
    if ((flgl & ASI_EL2_FLGL_XHCI) != 0u && (scap & SENR_CAP_XHC1_LIVE) != 0u) {
        allowed |= ASI_ACPI_AWFL_XHC1;
    }

    return allowed;
}
