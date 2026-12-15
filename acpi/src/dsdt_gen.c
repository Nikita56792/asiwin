/* SPDX-License-Identifier: MIT
 *
 * dsdt_gen.c — Freestanding dynamic DSDT ASL generator.
 *
 * Emits clean ASL 2.0 compatible with iasl & iasl -d round-trip:
 *  - DIE0 / CLU0..N / CPU0..F processor container hierarchy matching MADT/PPTT
 *  - COM0 UART (APPL8900 or ARMH0011)
 *  - PCI0..N root complexes with exact _TRA = host - bus, NonCacheable (nGnRE-safe)
 *    QWordMemory apertures, _CBA, _OSC, and RES0..N ECAM reservation
 *  - Apple Silicon custom device stubs (APPL0001 / APPL0002 / APPL0003)
 */
#include "internal.h"

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    bool   overflow;
} asl_writer;

static void w_putc(asl_writer *w, char c)
{
    if (w->overflow)
        return;
    if (w->len + 1u >= w->cap) {
        w->overflow = true;
        return;
    }
    w->buf[w->len++] = c;
    w->buf[w->len]   = '\0';
}

static void w_puts(asl_writer *w, const char *s)
{
    if (!s)
        return;
    while (*s)
        w_putc(w, *s++);
}

static void w_putn(asl_writer *w, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '\0')
            break;
        w_putc(w, c);
    }
}

static void w_dec(asl_writer *w, uint64_t val)
{
    char tmp[24];
    size_t i = 0;
    if (val == 0) {
        w_putc(w, '0');
        return;
    }
    while (val > 0) {
        tmp[i++] = (char)('0' + (val % 10u));
        val /= 10u;
    }
    while (i > 0)
        w_putc(w, tmp[--i]);
}

static void w_hex(asl_writer *w, uint64_t val, unsigned width)
{
    static const char hex[] = "0123456789ABCDEF";
    w_puts(w, "0x");
    if (width == 0) {
        char tmp[16];
        size_t i = 0;
        if (val == 0) {
            w_putc(w, '0');
            return;
        }
        while (val > 0) {
            tmp[i++] = hex[val & 0xFu];
            val >>= 4;
        }
        while (i > 0)
            w_putc(w, tmp[--i]);
        return;
    }
    for (unsigned shift = width * 4u; shift > 0; shift -= 4u)
        w_putc(w, hex[(val >> (shift - 4u)) & 0xFu]);
}

static void w_cpu_name(asl_writer *w, uint32_t uid)
{
    static const char hex[] = "0123456789ABCDEF";
    if (uid < 16u) {
        w_puts(w, "CPU");
        w_putc(w, hex[uid]);
    } else {
        w_puts(w, "CP");
        w_putc(w, hex[(uid >> 4) & 0xFu]);
        w_putc(w, hex[uid & 0xFu]);
    }
}

static void w_cpu_lpi(asl_writer *w)
{
    /* ACPI 6.5 Section 8.4.5 _LPI states matching Wave 32 m1n1 hv_win_psci.c:
     *   State 0 ("WFI Standby"):    PSCI StateType=0, StateID=1 (0x00000001) -> shallow clock-gate WFI (1 us)
     *   State 1 ("Core Retention"): PSCI StateType=0, StateID=2 (0x00000002) -> Apple CYC_OVRD_WFI_MODE(3)
     *                               deep_wfi() core retention with ArchContextLost=0 (no EL1 MMU teardown!). */
    w_puts(w, "                    Name (_LPI, Package ()\n");
    w_puts(w, "                    {\n");
    w_puts(w, "                        0,\n");
    w_puts(w, "                        0,\n");
    w_puts(w, "                        2,\n");
    w_puts(w, "                        Package ()\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            1,\n");
    w_puts(w, "                            1,\n");
    w_puts(w, "                            1,\n");
    w_puts(w, "                            0,\n");
    w_puts(w, "                            0,\n");
    w_puts(w, "                            0,\n");
    w_puts(w, "                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000001, 0x03) },\n");
    w_puts(w, "                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },\n");
    w_puts(w, "                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },\n");
    w_puts(w, "                            \"WFI Standby\"\n");
    w_puts(w, "                        },\n");
    w_puts(w, "                        Package ()\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            100,\n");
    w_puts(w, "                            40,\n");
    w_puts(w, "                            1,\n");
    w_puts(w, "                            0,\n");
    w_puts(w, "                            0,\n");
    w_puts(w, "                            0,\n");
    w_puts(w, "                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000002, 0x03) },\n");
    w_puts(w, "                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },\n");
    w_puts(w, "                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },\n");
    w_puts(w, "                            \"Core Retention\"\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                    })\n");
}

static void w_cpc_reg(asl_writer *w, uint8_t bit_width, uint64_t addr, uint8_t access_size,
                      bool trailing_comma)
{
    w_puts(w, "                        ResourceTemplate () { Register (SystemMemory, ");
    w_hex(w, bit_width, 2);
    w_puts(w, ", 0x00, ");
    w_hex(w, addr, 16);
    if (access_size == 0u) {
        w_puts(w, ", ) }");
    } else {
        w_puts(w, ", ");
        w_hex(w, access_size, 2);
        w_puts(w, ") }");
    }
    w_puts(w, trailing_comma ? ",\n" : "\n");
}

static void w_cpu_cpc(asl_writer *w, uint32_t cpu_uid, uint64_t cppc_base,
                      const asi_cppc_cluster_desc *c)
{
    if (!c || c->highest_perf == 0u || c->nominal_perf == 0u || c->lowest_perf == 0u)
        return;

    uint64_t slot = (cppc_base ? cppc_base : ASI_EL2_CPPC_MMIO_BASE) +
                    (uint64_t)cpu_uid * (uint64_t)ASI_EL2_CPPC_CPU_STRIDE;
    uint32_t nom_freq = c->nominal_freq_mhz ? c->nominal_freq_mhz : c->nominal_perf;
    uint32_t low_freq = c->lowest_freq_mhz ? c->lowest_freq_mhz : c->lowest_perf;
    uint32_t low_nl   = c->lowest_nonlinear_perf ? c->lowest_nonlinear_perf : c->lowest_perf;

    /* ACPI 6.5 Section 8.4.7.1 _CPC Revision 3 (23-element package).
     * Registers map into EL2 4 KiB CPPC feedback page (0xF4009000 + cpu_uid * 0x40),
     * matching m1n1 hv_win_cppc.h byte-for-byte. */
    w_puts(w, "                    Name (_CPC, Package ()\n");
    w_puts(w, "                    {\n");
    w_puts(w, "                        23,\n");
    w_puts(w, "                        3,\n");
    w_puts(w, "                        "); w_dec(w, c->highest_perf); w_puts(w, ",\n");
    w_puts(w, "                        "); w_dec(w, c->nominal_perf); w_puts(w, ",\n");
    w_puts(w, "                        "); w_dec(w, low_nl);          w_puts(w, ",\n");
    w_puts(w, "                        "); w_dec(w, c->lowest_perf);  w_puts(w, ",\n");
    w_cpc_reg(w, 0x00u, 0ULL, 0u, true);                                                        /* [6]  GuaranteedPerformance (NULL: prevents fxppm.sys E-core P-state hang on M4) */
    w_cpc_reg(w, 0x20u, slot + ASI_EL2_CPPC_REG_DESIRED_PERF, 0x03u, true);                     /* [7]  DesiredPerformance */
    w_cpc_reg(w, 0x20u, slot + ASI_EL2_CPPC_REG_MIN_PERF, 0x03u, true);                         /* [8]  MinimumPerformance */
    w_cpc_reg(w, 0x20u, slot + ASI_EL2_CPPC_REG_MAX_PERF, 0x03u, true);                         /* [9]  MaximumPerformance */
    w_cpc_reg(w, 0x00u, 0ULL, 0u, true);                                                        /* [10] PerformanceReductionTolerance */
    w_cpc_reg(w, 0x00u, 0ULL, 0u, true);                                                        /* [11] TimeWindow */
    w_puts(w, "                        0,\n");                                                  /* [12] CounterWraparoundTime (ACPI 6.5 Table 8.13 Integer 0: 64-bit never wraps) */
    w_cpc_reg(w, 0x40u, slot + ASI_EL2_CPPC_REG_REF_COUNTER, 0x04u, true);                      /* [13] ReferencePerformanceCounter */
    w_cpc_reg(w, 0x40u, slot + ASI_EL2_CPPC_REG_DELIV_COUNTER, 0x04u, true);                    /* [14] DeliveredPerformanceCounter */
    w_cpc_reg(w, 0x20u, slot + ASI_EL2_CPPC_REG_PERF_LIMITED, 0x03u, true);                     /* [15] PerformanceLimited */
    w_cpc_reg(w, 0x20u, slot + ASI_EL2_CPPC_REG_ENABLE, 0x03u, true);                           /* [16] CPPCEnable */
    w_puts(w, "                        0,\n");                                                  /* [17] AutonomousSelectionEnable */
    w_cpc_reg(w, 0x00u, 0ULL, 0u, true);                                                        /* [18] AutonomousActivityWindow */
    w_cpc_reg(w, 0x00u, 0ULL, 0u, true);                                                        /* [19] EnergyPerformancePreference */
    w_puts(w, "                        "); w_dec(w, c->nominal_perf); w_puts(w, ",\n");         /* [20] ReferencePerformance (matches EL2 ref_counter units) */
    w_puts(w, "                        "); w_dec(w, low_freq);        w_puts(w, ",\n");         /* [21] LowestFrequency (MHz) */
    w_puts(w, "                        "); w_dec(w, nom_freq);        w_puts(w, "\n");          /* [22] NominalFrequency (MHz) */
    w_puts(w, "                    })\n");
}

static void w_cpu_psd(asl_writer *w, uint32_t domain, uint32_t num_processors)
{
    /* ACPI 6.5 Section 8.4.6.5 _PSD (P-State Dependency):
     *   NumEntries=5, Revision=0, Domain=cluster_id, CoordType=0xFE (HW_ALL),
     *   NumProcessors=cluster core count so Windows PPM models E & P clusters
     *   cleanly as two heterogeneous performance domains. */
    w_puts(w, "                    Name (_PSD, Package (0x01)\n");
    w_puts(w, "                    {\n");
    w_puts(w, "                        Package (0x05)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            5,\n");
    w_puts(w, "                            0,\n");
    w_puts(w, "                            "); w_dec(w, domain);         w_puts(w, ",\n");
    w_puts(w, "                            0xFE,\n");
    w_puts(w, "                            "); w_dec(w, num_processors); w_puts(w, "\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                    })\n");
}

static void w_sb_osc(asl_writer *w, bool cppc_enabled)
{
    /* ACPI 6.5 Section 6.2.11.2 Platform-Wide OSPM Capabilities (\_SB._OSC).
     *   - Clear DWORD1 status bits 1..4 (CDW1 &= 0xFFFFFFE1), keep Query bit 0
     *   - Grant Platform-Coordinated _LPI (bit 7), _PR3 (bit 2), GED (bit 17),
     *     CPPC (bit 5), CPPC v2 (bit 6), and Flexible Address Space (bit 14)
     *     via CDW2 &= 0xFFFFFEFF (masking only OS-Initiated LPI bit 8).
     *   - Patchable CPPF DWord ("CPP1" = 0x43505031 active, "CPP0" = 0x43505030 masked) allows
     *     AsiWinAcpiDxe to gracefully disable CPPC negotiation on legacy m1n1 without 0xF4009000. */
    w_puts(w, "        Name (CPPF, ");
    w_hex(w, cppc_enabled ? ASI_EL2_CPPC_FLAG_ENABLED : ASI_EL2_CPPC_FLAG_DISABLED, 8);
    w_puts(w, ")\n");
    w_puts(w, "        Method (_OSC, 4, Serialized)\n");
    w_puts(w, "        {\n");
    w_puts(w, "            If (SizeOf (Arg3) < 8)\n");
    w_puts(w, "            {\n");
    w_puts(w, "                Return (Arg3)\n");
    w_puts(w, "            }\n");
    w_puts(w, "            CreateDWordField (Arg3, 0, CDW1)\n");
    w_puts(w, "            CreateDWordField (Arg3, 4, CDW2)\n");
    w_puts(w, "            If (Arg0 == ToUUID (\"0811B06E-4A27-44F9-8D60-3CBBC22E7B48\"))\n");
    w_puts(w, "            {\n");
    w_puts(w, "                CDW1 &= 0xFFFFFFE1\n");
    w_puts(w, "                If (Arg1 != 1)\n");
    w_puts(w, "                {\n");
    w_puts(w, "                    CDW1 |= 0x08\n");
    w_puts(w, "                }\n");
    w_puts(w, "                Else\n");
    w_puts(w, "                {\n");
    w_puts(w, "                    Local0 = CDW2\n");
    w_puts(w, "                    CDW2 &= 0xFFFFFEFF\n");
    w_puts(w, "                    If (CPPF != 0x43505031)\n");
    w_puts(w, "                    {\n");
    w_puts(w, "                        CDW2 &= 0xFFFFAF9F\n");
    w_puts(w, "                    }\n");
    w_puts(w, "                    If (Local0 != CDW2)\n");
    w_puts(w, "                    {\n");
    w_puts(w, "                        CDW1 |= 0x10\n");
    w_puts(w, "                    }\n");
    w_puts(w, "                    If (SizeOf (Arg3) >= 12)\n");
    w_puts(w, "                    {\n");
    w_puts(w, "                        CreateDWordField (Arg3, 8, CDW3)\n");
    w_puts(w, "                        If (CDW3 != 0)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            CDW1 |= 0x10\n");
    w_puts(w, "                            CDW3 = 0\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                    }\n");
    w_puts(w, "                }\n");
    w_puts(w, "            }\n");
    w_puts(w, "            Else\n");
    w_puts(w, "            {\n");
    w_puts(w, "                CDW1 |= 0x04\n");
    w_puts(w, "            }\n");
    w_puts(w, "            Return (Arg3)\n");
    w_puts(w, "        }\n\n");
}

static void w_usbc_upc_pld(asl_writer *w, const char *indent,
                           const char *hpos, uint32_t group_pos)
{
    w_puts(w, indent);
    w_puts(w, "Name (_UPC, Package (0x04)\n");
    w_puts(w, indent);
    w_puts(w, "{\n");
    w_puts(w, indent);
    w_puts(w, "    0xFF,\n");
    w_puts(w, indent);
    w_puts(w, "    0x09,\n");
    w_puts(w, indent);
    w_puts(w, "    0x00000000,\n");
    w_puts(w, indent);
    w_puts(w, "    0x00000000\n");
    w_puts(w, indent);
    w_puts(w, "})\n");
    w_puts(w, indent);
    w_puts(w, "Name (_PLD, Package (0x01)\n");
    w_puts(w, indent);
    w_puts(w, "{\n");
    w_puts(w, indent);
    w_puts(w, "    ToPLD (\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Revision           = 0x2,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_IgnoreColor        = 0x1,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Red                = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Green              = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Blue               = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Width              = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Height             = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_UserVisible        = 0x1,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Dock               = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Lid                = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Panel              = \"LEFT\",\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_VerticalPosition   = \"CENTER\",\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_HorizontalPosition = \"");
    w_puts(w, hpos);
    w_puts(w, "\",\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Shape              = \"OVAL\",\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_GroupOrientation   = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_GroupToken         = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_GroupPosition      = ");
    w_hex(w, group_pos, 0);
    w_puts(w, ",\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Bay                = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Ejectable          = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_EjectRequired      = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_CabinetNumber      = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_CardCageNumber     = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Reference          = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Rotation           = 0x0,\n");
    w_puts(w, indent);
    w_puts(w, "        PLD_Order              = 0x0)\n");
    w_puts(w, indent);
    w_puts(w, "})\n");
}

static void w_ucm_ports(asl_writer *w)
{
    /* Direct _UPC/_PLD on UCM0 PDO so AppleUcmPdoHasAcpiPld() and UcmTcpciCx initialize cleanly */
    w_usbc_upc_pld(w, "            ", "LEFT", 1u);

    /* Port 0 Type-C connector (left-back) */
    w_puts(w, "            Device (CON0)\n            {\n");
    w_puts(w, "                Name (_ADR, 0x00000000)\n");
    w_usbc_upc_pld(w, "                ", "LEFT", 1u);
    w_puts(w, "            }\n");

    /* Port 1 Type-C connector (left-front) */
    w_puts(w, "            Device (CON1)\n            {\n");
    w_puts(w, "                Name (_ADR, 0x00000001)\n");
    w_usbc_upc_pld(w, "                ", "RIGHT", 2u);
    w_puts(w, "            }\n");
}

static void w_tpm_ppi_dsm(asl_writer *w)
{
    /* Named packages and state for TCG PPI 1.30 / Memory Clear / HINF _DSM.
     * Named device-scope packages match EDK2 Tpm.asl & QEMU hw/acpi/tpm.c to avoid
     * Windows acpi.sys dynamic-package return quirks. */
    w_puts(w, "            Name (PPRQ, 0)\n");
    w_puts(w, "            Name (PPRM, 0)\n");
    w_puts(w, "            Name (LPPR, 0)\n");
    w_puts(w, "            Name (PPRP, 0)\n");
    w_puts(w, "            Name (TPM2, Package (2) { 0, 0 })\n");
    w_puts(w, "            Name (TPM3, Package (3) { 0, 0, 0 })\n");
    w_puts(w, "            Name (TPMN, Package (1) { 0x00 })\n");
    w_puts(w, "            Name (TPMV, Package (2) { 0x01, Package (2) { 0x02, 0x00 } })\n");
    w_puts(w, "            Method (_DSM, 4, Serialized)\n");
    w_puts(w, "            {\n");
    w_puts(w, "                /* TCG Physical Presence Interface Specification 1.30 */\n");
    w_puts(w, "                If (Arg0 == ToUUID (\"3DDDFAA6-361B-4EB4-A424-8D10089D1653\"))\n");
    w_puts(w, "                {\n");
    w_puts(w, "                    Switch (ToInteger (Arg2))\n");
    w_puts(w, "                    {\n");
    w_puts(w, "                        Case (0)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            /* Standard Query: Functions 0..8 supported (0x01FF) */\n");
    w_puts(w, "                            Return (Buffer () { 0xFF, 0x01 })\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Case (1)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            /* Get Physical Presence Interface Version */\n");
    w_puts(w, "                            Return (\"1.3\")\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Case (2)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            /* Submit TPM Operation Request to Pre-OS Environment */\n");
    w_puts(w, "                            If (ObjectType (Arg3) == 4)\n");
    w_puts(w, "                            {\n");
    w_puts(w, "                                If (SizeOf (Arg3) >= 1)\n");
    w_puts(w, "                                {\n");
    w_puts(w, "                                    PPRQ = DerefOf (Index (Arg3, 0))\n");
    w_puts(w, "                                }\n");
    w_puts(w, "                            }\n");
    w_puts(w, "                            ElseIf (ObjectType (Arg3) == 1)\n");
    w_puts(w, "                            {\n");
    w_puts(w, "                                PPRQ = Arg3\n");
    w_puts(w, "                            }\n");
    w_puts(w, "                            ElseIf (ObjectType (Arg3) == 3)\n");
    w_puts(w, "                            {\n");
    w_puts(w, "                                If (SizeOf (Arg3) >= 1)\n");
    w_puts(w, "                                {\n");
    w_puts(w, "                                    PPRQ = ToInteger (Arg3)\n");
    w_puts(w, "                                }\n");
    w_puts(w, "                            }\n");
    w_puts(w, "                            PPRM = 0\n");
    w_puts(w, "                            Return (0)\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Case (3)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            /* Get Pending TPM Operation Requested By the OS */\n");
    w_puts(w, "                            If (ToInteger (Arg1) == 2)\n");
    w_puts(w, "                            {\n");
    w_puts(w, "                                Store (0, Index (TPM3, 0))\n");
    w_puts(w, "                                Store (PPRQ, Index (TPM3, 1))\n");
    w_puts(w, "                                Store (PPRM, Index (TPM3, 2))\n");
    w_puts(w, "                                Return (TPM3)\n");
    w_puts(w, "                            }\n");
    w_puts(w, "                            Store (0, Index (TPM2, 0))\n");
    w_puts(w, "                            Store (PPRQ, Index (TPM2, 1))\n");
    w_puts(w, "                            Return (TPM2)\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Case (4)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            /* Get Platform-Specific Action to Transition to Pre-OS: 2=Reboot */\n");
    w_puts(w, "                            Return (2)\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Case (5)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            /* Return TPM Operation Response to OS Environment */\n");
    w_puts(w, "                            Store (0, Index (TPM3, 0))\n");
    w_puts(w, "                            Store (LPPR, Index (TPM3, 1))\n");
    w_puts(w, "                            Store (PPRP, Index (TPM3, 2))\n");
    w_puts(w, "                            Return (TPM3)\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Case (6)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            /* Submit Preferred User Language: 3=Not Implemented */\n");
    w_puts(w, "                            Return (3)\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Case (7)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            /* Submit TPM Operation Request to Pre-OS Environment 2 */\n");
    w_puts(w, "                            If (ObjectType (Arg3) == 4)\n");
    w_puts(w, "                            {\n");
    w_puts(w, "                                If (SizeOf (Arg3) >= 1)\n");
    w_puts(w, "                                {\n");
    w_puts(w, "                                    PPRQ = DerefOf (Index (Arg3, 0))\n");
    w_puts(w, "                                }\n");
    w_puts(w, "                                If ((ToInteger (Arg1) == 2) && (SizeOf (Arg3) >= 2))\n");
    w_puts(w, "                                {\n");
    w_puts(w, "                                    PPRM = DerefOf (Index (Arg3, 1))\n");
    w_puts(w, "                                }\n");
    w_puts(w, "                                Else\n");
    w_puts(w, "                                {\n");
    w_puts(w, "                                    PPRM = 0\n");
    w_puts(w, "                                }\n");
    w_puts(w, "                            }\n");
    w_puts(w, "                            ElseIf (ObjectType (Arg3) == 1)\n");
    w_puts(w, "                            {\n");
    w_puts(w, "                                PPRQ = Arg3\n");
    w_puts(w, "                                PPRM = 0\n");
    w_puts(w, "                            }\n");
    w_puts(w, "                            ElseIf (ObjectType (Arg3) == 3)\n");
    w_puts(w, "                            {\n");
    w_puts(w, "                                If (SizeOf (Arg3) >= 1)\n");
    w_puts(w, "                                {\n");
    w_puts(w, "                                    PPRQ = ToInteger (Arg3)\n");
    w_puts(w, "                                }\n");
    w_puts(w, "                                PPRM = 0\n");
    w_puts(w, "                            }\n");
    w_puts(w, "                            Return (0)\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Case (8)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            /* Get User Confirmation Status: 4=Allowed, no user confirmation */\n");
    w_puts(w, "                            Return (4)\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Default\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            Return (1)\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                    }\n");
    w_puts(w, "                }\n");
    w_puts(w, "                /* TCG Platform Reset Attack Mitigation (Memory Clear / MOR) */\n");
    w_puts(w, "                If (Arg0 == ToUUID (\"376054ED-CC13-4675-901C-4756D7F2D45D\"))\n");
    w_puts(w, "                {\n");
    w_puts(w, "                    Switch (ToInteger (Arg2))\n");
    w_puts(w, "                    {\n");
    w_puts(w, "                        Case (0)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            /* Standard Query: Functions 0..1 supported (0x03) */\n");
    w_puts(w, "                            Return (Buffer () { 0x03 })\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Case (1)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            /* Memory Clear Request: 0=Success (accepts Package or Integer Arg3) */\n");
    w_puts(w, "                            Return (0)\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Default\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            Return (1)\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                    }\n");
    w_puts(w, "                }\n");
    w_puts(w, "                /* TCG Hardware Information */\n");
    w_puts(w, "                If (Arg0 == ToUUID (\"CF8E16A5-C1E8-4E25-B712-4F54A96702C8\"))\n");
    w_puts(w, "                {\n");
    w_puts(w, "                    Switch (ToInteger (Arg2))\n");
    w_puts(w, "                    {\n");
    w_puts(w, "                        Case (0)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            Return (Buffer () { 0x03 })\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Case (1)\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            If (_STA () == 0x00)\n");
    w_puts(w, "                            {\n");
    w_puts(w, "                                Return (TPMN)\n");
    w_puts(w, "                            }\n");
    w_puts(w, "                            Return (TPMV)\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                        Default\n");
    w_puts(w, "                        {\n");
    w_puts(w, "                            Return (Buffer () { 0x00 })\n");
    w_puts(w, "                        }\n");
    w_puts(w, "                    }\n");
    w_puts(w, "                }\n");
    w_puts(w, "                Return (Buffer () { 0x00 })\n");
    w_puts(w, "            }\n");
}

static void w_qword_mem(asl_writer *w, const char *indent, const char *usage,
                        uint64_t min_addr, uint64_t tra, uint64_t length)
{
    uint64_t max_addr = min_addr + length - 1u;
    w_puts(w, indent);
    w_puts(w, "QWordMemory (");
    w_puts(w, usage);
    w_puts(w, ", PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,\n");
    w_puts(w, indent);
    w_puts(w, "    0x0000000000000000,\n");
    w_puts(w, indent);
    w_puts(w, "    ");
    w_hex(w, min_addr, 16);
    w_puts(w, ",\n");
    w_puts(w, indent);
    w_puts(w, "    ");
    w_hex(w, max_addr, 16);
    w_puts(w, ",\n");
    w_puts(w, indent);
    w_puts(w, "    ");
    w_hex(w, tra, 16);
    w_puts(w, ",\n");
    w_puts(w, indent);
    w_puts(w, "    ");
    w_hex(w, length, 16);
    w_puts(w, ")\n");
}

static void emit_oem_trimmed(asl_writer *w, const char *src, size_t max_len,
                             const char *fallback)
{
    size_t len = 0;
    for (size_t i = 0; i < max_len; i++) {
        if (src[i] == '\0')
            break;
        len = i + 1u;
    }
    while (len > 0 && src[len - 1u] == ' ')
        len--;
    if (len == 0)
        w_puts(w, fallback);
    else
        w_putn(w, src, len);
}

static void w_accel_device(asl_writer *w, const asi_soc_topology *topo, const asi_accel_desc *dev)
{
    if (!dev || !dev->present || !dev->name || !dev->hid)
        return;
    w_puts(w, "\n        Device (");
    w_puts(w, dev->name);
    w_puts(w, ")\n        {\n");
    w_puts(w, "            Name (_HID, \"");
    w_puts(w, dev->hid);
    w_puts(w, "\")\n");
    if (dev->cid && dev->cid[0]) {
        w_puts(w, "            Name (_CID, \"");
        w_puts(w, dev->cid);
        w_puts(w, "\")\n");
    }
    w_puts(w, "            Name (_UID, ");
    w_dec(w, dev->uid);
    w_puts(w, ")\n");
    w_puts(w, "            Name (_CCA, ");
    w_dec(w, dev->cca ? 1u : 0u);
    w_puts(w, ")\n");

    bool has_crs = false;
    for (uint32_t i = 0; i < dev->nbars && i < ASI_ACPI_MAX_ACCEL_BARS; i++) {
        if (dev->bars[i].size > 0) {
            has_crs = true;
            break;
        }
    }
    if (!has_crs) {
        for (uint32_t i = 0; i < dev->nirqs && i < ASI_ACPI_MAX_ACCEL_IRQS; i++) {
            if (dev->irqs[i] != 0) {
                has_crs = true;
                break;
            }
        }
    }

    if (has_crs) {
        w_puts(w, "            Name (_CRS, ResourceTemplate ()\n            {\n");
        for (uint32_t i = 0; i < dev->nbars && i < ASI_ACPI_MAX_ACCEL_BARS; i++) {
            if (dev->bars[i].size > 0) {
                w_qword_mem(w, "                ", "ResourceConsumer",
                            dev->bars[i].base, 0, dev->bars[i].size);
            }
        }
        for (uint32_t i = 0; i < dev->nirqs && i < ASI_ACPI_MAX_ACCEL_IRQS; i++) {
            if (dev->irqs[i] != 0) {
                w_puts(w, "                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { ");
                w_dec(w, dev->irqs[i]);
                w_puts(w, " }\n");
            }
        }
        w_puts(w, "            })\n");
    }

    if (dev->enabled) {
        w_puts(w, "            Method (_STA, 0, NotSerialized) { Return (0x0F) }\n");
    } else if (topo->el2_sensor.present && dev->awfl_mask != 0) {
        w_puts(w, "            Method (_STA, 0, NotSerialized)\n            {\n");
        w_puts(w, "                If ((\\_SB.AWFL & ");
        w_hex(w, dev->awfl_mask, 8);
        w_puts(w, ") == 0)\n                {\n");
        w_puts(w, "                    Return (0x00)\n");
        w_puts(w, "                }\n");
        w_puts(w, "                Return (0x0F)\n");
        w_puts(w, "            }\n");
    } else {
        w_puts(w, "            Method (_STA, 0, NotSerialized) { Return (0x00) }\n");
    }
    w_puts(w, "        }\n");
}

int64_t asi_build_dsdt_asl(char *buf, size_t cap, const asi_soc_topology *topo)
{
    if (!buf || cap < 2u || !topo)
        return ASI_ACPI_E_INVAL;

    asi_cpu_desc cpus[ASI_ACPI_MAX_CPUS];
    int64_t n = asi_topology_expand_cpus(topo, cpus, ASI_ACPI_MAX_CPUS);
    if (n <= 0)
        return (n < 0) ? n : ASI_ACPI_E_INVAL;
    uint32_t ncpus = (uint32_t)n;

    for (uint32_t i = 0; i < topo->npcie; i++) {
        const asi_pcie_desc *p = &topo->pcie[i];
        if (p->ecam_base == 0 || p->ecam_size == 0 || p->bus_min > p->bus_max)
            return ASI_ACPI_E_INVAL;
        if (p->mmio32_size > 0 && p->mmio32_host < p->mmio32_bus)
            return ASI_ACPI_E_INVAL;
    }

    asl_writer w = { .buf = buf, .cap = cap, .len = 0, .overflow = false };
    buf[0] = '\0';

    /* Header comment & DefinitionBlock */
    w_puts(&w, "/* Auto-generated dynamic DSDT for ");
    w_puts(&w, topo->soc_name ? topo->soc_name : "Apple Silicon");
    w_puts(&w, " */\n");
    w_puts(&w, "DefinitionBlock (\"DSDT.aml\", \"DSDT\", 2, \"");
    emit_oem_trimmed(&w, topo->oem.oem_id, 6, "APPLE");
    w_puts(&w, "\", \"");
    emit_oem_trimmed(&w, topo->oem.oem_table_id, 8, "ASIW11");
    w_puts(&w, "\", ");
    w_hex(&w, topo->oem.oem_revision ? topo->oem.oem_revision : 1u, 0);
    w_puts(&w, ")\n{\n");
    w_puts(&w, "    Scope (\\_SB)\n    {\n");

    /* EL2 Unified Sensor/Control MMIO Page (0xF4008000, disjoint from TPM0 [0xF4000000..0xF4007FFF])
     * and patchable AWFL DWord for dynamic optional-device _STA gating by AsiWinAcpiDxe. */
    if (topo->el2_sensor.present) {
        uint64_t senr_base = topo->el2_sensor.base ? topo->el2_sensor.base
                                                   : ASI_EL2_SENSOR_MMIO_BASE;
        w_puts(&w, "        Name (AWFL, ");
        w_hex(&w, ASI_ACPI_AWFL_MARKER, 8);
        w_puts(&w, ")\n");
        w_puts(&w, "        OperationRegion (SENR, SystemMemory, ");
        w_hex(&w, senr_base, 16);
        w_puts(&w, ", ");
        w_hex(&w, ASI_EL2_SENSOR_OPREG_SIZE, 8);
        w_puts(&w, ")\n");
        w_puts(&w, "        Field (SENR, DWordAcc, NoLock, Preserve)\n        {\n");
        w_puts(&w, "            BLDP,   32,\n");
        w_puts(&w, "            BLKB,   32,\n");
        w_puts(&w, "            ALSL,   32,\n");
        w_puts(&w, "            SCAP,   32,\n");
        w_puts(&w, "            LIDC,   32,\n");
        w_puts(&w, "            HANG,   32,\n");
        w_puts(&w, "            TMPC,   32,\n");
        w_puts(&w, "            TMPG,   32,\n");
        w_puts(&w, "            TMPB,   32,\n");
        w_puts(&w, "            ACON,   32,\n");
        w_puts(&w, "            EVTS,   32,\n");
        w_puts(&w, "            Offset (0x30),\n");
        w_puts(&w, "            AMIC,   32,\n");
        w_puts(&w, "            ASTS,   32,\n");
        w_puts(&w, "            Offset (0x40),\n");
        w_puts(&w, "            FLGL,   32,\n");
        w_puts(&w, "            FLGH,   32\n");
        w_puts(&w, "        }\n\n");
    }

    /* Platform-Wide OSPM Capabilities (\_SB._OSC): grants CPPC/CPPCv2/FlexibleAddrSpace (0x4060). */
    if (topo->enable_s0ix || topo->enable_cppc) {
        w_sb_osc(&w, topo->enable_cppc);
    }

    /* Processor container hierarchy: DIE0 -> CLU0..N -> CPU0..F */
    w_puts(&w, "        Device (DIE0)\n        {\n");
    w_puts(&w, "            Name (_HID, \"ACPI0010\")\n");
    w_puts(&w, "            Name (_UID, 0)\n\n");

    for (uint32_t c = 0; c < topo->nclusters; c++) {
        w_puts(&w, "            Device (CLU");
        w_dec(&w, c);
        w_puts(&w, ")\n            {\n");
        w_puts(&w, "                Name (_HID, \"ACPI0010\")\n");
        w_puts(&w, "                Name (_UID, ");
        w_dec(&w, c + 1u);
        w_puts(&w, ")\n");

        for (uint32_t i = 0; i < ncpus; i++) {
            if (cpus[i].cluster != c)
                continue;
            w_puts(&w, "                Device (");
            w_cpu_name(&w, cpus[i].uid);
            w_puts(&w, ")\n                {\n");
            w_puts(&w, "                    Name (_HID, \"ACPI0007\")\n");
            w_puts(&w, "                    Name (_UID, ");
            w_dec(&w, cpus[i].uid);
            w_puts(&w, ")\n");
            w_puts(&w, "                    Method (_STA, 0, NotSerialized) { Return (0x0F) }\n");
            if (topo->enable_s0ix)
                w_cpu_lpi(&w);
            if (topo->enable_cppc) {
                w_cpu_cpc(&w, cpus[i].uid, topo->cppc_base, &topo->clusters[c].cppc);
                if (topo->cppc_emit_psd && topo->clusters[c].cppc.highest_perf > 0u)
                    w_cpu_psd(&w, topo->clusters[c].cluster_id, topo->clusters[c].ncores);
            }
            w_puts(&w, "                }\n");
        }
        w_puts(&w, "            }\n");
    }
    w_puts(&w, "        }\n");

    /* UART Console (COM0) */
    if (topo->has_uart && topo->uart.base != 0 && topo->uart.size != 0) {
        const char *hid = (topo->uart.hid && topo->uart.hid[0]) ? topo->uart.hid : "APPL8900";
        w_puts(&w, "\n        Device (COM0)\n        {\n");
        w_puts(&w, "            Name (_HID, \"");
        w_puts(&w, hid);
        w_puts(&w, "\")\n");
        w_puts(&w, "            Name (_UID, 0)\n");
        w_puts(&w, "            Name (_CRS, ResourceTemplate ()\n            {\n");
        w_qword_mem(&w, "                ", "ResourceConsumer",
                    topo->uart.base, 0, (uint64_t)topo->uart.size);
        if (topo->uart.irq != 0) {
            w_puts(&w, "                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { ");
            w_dec(&w, topo->uart.irq);
            w_puts(&w, " }\n");
        }
        w_puts(&w, "            })\n");
        w_puts(&w, "            Method (_STA, 0, NotSerialized) { Return (");
        w_puts(&w, topo->uart.disabled ? "0x00" : "0x0F");
        w_puts(&w, ") }\n");
        w_puts(&w, "        }\n");
    }

    /* PCIe Root Complexes (PCI0..N) with _TRA = host - bus, NonCacheable (nGnRE-safe) */
    for (uint32_t i = 0; i < topo->npcie; i++) {
        const asi_pcie_desc *p = &topo->pcie[i];
        uint32_t bus_len = (uint32_t)p->bus_max - (uint32_t)p->bus_min + 1u;
        uint64_t mmio32_tra = p->mmio32_host - p->mmio32_bus;

        w_puts(&w, "\n        Device (PCI");
        w_dec(&w, i);
        w_puts(&w, ")\n        {\n");
        w_puts(&w, "            Name (_HID, \"PNP0A08\")\n");
        w_puts(&w, "            Name (_CID, \"PNP0A03\")\n");
        w_puts(&w, "            Name (_SEG, ");
        w_dec(&w, p->segment);
        w_puts(&w, ")\n");
        w_puts(&w, "            Name (_BBN, ");
        w_dec(&w, p->bus_min);
        w_puts(&w, ")\n");
        w_puts(&w, "            Name (_UID, \"PCI");
        w_dec(&w, i);
        w_puts(&w, "\")\n");
        w_puts(&w, "            Name (_CCA, 1)\n");
        w_puts(&w, "            Method (_STA, 0, NotSerialized) { Return (0x0F) }\n");
        w_puts(&w, "            Method (_CBA, 0, NotSerialized) { Return (");
        w_hex(&w, p->ecam_base, 16);
        w_puts(&w, ") }\n");

        /* Standard PCIe _OSC granting PME, AER, PCIe capability structure, LTR */
        w_puts(&w, "            Method (_OSC, 4, Serialized)\n            {\n");
        w_puts(&w, "                CreateDWordField (Arg3, 0, CDW1)\n");
        w_puts(&w, "                If (Arg0 == ToUUID (\"33DB4D5B-1FF7-401C-9657-7441C03DD766\"))\n");
        w_puts(&w, "                {\n");
        w_puts(&w, "                    CreateDWordField (Arg3, 8, CDW3)\n");
        w_puts(&w, "                    If (Arg1 != 1)\n");
        w_puts(&w, "                    {\n");
        w_puts(&w, "                        CDW1 |= 0x08\n");
        w_puts(&w, "                    }\n");
        w_puts(&w, "                    Local0 = CDW3\n");
        w_puts(&w, "                    CDW3 &= 0x3C\n");
        w_puts(&w, "                    If (Local0 != CDW3)\n");
        w_puts(&w, "                    {\n");
        w_puts(&w, "                        CDW1 |= 0x10\n");
        w_puts(&w, "                    }\n");
        w_puts(&w, "                }\n");
        w_puts(&w, "                Else\n");
        w_puts(&w, "                {\n");
        w_puts(&w, "                    CDW1 |= 0x04\n");
        w_puts(&w, "                }\n");
        w_puts(&w, "                Return (Arg3)\n");
        w_puts(&w, "            }\n");

        w_puts(&w, "            Name (_CRS, ResourceTemplate ()\n            {\n");
        w_puts(&w, "                WordBusNumber (ResourceProducer, MinFixed, MaxFixed, PosDecode,\n");
        w_puts(&w, "                    0x0000,\n");
        w_puts(&w, "                    ");
        w_hex(&w, p->bus_min, 4);
        w_puts(&w, ",\n");
        w_puts(&w, "                    ");
        w_hex(&w, p->bus_max, 4);
        w_puts(&w, ",\n");
        w_puts(&w, "                    0x0000,\n");
        w_puts(&w, "                    ");
        w_hex(&w, bus_len, 4);
        w_puts(&w, ")\n");

        if (p->mmio32_size > 0) {
            w_qword_mem(&w, "                ", "ResourceProducer",
                        p->mmio32_bus, mmio32_tra, p->mmio32_size);
        }
        if (p->mmio64_size > 0) {
            w_qword_mem(&w, "                ", "ResourceProducer",
                        p->mmio64_base, 0, p->mmio64_size);
        }
        w_puts(&w, "            })\n");

        /* Reserve ECAM space so OS never overlaps BARs onto ECAM */
        w_puts(&w, "            Device (RES");
        w_dec(&w, i);
        w_puts(&w, ")\n            {\n");
        w_puts(&w, "                Name (_HID, \"PNP0C02\")\n");
        w_puts(&w, "                Name (_UID, ");
        w_dec(&w, i);
        w_puts(&w, ")\n");
        w_puts(&w, "                Name (_CRS, ResourceTemplate ()\n                {\n");
        w_qword_mem(&w, "                    ", "ResourceConsumer",
                    p->ecam_base, 0, p->ecam_size);
        w_puts(&w, "                })\n");
        w_puts(&w, "                Method (_STA, 0, NotSerialized) { Return (0x0F) }\n");
        w_puts(&w, "            }\n");
        w_puts(&w, "        }\n");
    }

    /* Platform & Apple Silicon device stubs (XHC1..2, AINP, ANS0, AGX0, AUD0, PEP0, SMC0, UCM0, CAM0, ATC0..1) */
    for (uint32_t s = 0; s < topo->nstubs && s < ASI_ACPI_MAX_STUBS; s++) {
        const asi_device_stub *st = &topo->stubs[s];
        if (!st->name || !st->hid)
            continue;
        w_puts(&w, "\n        Device (");
        w_puts(&w, st->name);
        w_puts(&w, ")\n        {\n");
        w_puts(&w, "            Name (_HID, \"");
        w_puts(&w, st->hid);
        w_puts(&w, "\")\n");
        if (st->cid && st->cid[0]) {
            w_puts(&w, "            Name (_CID, \"");
            w_puts(&w, st->cid);
            w_puts(&w, "\")\n");
        }
        w_puts(&w, "            Name (_UID, ");
        w_dec(&w, st->uid);
        w_puts(&w, ")\n");
        w_puts(&w, "            Name (_CCA, ");
        w_dec(&w, st->cca ? 1u : 0u);
        w_puts(&w, ")\n");
        if (st->mmio_size > 0 || st->mmio2_size > 0 ||
            st->mmio3_size > 0 || st->mmio4_size > 0 ||
            st->mmio5_size > 0 || st->mmio6_size > 0 ||
            st->mmio7_size > 0 ||
            st->irq != 0 || st->irq2 != 0) {
            w_puts(&w, "            Name (_CRS, ResourceTemplate ()\n            {\n");
            if (st->mmio_size > 0) {
                w_qword_mem(&w, "                ", "ResourceConsumer",
                            st->mmio_base, 0, st->mmio_size);
            }
            if (st->mmio2_size > 0) {
                w_qword_mem(&w, "                ", "ResourceConsumer",
                            st->mmio2_base, 0, st->mmio2_size);
            }
            if (st->mmio3_size > 0) {
                w_qword_mem(&w, "                ", "ResourceConsumer",
                            st->mmio3_base, 0, st->mmio3_size);
            }
            if (st->mmio4_size > 0) {
                w_qword_mem(&w, "                ", "ResourceConsumer",
                            st->mmio4_base, 0, st->mmio4_size);
            }
            if (st->mmio5_size > 0) {
                w_qword_mem(&w, "                ", "ResourceConsumer",
                            st->mmio5_base, 0, st->mmio5_size);
            }
            if (st->mmio6_size > 0) {
                w_qword_mem(&w, "                ", "ResourceConsumer",
                            st->mmio6_base, 0, st->mmio6_size);
            }
            if (st->mmio7_size > 0) {
                w_qword_mem(&w, "                ", "ResourceConsumer",
                            st->mmio7_base, 0, st->mmio7_size);
            }
            if (st->irq != 0) {
                w_puts(&w, "                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { ");
                w_dec(&w, st->irq);
                w_puts(&w, " }\n");
            }
            if (st->irq2 != 0) {
                w_puts(&w, "                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { ");
                w_dec(&w, st->irq2);
                w_puts(&w, " }\n");
            }
            w_puts(&w, "            })\n");
        }
        if (st->enabled) {
            w_puts(&w, "            Method (_STA, 0, NotSerialized) { Return (0x0F) }\n");
        } else if (topo->el2_sensor.present && st->awfl_mask != 0) {
            w_puts(&w, "            Method (_STA, 0, NotSerialized)\n            {\n");
            w_puts(&w, "                If ((\\_SB.AWFL & ");
            w_hex(&w, st->awfl_mask, 8);
            w_puts(&w, ") == 0)\n                {\n");
            w_puts(&w, "                    Return (0x00)\n");
            w_puts(&w, "                }\n");
            w_puts(&w, "                Return (0x0F)\n");
            w_puts(&w, "            }\n");
        } else {
            w_puts(&w, "            Method (_STA, 0, NotSerialized) { Return (0x00) }\n");
        }
        if (asi_strcmp(st->name, "UCM0") == 0) {
            w_ucm_ports(&w);
        }
        w_puts(&w, "        }\n");
    }

    /* Opt-in Hardware Media Engine (MED0) & Apple Neural Engine (ANE0) */
    w_accel_device(&w, topo, &topo->media);
    w_accel_device(&w, topo, &topo->ane);

    /* CRB fTPM 2.0 (TPM0): _STA dynamically controlled by DWord TPMF (0x54504D30=off, 0x54504D31=on)
     * so AsiWinAcpiDxe can enable TPM0 in-place when FDT exposes tpm@f4000000 without breaking
     * WinPE / L3 boots when EL2 TPM is disabled. */
    if (topo->tpm.present) {
        uint64_t tpm_base = topo->tpm.base ? topo->tpm.base : ASI_TPM2_DEFAULT_BASE;
        uint64_t tpm_size = topo->tpm.size ? topo->tpm.size : ASI_TPM2_DEFAULT_SIZE;
        w_puts(&w, "\n        Device (TPM0)\n        {\n");
        w_puts(&w, "            Name (_HID, \"MSFT0101\")\n");
        w_puts(&w, "            Name (_UID, 0)\n");
        w_puts(&w, "            Name (_STR, Unicode (\"Apple Silicon CRB TPM 2.0\"))\n");
        w_puts(&w, "            Name (_CRS, ResourceTemplate ()\n            {\n");
        w_qword_mem(&w, "                ", "ResourceConsumer",
                    tpm_base, 0, tpm_size);
        w_puts(&w, "            })\n");
        w_puts(&w, "            Name (TPMF, ");
        w_puts(&w, topo->tpm.enabled ? "0x54504D31" : "0x54504D30");
        w_puts(&w, ")\n");
        w_puts(&w, "            Method (_STA, 0, NotSerialized)\n            {\n");
        w_puts(&w, "                If (TPMF == 0x54504D31)\n                {\n");
        w_puts(&w, "                    Return (0x0F)\n");
        w_puts(&w, "                }\n");
        w_puts(&w, "                Return (0x00)\n");
        w_puts(&w, "            }\n");
        w_tpm_ppi_dsm(&w);
        w_puts(&w, "        }\n");
    }

    /* EL2 Unified Sensor/Control ACPI devices: TZ00 (ThermalZone), LID0 (PNP0C0D),
     * ADP0 (ACPI0003 AC Adapter), GED0 (ACPI0013).
     * Intentionally omits BAT0 (PNP0C0A, owned by SMC0 Battery Miniclass) and ACPI0008 (ALS is
     * exposed via Windows inbox SensorsHid.dll VHF HID Sensor Collection in AppleInput). */
    if (topo->el2_sensor.present) {
        uint32_t ged_irq = topo->el2_sensor.ged_irq ? topo->el2_sensor.ged_irq
                                                    : ASI_GIC_PLAT_GED0_SPI;
        const asi_device_stub *smc_stub = NULL;
        for (uint32_t s = 0; s < topo->nstubs && s < ASI_ACPI_MAX_STUBS; s++) {
            if (topo->stubs[s].name && asi_strcmp(topo->stubs[s].name, "SMC0") == 0) {
                smc_stub = &topo->stubs[s];
                break;
            }
        }

        uint32_t tz_crt = topo->el2_sensor.tz_crt ? topo->el2_sensor.tz_crt : 3832u;
        uint32_t tz_hot = topo->el2_sensor.tz_hot ? topo->el2_sensor.tz_hot : 3782u;
        uint32_t tz_psv = topo->el2_sensor.tz_psv ? topo->el2_sensor.tz_psv : 3682u;

        w_puts(&w, "\n        ThermalZone (TZ00)\n        {\n");
        w_puts(&w, "            Name (_TZP, 50)\n");
        w_puts(&w, "            Name (_CRT, "); w_dec(&w, tz_crt); w_puts(&w, ")\n");
        w_puts(&w, "            Name (_HOT, "); w_dec(&w, tz_hot); w_puts(&w, ")\n");
        w_puts(&w, "            Name (_PSV, "); w_dec(&w, tz_psv); w_puts(&w, ")\n");
        w_puts(&w, "            Name (_TC1, 1)\n");
        w_puts(&w, "            Name (_TC2, 2)\n");
        w_puts(&w, "            Name (_TSP, 50)\n");
        w_puts(&w, "            Name (_PSL, Package ()\n            {\n");
        for (uint32_t i = 0; i < ncpus; i++) {
            w_puts(&w, "                \\_SB.DIE0.CLU");
            w_dec(&w, cpus[i].cluster);
            w_putc(&w, '.');
            w_cpu_name(&w, cpus[i].uid);
            w_puts(&w, (i + 1u < ncpus) ? ",\n" : "\n");
        }
        w_puts(&w, "            })\n");
        w_puts(&w, "            Method (_TMP, 0, NotSerialized)\n            {\n");
        w_puts(&w, "                Local0 = \\_SB.TMPC\n");
        w_puts(&w, "                If ((Local0 < 2732) || (Local0 > 4032))\n                {\n");
        w_puts(&w, "                    Return (3082)\n");
        w_puts(&w, "                }\n");
        w_puts(&w, "                Return (Local0)\n");
        w_puts(&w, "            }\n");
        w_puts(&w, "        }\n");

        w_puts(&w, "\n        Device (LID0)\n        {\n");
        w_puts(&w, "            Name (_HID, \"PNP0C0D\")\n");
        w_puts(&w, "            Name (_UID, 0)\n");
        w_puts(&w, "            Method (_STA, 0, NotSerialized) { Return (0x0F) }\n");
        w_puts(&w, "            Method (_LID, 0, NotSerialized)\n            {\n");
        w_puts(&w, "                If (\\_SB.LIDC == 1)\n                {\n");
        w_puts(&w, "                    Return (0)\n");
        w_puts(&w, "                }\n");
        w_puts(&w, "                Return (1)\n");
        w_puts(&w, "            }\n");
        w_puts(&w, "        }\n");

        w_puts(&w, "\n        Device (PWRB)\n        {\n");
        w_puts(&w, "            Name (_HID, \"PNP0C0C\")\n");
        w_puts(&w, "            Name (_UID, 0)\n");
        w_puts(&w, "            Method (_STA, 0, NotSerialized) { Return (0x0F) }\n");
        w_puts(&w, "        }\n");

        w_puts(&w, "\n        Device (ADP0)\n        {\n");
        w_puts(&w, "            Name (_HID, \"ACPI0003\")\n");
        w_puts(&w, "            Name (_UID, 0)\n");
        w_puts(&w, "            Name (_PCL, Package () { \\_SB })\n");
        w_puts(&w, "            Method (_STA, 0, NotSerialized) { Return (0x0F) }\n");
        w_puts(&w, "            Method (_PSR, 0, NotSerialized)\n            {\n");
        w_puts(&w, "                If (\\_SB.ACON != 0)\n                {\n");
        w_puts(&w, "                    Return (1)\n");
        w_puts(&w, "                }\n");
        w_puts(&w, "                Return (0)\n");
        w_puts(&w, "            }\n");
        w_puts(&w, "        }\n");

        w_puts(&w, "\n        Device (GED0)\n        {\n");
        w_puts(&w, "            Name (_HID, \"ACPI0013\")\n");
        w_puts(&w, "            Name (_UID, 0)\n");
        w_puts(&w, "            Name (_CRS, ResourceTemplate ()\n            {\n");
        w_puts(&w, "                Interrupt (ResourceConsumer, Edge, ActiveHigh, ExclusiveAndWake) { ");
        w_dec(&w, ged_irq);
        w_puts(&w, " }\n");
        w_puts(&w, "            })\n");
        w_puts(&w, "            Method (_STA, 0, NotSerialized) { Return (0x0F) }\n");
        w_puts(&w, "            Method (_EVT, 1, Serialized)\n            {\n");
        w_puts(&w, "                If (Arg0 == ");
        w_dec(&w, ged_irq);
        w_puts(&w, ")\n                {\n");
        w_puts(&w, "                    Local0 = \\_SB.EVTS\n");
        w_puts(&w, "                    \\_SB.EVTS = Local0\n");
        w_puts(&w, "                    If ((Local0 & 0x01) != 0)\n                    {\n");
        w_puts(&w, "                        Notify (\\_SB.LID0, 0x80)\n");
        w_puts(&w, "                    }\n");
        w_puts(&w, "                    If ((Local0 & 0x02) != 0)\n                    {\n");
        w_puts(&w, "                        Notify (\\_SB.ADP0, 0x80)\n");
        if (smc_stub) {
            if (smc_stub->enabled) {
                w_puts(&w, "                        Notify (\\_SB.SMC0, 0x80)\n");
            } else if (smc_stub->awfl_mask != 0) {
                w_puts(&w, "                        If ((\\_SB.AWFL & ");
                w_hex(&w, smc_stub->awfl_mask, 8);
                w_puts(&w, ") != 0)\n                        {\n");
                w_puts(&w, "                            Notify (\\_SB.SMC0, 0x80)\n");
                w_puts(&w, "                        }\n");
            }
        }
        w_puts(&w, "                    }\n");
        w_puts(&w, "                    If ((Local0 & 0x04) != 0)\n                    {\n");
        w_puts(&w, "                        Notify (\\_SB.TZ00, 0x80)\n");
        w_puts(&w, "                    }\n");
        w_puts(&w, "                    If ((Local0 & 0x08) != 0)\n                    {\n");
        w_puts(&w, "                        Notify (\\_SB.PWRB, 0x80)\n");
        w_puts(&w, "                    }\n");
        w_puts(&w, "                }\n");
        w_puts(&w, "            }\n");
        w_puts(&w, "        }\n");
    }

    w_puts(&w, "    }\n}\n");

    if (w.overflow)
        return ASI_ACPI_E_SMALL;
    return (int64_t)w.len;
}
