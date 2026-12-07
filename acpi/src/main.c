/* SPDX-License-Identifier: MIT
 *
 * main.c — CLI driver for asi-acpigen (Dynamic Multi-SoC ACPI Table Generator).
 *
 * Usage:
 *   asi-acpigen list
 *   asi-acpigen emit -p <profile> -d <out_dir> [--psci smc|hvc] [--timers arm|ntasp]
 *   asi-acpigen <madt|pptt|gtdt|fadt|mcfg|dbg2|dsdt> -p <profile> -o <file> [--psci ...] [--timers ...]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "asi_acpi.h"

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s list\n"
            "  %s emit -p <profile> -d <out_dir> [--psci smc|hvc] [--timers arm|ntasp]"
            " [--enable-tpm] [--enable-cam] [--enable-media] [--enable-ane] [--enable-s0ix]"
            " [--enable-cppc] [--enable-dp-altmode] [--enable-atc0-unsafe] [--enable-vuart]\n"
            "  %s <madt|pptt|gtdt|fadt|mcfg|dbg2|spcr|tpm2|dsdt> -p <profile> -o <file>"
            " [--psci smc|hvc] [--timers arm|ntasp] [--enable-tpm] [--enable-cam]"
            " [--enable-media] [--enable-ane] [--enable-s0ix] [--enable-cppc]"
            " [--enable-dp-altmode] [--enable-atc0-unsafe] [--enable-vuart]\n",
            prog, prog, prog);
}

static int write_file_bytes(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        perror(path);
        return -1;
    }
    if (fwrite(data, 1, len, f) != len || fclose(f) != 0) {
        perror(path);
        return -1;
    }
    return 0;
}

static int emit_one(const char *table, const asi_soc_topology *topo, const char *out_path)
{
    static uint8_t bin_buf[16384];
    static char    asl_buf[262144];
    int64_t n = ASI_ACPI_E_INVAL;

    if (strcmp(table, "dsdt") == 0) {
        n = asi_build_dsdt_asl(asl_buf, sizeof asl_buf, topo);
        if (n < 0) {
            fprintf(stderr, "error: failed to generate dsdt for %s (rc=%lld)\n",
                    topo->name, (long long)n);
            return 1;
        }
        if (write_file_bytes(out_path, asl_buf, (size_t)n) != 0)
            return 1;
        printf("%-5s %-12s -> %s (%lld bytes)\n", table, topo->name, out_path, (long long)n);
        return 0;
    }

    if (strcmp(table, "madt") == 0)
        n = asi_build_madt(bin_buf, sizeof bin_buf, topo);
    else if (strcmp(table, "pptt") == 0)
        n = asi_build_pptt(bin_buf, sizeof bin_buf, topo);
    else if (strcmp(table, "gtdt") == 0)
        n = asi_build_gtdt(bin_buf, sizeof bin_buf, topo);
    else if (strcmp(table, "fadt") == 0)
        n = asi_build_fadt(bin_buf, sizeof bin_buf, topo);
    else if (strcmp(table, "mcfg") == 0)
        n = asi_build_mcfg(bin_buf, sizeof bin_buf, topo);
    else if (strcmp(table, "dbg2") == 0)
        n = asi_build_dbg2(bin_buf, sizeof bin_buf, topo);
    else if (strcmp(table, "spcr") == 0)
        n = asi_build_spcr(bin_buf, sizeof bin_buf, topo);
    else if (strcmp(table, "tpm2") == 0)
        n = asi_build_tpm2(bin_buf, sizeof bin_buf, topo);
    else {
        fprintf(stderr, "error: unknown table '%s'\n", table);
        return 2;
    }

    if (n < 0) {
        fprintf(stderr, "error: failed to generate %s for %s (rc=%lld)\n",
                table, topo->name, (long long)n);
        return 1;
    }
    if (write_file_bytes(out_path, bin_buf, (size_t)n) != 0)
        return 1;

    printf("%-5s %-12s -> %s (%lld bytes)\n", table, topo->name, out_path, (long long)n);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage(argv[0]);
        return 2;
    }

    if (strcmp(argv[1], "list") == 0) {
        for (size_t i = 0; i < asi_profile_count(); i++) {
            const asi_soc_topology *p = asi_profile_at(i);
            uint64_t gicd = 0, gicr = 0;
            asi_acpi_resolve_gicv3_window(p->vaddr_bits, &gicd, &gicr);
            if (p->gicd_override) gicd = p->gicd_override;
            if (p->gicr_override) gicr = p->gicr_override;
            printf("%-12s %2u cores (%u clusters)  PA=%2u-bit  GICD=0x%llx  GICR=0x%llx  %s\n",
                   p->name,
                   asi_topology_cpu_count(p),
                   p->nclusters,
                   p->vaddr_bits,
                   (unsigned long long)gicd,
                   (unsigned long long)gicr,
                   p->soc_name);
        }
        return 0;
    }

    const char *cmd      = argv[1];
    const char *prof_arg = "t6041-16c";
    const char *out_path = NULL;
    const char *out_dir  = NULL;
    const char *psci_arg   = NULL;
    const char *tmr_arg    = NULL;
    bool        enable_tpm         = false;
    bool        enable_cam         = false;
    bool        enable_media       = false;
    bool        enable_ane         = false;
    bool        enable_s0ix        = false;
    bool        enable_cppc        = false;
    bool        enable_dp_altmode  = false;
    bool        enable_atc0_unsafe = false;
    bool        enable_vuart       = false;

    for (int i = 2; i < argc; i++) {
        if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--profile") == 0) && i + 1 < argc) {
            prof_arg = argv[++i];
        } else if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--out") == 0) && i + 1 < argc) {
            out_path = argv[++i];
        } else if ((strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--dir") == 0) && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (strcmp(argv[i], "--psci") == 0 && i + 1 < argc) {
            psci_arg = argv[++i];
        } else if (strcmp(argv[i], "--timers") == 0 && i + 1 < argc) {
            tmr_arg = argv[++i];
        } else if (strcmp(argv[i], "--enable-tpm") == 0) {
            enable_tpm = true;
        } else if (strcmp(argv[i], "--enable-cam") == 0) {
            enable_cam = true;
        } else if (strcmp(argv[i], "--enable-media") == 0) {
            enable_media = true;
        } else if (strcmp(argv[i], "--enable-ane") == 0) {
            enable_ane = true;
        } else if (strcmp(argv[i], "--enable-s0ix") == 0) {
            enable_s0ix = true;
        } else if (strcmp(argv[i], "--enable-cppc") == 0) {
            enable_cppc = true;
        } else if (strcmp(argv[i], "--enable-dp-altmode") == 0) {
            enable_dp_altmode = true;
        } else if (strcmp(argv[i], "--enable-atc0-unsafe") == 0) {
            enable_atc0_unsafe = true;
        } else if (strcmp(argv[i], "--enable-vuart") == 0) {
            enable_vuart = true;
        } else {
            fprintf(stderr, "error: unknown or incomplete option '%s'\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    const asi_soc_topology *base = asi_profile_find(prof_arg);
    if (!base) {
        fprintf(stderr, "error: unknown profile '%s' (run '%s list')\n", prof_arg, argv[0]);
        return 2;
    }

    /* Copy into mutable topology to apply any runtime CLI overrides. */
    asi_soc_topology topo = *base;

    if (psci_arg) {
        if (strcmp(psci_arg, "smc") == 0)
            asi_topology_set_psci_conduit(&topo, ASI_PSCI_SMC);
        else if (strcmp(psci_arg, "hvc") == 0)
            asi_topology_set_psci_conduit(&topo, ASI_PSCI_HVC);
        else {
            fprintf(stderr, "error: invalid --psci '%s' (expected smc or hvc)\n", psci_arg);
            return 2;
        }
    }

    if (tmr_arg) {
        if (strcmp(tmr_arg, "arm") == 0)
            asi_topology_set_timer_preset(&topo, ASI_TIMER_STANDARD_ARM);
        else if (strcmp(tmr_arg, "ntasp") == 0)
            asi_topology_set_timer_preset(&topo, ASI_TIMER_NTASP);
        else {
            fprintf(stderr, "error: invalid --timers '%s' (expected arm or ntasp)\n", tmr_arg);
            return 2;
        }
    }

    if (enable_tpm)
        asi_topology_set_tpm_enabled(&topo, true);
    if (enable_cam)
        asi_topology_set_device_enabled(&topo, "CAM0", true);
    if (enable_media)
        asi_topology_set_device_enabled(&topo, "MED0", true);
    if (enable_ane)
        asi_topology_set_device_enabled(&topo, "ANE0", true);
    if (enable_s0ix)
        asi_topology_set_s0ix_enabled(&topo, true);
    if (enable_cppc)
        asi_topology_set_cppc_enabled(&topo, true);
    if (enable_dp_altmode) {
        /* Defense-in-depth: Port 0 (ATC0) is the USB-C debug tether and stays disabled
         * (_STA = 0x00) by default; only enable Port 1 (ATC1) unless --enable-atc0-unsafe
         * is also explicitly requested. */
        asi_topology_set_device_enabled(&topo, "ATC1", true);
    }
    if (enable_atc0_unsafe) {
        asi_topology_set_device_enabled(&topo, "ATC0", true);
    }
    if (enable_vuart) {
        asi_topology_set_vuart_pl011(&topo);
    }

    if (strcmp(cmd, "emit") == 0) {
        if (!out_dir) {
            fprintf(stderr, "error: 'emit' requires -d <out_dir>\n");
            return 2;
        }
        static const struct {
            const char *table;
            const char *filename;
        } all_tables[] = {
            { "madt", "MADT.acpi" },
            { "pptt", "PPTT.acpi" },
            { "gtdt", "GTDT.acpi" },
            { "fadt", "FADT.acpi" },
            { "mcfg", "MCFG.acpi" },
            { "dbg2", "DBG2.acpi" },
            { "dsdt", "DSDT.asl"  },
        };
        char path[1024];
        for (size_t i = 0; i < sizeof(all_tables) / sizeof(all_tables[0]); i++) {
            int r = snprintf(path, sizeof path, "%s/%s", out_dir, all_tables[i].filename);
            if (r < 0 || (size_t)r >= sizeof path) {
                fprintf(stderr, "error: output path too long\n");
                return 1;
            }
            int rc = emit_one(all_tables[i].table, &topo, path);
            if (rc != 0)
                return rc;
        }
        if (topo.tpm.present && topo.tpm.enabled) {
            int r = snprintf(path, sizeof path, "%s/TPM2.acpi", out_dir);
            if (r < 0 || (size_t)r >= sizeof path) {
                fprintf(stderr, "error: output path too long\n");
                return 1;
            }
            int rc = emit_one("tpm2", &topo, path);
            if (rc != 0)
                return rc;
        }
        if (enable_vuart) {
            int r = snprintf(path, sizeof path, "%s/SPCR.acpi", out_dir);
            if (r < 0 || (size_t)r >= sizeof path) {
                fprintf(stderr, "error: output path too long\n");
                return 1;
            }
            int rc = emit_one("spcr", &topo, path);
            if (rc != 0)
                return rc;
        }
        return 0;
    }

    if (!out_path) {
        fprintf(stderr, "error: '%s' requires -o <file>\n", cmd);
        return 2;
    }
    return emit_one(cmd, &topo, out_path);
}
