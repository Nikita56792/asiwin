/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX D3D12 UMD (dxil-spirv -> Mesa NIR->AGX2) <-> KMD Shader Pipeline ABI
 *
 * Freestanding C11 (zero libc/malloc dependencies).
 */

#include "agx_shader_abi.h"

#define AGX_FNV1A64_OFFSET_BASIS 0xCBF29CE484222325ULL
#define AGX_FNV1A64_PRIME        0x100000001B3ULL
#define AGX_USC_UNIFORM_CHUNK_HALF_REGS 64u /* 128 bytes per USC uniform word */

static void agx_sabi_zero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static void agx_sabi_put_le32(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8u) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16u) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static void agx_sabi_put_le64(uint8_t *dst, uint64_t v) {
    agx_sabi_put_le32(dst, (uint32_t)(v & 0xFFFFFFFFULL));
    agx_sabi_put_le32(dst + 4u, (uint32_t)((v >> 32u) & 0xFFFFFFFFULL));
}

typedef struct agx_hash128_state {
    uint64_t h0;
    uint64_t h1;
} agx_hash128_state_t;

static void agx_hash128_init(agx_hash128_state_t *st) {
    st->h0 = AGX_FNV1A64_OFFSET_BASIS;
    st->h1 = 0x84222325CBF29CE4ULL ^ 0x9E3779B97F4A7C15ULL;
}

static void agx_hash128_update(agx_hash128_state_t *st,
                               const void *data,
                               size_t len) {
    const uint8_t *bytes = (const uint8_t *)data;
    for (size_t i = 0u; i < len; ++i) {
        uint64_t b = (uint64_t)bytes[i];
        st->h0 ^= b;
        st->h0 *= AGX_FNV1A64_PRIME;
        st->h1 ^= (b + 0x9Eu + ((uint64_t)i & 0xFFULL));
        st->h1 = (st->h1 << 7u) | (st->h1 >> (64u - 7u));
        st->h1 *= 0xBF58476D1CE4E5B9ULL;
    }
}

static void agx_hash128_u32(agx_hash128_state_t *st, uint32_t v) {
    uint8_t buf[4];
    agx_sabi_put_le32(buf, v);
    agx_hash128_update(st, buf, sizeof(buf));
}

static void agx_hash128_u64(agx_hash128_state_t *st, uint64_t v) {
    uint8_t buf[8];
    agx_sabi_put_le64(buf, v);
    agx_hash128_update(st, buf, sizeof(buf));
}

static uint64_t agx_splitmix64_mix(uint64_t z) {
    z ^= z >> 30u;
    z *= 0xBF58476D1CE4E5B9ULL;
    z ^= z >> 27u;
    z *= 0x94D049BB133111EBULL;
    z ^= z >> 31u;
    return z;
}

static void agx_hash128_final(const agx_hash128_state_t *st,
                              uint64_t *out_lo,
                              uint64_t *out_hi) {
    uint64_t a = agx_splitmix64_mix(st->h0 ^ (st->h1 >> 17u));
    uint64_t b = agx_splitmix64_mix(st->h1 ^ (a << 13u));
    *out_lo = a;
    *out_hi = b;
}

uint64_t agx_shader_fnv1a64(const void *data, size_t size) {
    if (data == NULL) {
        return 0ULL;
    }
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = AGX_FNV1A64_OFFSET_BASIS;
    for (size_t i = 0u; i < size; ++i) {
        h ^= (uint64_t)p[i];
        h *= AGX_FNV1A64_PRIME;
    }
    return h;
}

/* ==========================================================================
 * Feature-Level & Shader Model Gating
 *   - G13 (M1):        D3D12 FL 12_1 + SM 6.5 (no 64-bit atomics)
 *   - G14 (M2 family): D3D12 FL 12_1 + SM 6.6 (64-bit atomics + bindless heap)
 *   - G16/G16X (M4):   D3D12 FL 12_1 + SM 6.6 + dynamic caching / RT / mesh
 * ========================================================================== */

bool agx_shader_query_caps(const agx_hw_profile_t *profile,
                           agx_shader_caps_t *out_caps) {
    if (profile == NULL || out_caps == NULL || !agx_hw_profile_validate(profile)) {
        return false;
    }

    agx_sabi_zero(out_caps, sizeof(*out_caps));
    out_caps->d3d12_feature_level       = AGX_D3D_FEATURE_LEVEL_12_1;
    out_caps->max_sm_major              = 6u;
    out_caps->resource_binding_tier     = 3u;
    out_caps->wave_lane_count           = profile->wave_size;
    out_caps->min_isa_target            = AGX_ISA_G13;
    out_caps->max_usc_uniform_half_regs = AGX_USC_MAX_UNIFORM_HALF_REGS;
    out_caps->max_usc_half_gprs         = AGX_USC_MAX_HALF_GPRS;
    out_caps->max_threadgroup_bytes     = AGX_USC_MAX_THREADGROUP_BYTES;
    out_caps->supports_wave_ops         = true;

    if (profile->generation == AGX_GEN_G13) {
        /* G13 (Apple M1): D3D12 FL 12_1 + SM 6.5 (lacks hardware 64-bit atomics) */
        out_caps->max_sm_minor               = 5u;
        out_caps->max_isa_target             = AGX_ISA_G13;
        out_caps->supports_64bit_atomics     = false;
        out_caps->supports_dynamic_resources = false;
        out_caps->needs_g13x_coherency       =
            agx_hw_profile_has_cap(profile, AGX_CAP_G13X_COHERENCY_QUIRK) ||
            (profile->num_clusters > 1u);
    } else if (profile->generation == AGX_GEN_G14) {
        /* G14 (Apple M2/Pro/Max): D3D12 FL 12_1 + SM 6.6 with 64-bit atomics */
        out_caps->max_sm_minor               = 6u;
        out_caps->max_isa_target             = AGX_ISA_G14;
        out_caps->supports_64bit_atomics     = true;
        out_caps->supports_dynamic_resources = true;
    } else {
        /* G15/G16/G16X (M4 / M4 Max): FL 12_1 + SM 6.6 + dynamic caching / RT / mesh */
        out_caps->max_sm_minor               = 6u;
        out_caps->max_isa_target             = (profile->generation == AGX_GEN_G15)
                                                   ? AGX_ISA_G15
                                                   : AGX_ISA_G16;
        out_caps->supports_64bit_atomics     =
            agx_hw_profile_has_cap(profile, AGX_CAP_64BIT_ATOMICS) ||
            (profile->generation >= AGX_GEN_G14);
        out_caps->supports_dynamic_resources = out_caps->supports_64bit_atomics;
        out_caps->supports_dynamic_caching   =
            agx_hw_profile_has_cap(profile, AGX_CAP_DYNAMIC_CACHING);
        out_caps->supports_hw_raytracing     =
            agx_hw_profile_has_cap(profile, AGX_CAP_HW_RAYTRACING);
        out_caps->supports_mesh_shaders      =
            agx_hw_profile_has_cap(profile, AGX_CAP_MESH_SHADERS);
    }

    return true;
}

agx_shader_abi_status_t agx_shader_validate_binary(
    const agx_hw_profile_t *profile,
    const agx_shader_blob_header_t *header,
    const uint8_t *usc_payload,
    size_t total_blob_bytes) {
    if (profile == NULL || header == NULL) {
        return AGX_SABI_ERR_INVALID_ARG;
    }

    agx_shader_caps_t caps;
    if (!agx_shader_query_caps(profile, &caps)) {
        return AGX_SABI_ERR_INVALID_ARG;
    }

    if (header->magic != AGX_SHADER_ABI_MAGIC) {
        return AGX_SABI_ERR_BAD_MAGIC;
    }
    if (header->abi_version != AGX_SHADER_ABI_VERSION) {
        return AGX_SABI_ERR_UNSUPPORTED_VERSION;
    }
    if ((uint32_t)header->stage >= (uint32_t)AGX_STAGE_COUNT) {
        return AGX_SABI_ERR_INVALID_ARG;
    }

    /* ISA generation gate */
    if (header->isa_target < caps.min_isa_target ||
        header->isa_target > caps.max_isa_target) {
        return AGX_SABI_ERR_UNSUPPORTED_ISA;
    }

    /* Shader Model gate (SM 5.0 .. max_sm_major.max_sm_minor) */
    if (header->sm_major < 5u ||
        header->sm_major > caps.max_sm_major ||
        (header->sm_major == caps.max_sm_major &&
         header->sm_minor > caps.max_sm_minor)) {
        return AGX_SABI_ERR_SM_NOT_SUPPORTED;
    }

    /* Feature gates */
    if ((header->feature_flags & AGX_SHADER_FLAG_USES_64BIT_ATOMICS) != 0u &&
        !caps.supports_64bit_atomics) {
        return AGX_SABI_ERR_FEATURE_NOT_SUPPORTED;
    }
    if ((header->feature_flags & AGX_SHADER_FLAG_USES_DYNAMIC_RESOURCES) != 0u &&
        !caps.supports_dynamic_resources) {
        return AGX_SABI_ERR_FEATURE_NOT_SUPPORTED;
    }
    if ((header->feature_flags & AGX_SHADER_FLAG_USES_RAYTRACING) != 0u &&
        !caps.supports_hw_raytracing) {
        return AGX_SABI_ERR_FEATURE_NOT_SUPPORTED;
    }
    if (((header->feature_flags & AGX_SHADER_FLAG_USES_MESH_SHADERS) != 0u ||
         header->stage == AGX_STAGE_MESH ||
         header->stage == AGX_STAGE_AMPLIFICATION) &&
        !caps.supports_mesh_shaders) {
        return AGX_SABI_ERR_FEATURE_NOT_SUPPORTED;
    }

    /* USC hardware resource limits */
    if (header->gpr_half_count == 0u ||
        header->gpr_half_count > caps.max_usc_half_gprs ||
        header->uniform_half_regs > caps.max_usc_uniform_half_regs ||
        header->threadgroup_mem_bytes > caps.max_threadgroup_bytes) {
        return AGX_SABI_ERR_RESOURCE_LIMIT;
    }

    /* USC binary layout & alignment */
    if (header->usc_code_size == 0u ||
        (header->usc_code_offset % AGX_SHADER_USC_CODE_ALIGN) != 0u ||
        (header->usc_entry_offset & 3u) != 0u ||
        header->usc_entry_offset >= header->usc_code_size) {
        return AGX_SABI_ERR_MISALIGNED_CODE;
    }
    if ((size_t)header->usc_code_offset > total_blob_bytes ||
        (size_t)header->usc_code_size > (total_blob_bytes - (size_t)header->usc_code_offset)) {
        return AGX_SABI_ERR_BUFFER_TOO_SMALL;
    }

    /* Optional USC bytecode integrity checksum */
    if (usc_payload != NULL) {
        uint64_t actual = agx_shader_fnv1a64(usc_payload, header->usc_code_size);
        if (actual != header->payload_checksum) {
            return AGX_SABI_ERR_CHECKSUM_MISMATCH;
        }
    }

    return AGX_SABI_OK;
}

/* ==========================================================================
 * Root Signature -> AGX USC Uniform Buffer & Bindless Heap Layout
 * ========================================================================== */

agx_shader_abi_status_t agx_root_sig_compile(
    const agx_hw_profile_t *profile,
    const agx_root_sig_desc_t *desc,
    agx_usc_uniform_layout_t *out_layout) {
    if (profile == NULL || desc == NULL || out_layout == NULL) {
        return AGX_SABI_ERR_INVALID_ARG;
    }

    agx_shader_caps_t caps;
    if (!agx_shader_query_caps(profile, &caps)) {
        return AGX_SABI_ERR_INVALID_ARG;
    }

    /* SM 6.6 direct heap indexing requires dynamic resources support (G14/G16X) */
    const uint32_t direct_heap_flags = AGX_ROOT_SIG_FLAG_CBV_SRV_UAV_HEAP_DIRECT |
                                       AGX_ROOT_SIG_FLAG_SAMPLER_HEAP_DIRECT;
    if ((desc->flags & direct_heap_flags) != 0u && !caps.supports_dynamic_resources) {
        return AGX_SABI_ERR_FEATURE_NOT_SUPPORTED;
    }

    if (desc->param_count > AGX_D3D12_MAX_ROOT_PARAMS) {
        return AGX_SABI_ERR_ROOT_BUDGET_EXCEEDED;
    }

    agx_sabi_zero(out_layout, sizeof(*out_layout));
    out_layout->flags = desc->flags;
    out_layout->param_count = desc->param_count;

    /* System uniform header occupies bytes [0..31] = half-regs u0_l..u15_l */
    uint32_t push_offset = AGX_USC_SYSTEM_UNIFORM_HALF_REGS * 2u; /* 32 bytes */
    uint32_t total_dwords = 0u;

    agx_hash128_state_t hash;
    agx_hash128_init(&hash);
    agx_hash128_u32(&hash, desc->flags);
    agx_hash128_u32(&hash, desc->param_count);
    agx_hash128_u32(&hash, desc->static_sampler_count);

    for (uint32_t i = 0u; i < desc->param_count; ++i) {
        const agx_root_param_desc_t *p = &desc->params[i];
        uint32_t dword_cost = 0u;
        uint32_t byte_size = 0u;
        uint32_t align_bytes = 4u;

        switch (p->type) {
            case AGX_ROOT_PARAM_32BIT_CONSTANTS:
                if (p->count == 0u || p->count > AGX_D3D12_MAX_ROOT_DWORDS) {
                    return AGX_SABI_ERR_INVALID_ARG;
                }
                dword_cost = p->count;
                byte_size = p->count * 4u;
                align_bytes = 4u;
                break;

            case AGX_ROOT_PARAM_CBV:
            case AGX_ROOT_PARAM_SRV:
            case AGX_ROOT_PARAM_UAV:
                dword_cost = 2u;
                byte_size = 8u; /* 64-bit GPU VA */
                align_bytes = 8u;
                break;

            case AGX_ROOT_PARAM_DESC_TABLE_CBV_SRV_UAV:
            case AGX_ROOT_PARAM_DESC_TABLE_SAMPLER:
                if (p->count == 0u) {
                    return AGX_SABI_ERR_INVALID_ARG;
                }
                dword_cost = 1u;
                byte_size = 4u; /* 32-bit byte offset / descriptor index */
                align_bytes = 4u;
                break;

            default:
                return AGX_SABI_ERR_INVALID_ARG;
        }

        if (dword_cost > (AGX_D3D12_MAX_ROOT_DWORDS - total_dwords)) {
            return AGX_SABI_ERR_ROOT_BUDGET_EXCEEDED;
        }
        total_dwords += dword_cost;

        /* Align push buffer offset */
        push_offset = (push_offset + (align_bytes - 1u)) & ~(align_bytes - 1u);

        out_layout->slots[i].type = p->type;
        out_layout->slots[i].dword_cost = dword_cost;
        out_layout->slots[i].push_byte_offset = push_offset;
        out_layout->slots[i].push_size_bytes = byte_size;
        out_layout->slots[i].usc_half_reg = (uint16_t)(push_offset / 2u);
        out_layout->slots[i].usc_half_reg_count = (uint16_t)(byte_size / 2u);

        push_offset += byte_size;

        agx_hash128_u32(&hash, (uint32_t)p->type);
        agx_hash128_u32(&hash, p->shader_register);
        agx_hash128_u32(&hash, p->register_space);
        agx_hash128_u32(&hash, p->visibility_mask);
        agx_hash128_u32(&hash, p->count);
    }

    /* Round push buffer size up to 16-byte USC uniform preload granularity */
    uint32_t aligned_bytes = (push_offset + 15u) & ~15u;
    uint32_t half_regs = aligned_bytes / 2u;
    if (half_regs > AGX_USC_MAX_UNIFORM_HALF_REGS) {
        return AGX_SABI_ERR_RESOURCE_LIMIT;
    }

    uint64_t hlo = 0ULL;
    uint64_t hhi = 0ULL;
    agx_hash128_final(&hash, &hlo, &hhi);

    out_layout->total_dwords_cost = total_dwords;
    out_layout->total_push_bytes = aligned_bytes;
    out_layout->total_usc_half_regs = half_regs;
    out_layout->root_sig_hash = hlo ^ hhi;
    return AGX_SABI_OK;
}

agx_shader_abi_status_t agx_usc_pack_uniform_buffer(
    const agx_usc_uniform_layout_t *layout,
    const agx_bindless_heap_binding_t *heaps,
    const agx_root_param_value_t *values,
    uint8_t *out_push_buf,
    size_t push_buf_capacity,
    agx_usc_uniform_word_t *out_usc_words,
    uint32_t max_usc_words,
    uint32_t *out_usc_word_count) {
    if (out_usc_word_count != NULL) {
        *out_usc_word_count = 0u;
    }
    if (layout == NULL || heaps == NULL || out_push_buf == NULL) {
        return AGX_SABI_ERR_INVALID_ARG;
    }
    if (layout->param_count > 0u && values == NULL) {
        return AGX_SABI_ERR_INVALID_ARG;
    }
    if (layout->total_push_bytes < (AGX_USC_SYSTEM_UNIFORM_HALF_REGS * 2u) ||
        push_buf_capacity < (size_t)layout->total_push_bytes) {
        return AGX_SABI_ERR_BUFFER_TOO_SMALL;
    }
    if (heaps->root_push_buf_gpu_va == 0ULL ||
        (heaps->root_push_buf_gpu_va & 0xFULL) != 0ULL) {
        return AGX_SABI_ERR_INVALID_ARG;
    }

    agx_sabi_zero(out_push_buf, layout->total_push_bytes);

    /* System uniform header [0..31]: bindless heap bases, counts, root sig hash */
    agx_sabi_put_le64(out_push_buf + 0x00u, heaps->cbv_srv_uav_heap_gpu_va);
    agx_sabi_put_le64(out_push_buf + 0x08u, heaps->sampler_heap_gpu_va);
    agx_sabi_put_le32(out_push_buf + 0x10u, heaps->cbv_srv_uav_heap_count);
    agx_sabi_put_le32(out_push_buf + 0x14u, heaps->sampler_heap_count);
    agx_sabi_put_le64(out_push_buf + 0x18u, layout->root_sig_hash);

    /* Pack root parameters into their compiled USC push-buffer offsets */
    for (uint32_t i = 0u; i < layout->param_count; ++i) {
        const agx_usc_param_slot_t *slot = &layout->slots[i];
        const agx_root_param_value_t *val = &values[i];
        uint8_t *dst = out_push_buf + slot->push_byte_offset;

        switch (slot->type) {
            case AGX_ROOT_PARAM_32BIT_CONSTANTS: {
                uint32_t n = slot->push_size_bytes / 4u;
                if (val->constants == NULL || val->constant_count < n) {
                    return AGX_SABI_ERR_INVALID_ARG;
                }
                for (uint32_t k = 0u; k < n; ++k) {
                    agx_sabi_put_le32(dst + k * 4u, val->constants[k]);
                }
                break;
            }

            case AGX_ROOT_PARAM_CBV:
            case AGX_ROOT_PARAM_SRV:
            case AGX_ROOT_PARAM_UAV:
                agx_sabi_put_le64(dst, val->gpu_va);
                break;

            case AGX_ROOT_PARAM_DESC_TABLE_CBV_SRV_UAV:
                if (heaps->cbv_srv_uav_heap_count > 0u &&
                    val->heap_descriptor_index >= heaps->cbv_srv_uav_heap_count) {
                    return AGX_SABI_ERR_RESOURCE_LIMIT;
                }
                /* Encode byte offset into bindless CBV/SRV/UAV descriptor heap */
                agx_sabi_put_le32(dst, val->heap_descriptor_index *
                                           AGX_BINDLESS_TEX_DESC_STRIDE);
                break;

            case AGX_ROOT_PARAM_DESC_TABLE_SAMPLER:
                if (heaps->sampler_heap_count > 0u &&
                    val->heap_descriptor_index >= heaps->sampler_heap_count) {
                    return AGX_SABI_ERR_RESOURCE_LIMIT;
                }
                /* Encode byte offset into bindless sampler descriptor heap */
                agx_sabi_put_le32(dst, val->heap_descriptor_index *
                                           AGX_BINDLESS_SAMPLER_DESC_STRIDE);
                break;

            default:
                return AGX_SABI_ERR_INVALID_ARG;
        }
    }

    /* Emit chunked AGX USC uniform preload words */
    uint32_t rem_half_regs = layout->total_usc_half_regs;
    uint32_t cur_half_reg = 0u;
    uint32_t words = 0u;

    while (rem_half_regs > 0u) {
        uint32_t chunk = (rem_half_regs > AGX_USC_UNIFORM_CHUNK_HALF_REGS)
                             ? AGX_USC_UNIFORM_CHUNK_HALF_REGS
                             : rem_half_regs;
        if (out_usc_words != NULL) {
            if (words >= max_usc_words) {
                return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            }
            out_usc_words[words].start_half_reg = (uint16_t)cur_half_reg;
            out_usc_words[words].size_half_regs = (uint16_t)chunk;
            out_usc_words[words].src_gpu_va =
                heaps->root_push_buf_gpu_va + (uint64_t)cur_half_reg * 2ULL;
        }
        cur_half_reg += chunk;
        rem_half_regs -= chunk;
        ++words;
    }

    if (out_usc_word_count != NULL) {
        *out_usc_word_count = words;
    }
    return AGX_SABI_OK;
}

/* ==========================================================================
 * Deterministic 128-bit Pipeline State Cache Key
 * ========================================================================== */

agx_shader_abi_status_t agx_pso_compute_cache_key(
    const agx_hw_profile_t *profile,
    const agx_pso_desc_t *desc,
    agx_pso_cache_key_t *out_key) {
    if (profile == NULL || desc == NULL || out_key == NULL) {
        return AGX_SABI_ERR_INVALID_ARG;
    }

    agx_shader_caps_t caps;
    if (!agx_shader_query_caps(profile, &caps)) {
        return AGX_SABI_ERR_INVALID_ARG;
    }
    if (desc->num_render_targets > AGX_D3D12_MAX_RENDER_TARGETS) {
        return AGX_SABI_ERR_INVALID_ARG;
    }

    agx_hash128_state_t h;
    agx_hash128_init(&h);

    /* Domain separator + hardware compiler target key */
    static const uint8_t k_domain[8] = { 'A', 'G', 'X', 'P', 'S', 'O', '2', 0u };
    agx_hash128_update(&h, k_domain, sizeof(k_domain));
    agx_hash128_u32(&h, (uint32_t)profile->generation);
    agx_hash128_u32(&h, profile->chip_id);
    agx_hash128_u32(&h, caps.max_sm_minor);
    agx_hash128_u32(&h, caps.needs_g13x_coherency ? 1u : 0u);
    agx_hash128_u32(&h, desc->is_compute ? 1u : 0u);
    agx_hash128_u32(&h, desc->stage_mask);

    /* Fold only active shader stage digests so garbage in unused stages is ignored */
    for (uint32_t s = 0u; s < (uint32_t)AGX_STAGE_COUNT; ++s) {
        if ((desc->stage_mask & (1u << s)) != 0u) {
            agx_hash128_u32(&h, s);
            agx_hash128_u64(&h, desc->stage_digest_lo[s]);
            agx_hash128_u64(&h, desc->stage_digest_hi[s]);
        }
    }

    agx_hash128_u64(&h, desc->root_sig_hash);

    if (!desc->is_compute) {
        agx_hash128_u64(&h, desc->blend_state_hash);
        agx_hash128_u64(&h, desc->rasterizer_state_hash);
        agx_hash128_u64(&h, desc->depth_stencil_state_hash);
        agx_hash128_u64(&h, desc->input_layout_hash);
        agx_hash128_u32(&h, desc->sample_mask);
        agx_hash128_u32(&h, desc->primitive_topology);
        agx_hash128_u32(&h, desc->num_render_targets);
        for (uint32_t i = 0u; i < AGX_D3D12_MAX_RENDER_TARGETS; ++i) {
            uint32_t fmt = (i < desc->num_render_targets) ? desc->rtv_formats[i] : 0u;
            agx_hash128_u32(&h, fmt);
        }
        agx_hash128_u32(&h, desc->dsv_format);
        agx_hash128_u32(&h, desc->sample_count);
        agx_hash128_u32(&h, desc->sample_quality);
        agx_hash128_u32(&h, desc->ib_strip_cut_value);
    }

    agx_hash128_final(&h, &out_key->lo, &out_key->hi);
    out_key->generation = (uint32_t)profile->generation;
    out_key->chip_id = profile->chip_id;
    return AGX_SABI_OK;
}

bool agx_pso_cache_key_equal(const agx_pso_cache_key_t *a,
                             const agx_pso_cache_key_t *b) {
    if (a == NULL || b == NULL) {
        return false;
    }
    return a->lo == b->lo &&
           a->hi == b->hi &&
           a->generation == b->generation &&
           a->chip_id == b->chip_id;
}
