/* SPDX-License-Identifier: MIT
 *
 * pptt.c — Dynamic PPTT rev 3 generator (ACPI 6.5 sec. 5.2.30).
 *
 * Emits Package -> N Clusters (with shared L2 cache nodes) -> M Cores
 * (with private per-core L1I and L1D cache nodes linked to cluster L2).
 */
#include "internal.h"

static bool cache_valid(const asi_cache_desc *c)
{
    if (c->size == 0)
        return true;
    if (c->associativity == 0 || c->line_size == 0)
        return false;
    uint32_t way_stride = (uint32_t)c->associativity * (uint32_t)c->line_size;
    if (way_stride == 0 || (c->size % way_stride) != 0)
        return false;
    return true;
}

static size_t put_proc_node(uint8_t *buf, size_t off, uint32_t flags,
                            uint32_t parent, uint32_t acpi_id,
                            const uint32_t *priv_res, uint32_t npriv)
{
    asi_acpi_pptt_processor n;
    asi_memset(&n, 0, sizeof n);
    n.type                        = ASI_PPTT_TYPE_PROCESSOR;
    n.length                      = (uint8_t)(sizeof n + 4u * npriv);
    n.flags                       = flags;
    n.parent                      = parent;
    n.acpi_processor_id           = acpi_id;
    n.number_of_private_resources = npriv;
    asi_memcpy(buf + off, &n, sizeof n);
    off += sizeof n;
    for (uint32_t i = 0; i < npriv; i++) {
        asi_memcpy(buf + off, &priv_res[i], 4u);
        off += 4u;
    }
    return off;
}

static size_t put_cache_node(uint8_t *buf, size_t off, const asi_cache_desc *c,
                             uint32_t next_level, uint8_t attributes,
                             uint32_t cache_id)
{
    asi_acpi_pptt_cache n;
    asi_memset(&n, 0, sizeof n);
    n.type                = ASI_PPTT_TYPE_CACHE;
    n.length              = (uint8_t)sizeof n;
    n.flags               = ASI_PPTT_CACHE_ALL_VALID;
    n.next_level_of_cache = next_level;
    n.size                = c->size;
    n.number_of_sets      = c->size / ((uint32_t)c->associativity * (uint32_t)c->line_size);
    n.associativity       = c->associativity;
    n.attributes          = attributes;
    n.line_size           = c->line_size;
    n.cache_id            = cache_id;
    asi_memcpy(buf + off, &n, sizeof n);
    return off + sizeof n;
}

int64_t asi_build_pptt(uint8_t *buf, size_t cap, const asi_soc_topology *topo)
{
    if (!buf || !topo)
        return ASI_ACPI_E_INVAL;

    asi_cpu_desc cpus[ASI_ACPI_MAX_CPUS];
    int64_t n = asi_topology_expand_cpus(topo, cpus, ASI_ACPI_MAX_CPUS);
    if (n <= 0)
        return (n < 0) ? n : ASI_ACPI_E_INVAL;
    uint32_t ncpus = (uint32_t)n;

    /* Validate cache geometries and compute exact total table size. */
    size_t total = sizeof(asi_acpi_sdt_header) + sizeof(asi_acpi_pptt_processor); /* Package */
    for (uint32_t c = 0; c < topo->nclusters; c++) {
        const asi_cluster_desc *cl = &topo->clusters[c];
        if (!cache_valid(&cl->l1i) || !cache_valid(&cl->l1d) || !cache_valid(&cl->l2))
            return ASI_ACPI_E_INVAL;

        uint32_t has_l2  = (cl->l2.size != 0) ? 1u : 0u;
        uint32_t has_l1i = (cl->l1i.size != 0) ? 1u : 0u;
        uint32_t has_l1d = (cl->l1d.size != 0) ? 1u : 0u;
        uint32_t core_priv = has_l1i + has_l1d;

        /* Cluster processor node + optional shared L2 cache node */
        total += sizeof(asi_acpi_pptt_processor) + 4u * has_l2;
        total += has_l2 * sizeof(asi_acpi_pptt_cache);

        /* Core processor nodes + per-core private L1I/L1D cache nodes */
        total += (size_t)cl->ncores * (sizeof(asi_acpi_pptt_processor) + 4u * core_priv +
                                       (size_t)core_priv * sizeof(asi_acpi_pptt_cache));
    }

    if (total > cap)
        return ASI_ACPI_E_SMALL;

    asi_memset(buf, 0, total);
    size_t off = sizeof(asi_acpi_sdt_header);

    /* Root Package node (always index 0 at offset 36). */
    uint32_t pkg_off = (uint32_t)off;
    off = put_proc_node(buf, off, ASI_PPTT_PHYSICAL_PACKAGE, 0, 0, NULL, 0);

    uint32_t next_cache_id = 1u; /* ACPI 6.5: Cache ID must be unique and non-zero */

    for (uint32_t c = 0; c < topo->nclusters; c++) {
        const asi_cluster_desc *cl = &topo->clusters[c];
        uint32_t has_l2  = (cl->l2.size != 0) ? 1u : 0u;
        uint32_t has_l1i = (cl->l1i.size != 0) ? 1u : 0u;
        uint32_t has_l1d = (cl->l1d.size != 0) ? 1u : 0u;

        uint32_t clu_off = (uint32_t)off;
        uint32_t l2_off  = 0;
        uint32_t clu_priv[1];
        if (has_l2) {
            l2_off      = clu_off + (uint32_t)sizeof(asi_acpi_pptt_processor) + 4u;
            clu_priv[0] = l2_off;
        }

        off = put_proc_node(buf, off, ASI_PPTT_IDENTICAL_IMPL, pkg_off, c,
                            has_l2 ? clu_priv : NULL, has_l2);

        if (has_l2) {
            uint8_t l2_attr = ASI_PPTT_ALLOC_RW | ASI_PPTT_CTYPE_UNIFIED |
                              ASI_PPTT_WP_WRITE_BACK;
            off = put_cache_node(buf, off, &cl->l2, 0, l2_attr, next_cache_id++);
        }

        for (uint32_t i = 0; i < ncpus; i++) {
            if (cpus[i].cluster != c)
                continue;

            uint32_t core_priv_cnt = has_l1i + has_l1d;
            uint32_t core_off      = (uint32_t)off;
            uint32_t core_node_sz  = (uint32_t)sizeof(asi_acpi_pptt_processor) +
                                     4u * core_priv_cnt;
            uint32_t priv_offs[2];
            uint32_t cursor = core_off + core_node_sz;
            uint32_t idx    = 0;
            if (has_l1i) {
                priv_offs[idx++] = cursor;
                cursor += (uint32_t)sizeof(asi_acpi_pptt_cache);
            }
            if (has_l1d) {
                priv_offs[idx++] = cursor;
            }

            uint32_t core_flags = ASI_PPTT_ID_VALID | ASI_PPTT_IS_LEAF |
                                  ASI_PPTT_IDENTICAL_IMPL |
                                  (cpus[i].is_thread ? ASI_PPTT_IS_THREAD : 0u);
            off = put_proc_node(buf, off, core_flags, clu_off, cpus[i].uid,
                                core_priv_cnt ? priv_offs : NULL, core_priv_cnt);

            if (has_l1i) {
                uint8_t l1i_attr = ASI_PPTT_ALLOC_READ | ASI_PPTT_CTYPE_INSTR |
                                   ASI_PPTT_WP_WRITE_BACK;
                off = put_cache_node(buf, off, &cl->l1i, l2_off, l1i_attr,
                                     next_cache_id++);
            }
            if (has_l1d) {
                uint8_t l1d_attr = ASI_PPTT_ALLOC_RW | ASI_PPTT_CTYPE_DATA |
                                   ASI_PPTT_WP_WRITE_BACK;
                off = put_cache_node(buf, off, &cl->l1d, l2_off, l1d_attr,
                                     next_cache_id++);
            }
        }
    }

    asi_finish_sdt(buf, off, "PPTT", ASI_PPTT_REVISION, &topo->oem);
    return (int64_t)off;
}
