/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX2 DWM Shader Micro-Compiler & Pipeline Presets Implementation
 *
 * Freestanding C11 (zero libc/malloc/libm dependencies).
 */

#include "agx_dwm_shaders.h"

static void agx_dwm_zero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

/* Freestanding exp(-x) for x >= 0 via range reduction + 6th-order minimax/Taylor */
static float agx_dwm_exp_neg(float x) {
    if (x <= 0.0f) {
        return 1.0f;
    }
    if (x > 20.0f) {
        return 0.0f;
    }
    /* Halve x k times until r = x / 2^k <= 0.25, then square k times */
    uint32_t k = 0u;
    float r = x;
    while (r > 0.25f && k < 12u) {
        r *= 0.5f;
        ++k;
    }
    /* Compute exp(-r) = 1 - r + r^2/2 - r^3/6 + r^4/24 - r^5/120 + r^6/720 */
    const float r2 = r * r;
    const float r3 = r2 * r;
    const float r4 = r2 * r2;
    const float r5 = r4 * r;
    const float r6 = r3 * r3;
    float y = 1.0f - r + (r2 * 0.5f) - (r3 / 6.0f) + (r4 / 24.0f) -
              (r5 / 120.0f) + (r6 / 720.0f);
    for (uint32_t i = 0u; i < k; ++i) {
        y *= y;
    }
    return y;
}

static uint64_t agx_dwm_encode_usc_inst(uint8_t opcode,
                                        uint8_t dst_reg,
                                        uint8_t src0,
                                        uint8_t src1,
                                        uint32_t imm32) {
    return ((uint64_t)opcode) |
           ((uint64_t)dst_reg << 8) |
           ((uint64_t)src0 << 16) |
           ((uint64_t)src1 << 24) |
           ((uint64_t)imm32 << 32);
}

static bool agx_dwm_emit_inst(agx_dwm_shader_binary_t *bin,
                              uint8_t opcode,
                              uint8_t dst_reg,
                              uint8_t src0,
                              uint8_t src1,
                              uint32_t imm32) {
    const uint32_t offset = bin->instruction_count * 8u;
    if (offset + 8u > AGX_DWM_MAX_USC_CODE_BYTES) {
        return false;
    }
    const uint64_t word = agx_dwm_encode_usc_inst(opcode, dst_reg, src0, src1, imm32);
    for (uint32_t b = 0u; b < 8u; ++b) {
        bin->usc_code[offset + b] = (uint8_t)((word >> (b * 8u)) & 0xFFu);
    }
    bin->instruction_count++;
    return true;
}

static agx_isa_target_t agx_dwm_select_isa(const agx_hw_profile_t *profile) {
    switch (profile->generation) {
        case AGX_GEN_G13:
            return AGX_ISA_G13;
        case AGX_GEN_G14:
            return AGX_ISA_G14;
        case AGX_GEN_G15:
            return AGX_ISA_G15;
        case AGX_GEN_G16:
        default:
            return AGX_ISA_G16;
    }
}

static agx_shader_abi_status_t agx_dwm_finalize_shader(
    const agx_hw_profile_t *profile,
    agx_dwm_shader_binary_t *bin,
    agx_shader_stage_t stage,
    uint32_t gpr_half_count,
    uint32_t uniform_half_regs,
    uint32_t threadgroup_mem_bytes,
    uint32_t feature_flags,
    uint64_t tag_seed) {
    /* Pad to 16-byte AGX_SHADER_USC_CODE_ALIGN with NOP words if needed */
    while (((bin->instruction_count * 8u) & (AGX_SHADER_USC_CODE_ALIGN - 1u)) != 0u) {
        if (!agx_dwm_emit_inst(bin, AGX_USC_OP_NOP, 0u, 0u, 0u, 0u)) {
            return AGX_SABI_ERR_BUFFER_TOO_SMALL;
        }
    }

    const uint32_t code_bytes = bin->instruction_count * 8u;
    const agx_isa_target_t isa = agx_dwm_select_isa(profile);

    uint32_t flags = feature_flags;
    if (agx_hw_profile_has_cap(profile, AGX_CAP_G13X_COHERENCY_QUIRK)) {
        flags |= AGX_SHADER_FLAG_USES_G13X_COHERENCY;
    }

    bin->header.magic                 = AGX_SHADER_ABI_MAGIC;
    bin->header.abi_version           = AGX_SHADER_ABI_VERSION;
    bin->header.stage                 = stage;
    bin->header.isa_target            = isa;
    bin->header.sm_major              = profile->wddm_sm_major;
    bin->header.sm_minor              = profile->wddm_sm_minor;
    bin->header.feature_flags         = flags;
    bin->header.usc_code_offset       = (uint32_t)sizeof(agx_shader_blob_header_t);
    bin->header.usc_code_size         = code_bytes;
    bin->header.usc_entry_offset      = 0u;
    bin->header.gpr_half_count        = gpr_half_count;
    bin->header.uniform_half_regs     = uniform_half_regs;
    bin->header.threadgroup_mem_bytes = threadgroup_mem_bytes;
    bin->header.payload_checksum      = agx_shader_fnv1a64(bin->usc_code, code_bytes);

    /* Deterministic 128-bit source digest derived from bytecode + stage + ISA + seed */
    uint64_t seed_buf[4];
    seed_buf[0] = bin->header.payload_checksum;
    seed_buf[1] = tag_seed ^ ((uint64_t)stage << 48) ^ ((uint64_t)isa << 32);
    seed_buf[2] = ((uint64_t)gpr_half_count << 16) | (uint64_t)uniform_half_regs;
    seed_buf[3] = ((uint64_t)threadgroup_mem_bytes << 32) | (uint64_t)flags;
    bin->header.source_digest_lo = agx_shader_fnv1a64(seed_buf, sizeof(seed_buf));
    seed_buf[0] ^= 0x9E3779B97F4A7C15ULL;
    bin->header.source_digest_hi = agx_shader_fnv1a64(seed_buf, sizeof(seed_buf));

    const size_t total_blob = sizeof(agx_shader_blob_header_t) + (size_t)code_bytes;
    agx_shader_abi_status_t st =
        agx_shader_validate_binary(profile, &bin->header, bin->usc_code, total_blob);
    bin->valid = (st == AGX_SABI_OK);
    return st;
}

static bool agx_dwm_emit_fullscreen_vs(agx_dwm_shader_binary_t *vs,
                                       uint32_t rect_const_reg) {
    /* Procedural 4-vertex strip / 3-vertex fullscreen triangle with UV output */
    if (!agx_dwm_emit_inst(vs, AGX_USC_OP_GET_SR, 0u, 0u, 0u, 0x01u)) return false;
    if (!agx_dwm_emit_inst(vs, AGX_USC_OP_LD_UNIFORM, 2u, (uint8_t)rect_const_reg, 0u, 8u)) return false;
    if (!agx_dwm_emit_inst(vs, AGX_USC_OP_FMAD32, 4u, 0u, 2u, 0x0001u)) return false;
    if (!agx_dwm_emit_inst(vs, AGX_USC_OP_FMAD32, 6u, 0u, 3u, 0x0002u)) return false;
    if (!agx_dwm_emit_inst(vs, AGX_USC_OP_ST_VARY, 0u, 4u, 6u, 0x0000u)) return false;
    if (!agx_dwm_emit_inst(vs, AGX_USC_OP_STOP, 0u, 0u, 0u, 0u)) return false;
    return true;
}

agx_dwm_compile_options_t agx_dwm_default_options(dcp_pixel_format_t output_fmt) {
    agx_dwm_compile_options_t opt;
    agx_dwm_zero(&opt, sizeof(opt));
    opt.output_format       = output_fmt;
    opt.premultiplied_alpha = true;
    opt.srgb_decode         = false;
    opt.srgb_encode         = false;
    opt.backdrop_style      = AGX_DWM_BACKDROP_ACRYLIC;
    opt.yuv_color_space     = AGX_DWM_CS_BT709;
    opt.yuv_limited_range   = true;
    opt.blur_radius         = 4u; /* 9-tap separable Gaussian */
    opt.threadgroup_x       = 8u;
    opt.threadgroup_y       = 8u;
    return opt;
}

uint32_t agx_dwm_dcp_fmt_to_dxgi(dcp_pixel_format_t fmt, bool srgb) {
    if (fmt == DCP_FMT_X2R10G10B10 || fmt == DCP_FMT_X2B10G10R10) {
        return AGX_DXGI_FMT_R10G10B10A2_UNORM;
    }
    return srgb ? AGX_DXGI_FMT_B8G8R8A8_UNORM_SRGB : AGX_DXGI_FMT_B8G8R8A8_UNORM;
}

agx_shader_abi_status_t agx_dwm_compile_preset(
    const agx_hw_profile_t *profile,
    agx_dwm_preset_id_t preset_id,
    const agx_dwm_compile_options_t *options,
    agx_dwm_compiled_pipeline_t *out_pipeline) {
    if (profile == NULL || !agx_hw_profile_validate(profile) ||
        out_pipeline == NULL || (uint32_t)preset_id >= (uint32_t)AGX_DWM_PRESET_COUNT) {
        return AGX_SABI_ERR_INVALID_ARG;
    }

    agx_dwm_zero(out_pipeline, sizeof(*out_pipeline));
    out_pipeline->preset_id = preset_id;
    out_pipeline->options = (options != NULL)
                                ? *options
                                : agx_dwm_default_options(DCP_FMT_X2R10G10B10);

    const agx_dwm_compile_options_t *opt = &out_pipeline->options;
    const bool out_10bit = (opt->output_format == DCP_FMT_X2R10G10B10 ||
                            opt->output_format == DCP_FMT_X2B10G10R10);
    const uint32_t rtv_fmt = agx_dwm_dcp_fmt_to_dxgi(opt->output_format, opt->srgb_encode);
    const uint64_t opt_tag =
        ((uint64_t)preset_id << 40) |
        ((uint64_t)opt->output_format << 32) |
        ((uint64_t)(opt->premultiplied_alpha ? 1u : 0u) << 24) |
        ((uint64_t)(opt->srgb_decode ? 1u : 0u) << 20) |
        ((uint64_t)(opt->srgb_encode ? 1u : 0u) << 16) |
        ((uint64_t)opt->backdrop_style << 12) |
        ((uint64_t)opt->yuv_color_space << 8) |
        ((uint64_t)(opt->yuv_limited_range ? 1u : 0u) << 4) |
        (uint64_t)(opt->blur_radius & 0xFu);

    agx_root_sig_desc_t *rs = &out_pipeline->root_sig;
    rs->flags = AGX_ROOT_SIG_FLAG_ALLOW_INPUT_ASSEMBLER;
    if (agx_hw_profile_has_cap(profile, AGX_CAP_SM_6_6)) {
        rs->flags |= AGX_ROOT_SIG_FLAG_CBV_SRV_UAV_HEAP_DIRECT |
                     AGX_ROOT_SIG_FLAG_SAMPLER_HEAP_DIRECT;
    }

    agx_shader_abi_status_t st = AGX_SABI_OK;
    uint32_t dynamic_flag = agx_hw_profile_has_cap(profile, AGX_CAP_SM_6_6)
                                ? AGX_SHADER_FLAG_USES_DYNAMIC_RESOURCES
                                : AGX_SHADER_FLAG_NONE;

    switch (preset_id) {
        case AGX_DWM_PRESET_TEXTURED_QUAD: {
            out_pipeline->name       = "DWM Textured Quad Composite (Premul Alpha)";
            out_pipeline->is_compute = false;

            /* Root Sig: 12 32-bit constants + SRV table (1 tex) + Sampler table (1) */
            rs->param_count = 3u;
            rs->params[0] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_32BIT_CONSTANTS, .shader_register = 0u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_VS | AGX_STAGE_VIS_PS,
                .count = 12u
            };
            rs->params[1] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_DESC_TABLE_CBV_SRV_UAV, .shader_register = 0u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_PS, .count = 1u
            };
            rs->params[2] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_DESC_TABLE_SAMPLER, .shader_register = 0u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_PS, .count = 1u
            };
            st = agx_root_sig_compile(profile, rs, &out_pipeline->uniform_layout);
            if (st != AGX_SABI_OK) return st;

            if (!agx_dwm_emit_fullscreen_vs(&out_pipeline->vs, 16u)) {
                return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            }
            st = agx_dwm_finalize_shader(profile, &out_pipeline->vs, AGX_STAGE_VERTEX,
                                         16u, out_pipeline->uniform_layout.total_usc_half_regs,
                                         0u, AGX_SHADER_FLAG_NONE, opt_tag ^ 0x101ULL);
            if (st != AGX_SABI_OK) return st;

            /* PS: interpolate UV -> sample window tex -> sRGB? -> premul blend -> 10-bit? -> tile writeout */
            agx_dwm_shader_binary_t *ps = &out_pipeline->ps;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_LD_VARY, 0u, 0u, 0u, 0x0002u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_TEX_SAMPLE, 4u, 0u, 0u, 0x0100u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (opt->srgb_decode) {
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_SRGB_TRANSFER, 4u, 4u, 0u, 0u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            }
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_LD_UNIFORM, 8u, 32u, 0u, 4u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_FMAD32, 4u, 4u, 8u, 0x000Fu)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (opt->premultiplied_alpha) {
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_BLEND_PREMUL, 4u, 4u, 8u, 0x0001u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            }
            if (opt->srgb_encode) {
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_SRGB_TRANSFER, 4u, 4u, 0u, 1u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            }
            if (out_10bit) {
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_PACK_10BIT, 4u, 4u, 0u, (uint32_t)opt->output_format)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            }
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_ST_TILE, 0u, 4u, 0u, rtv_fmt)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_STOP, 0u, 0u, 0u, 0u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;

            st = agx_dwm_finalize_shader(profile, ps, AGX_STAGE_PIXEL,
                                         24u, out_pipeline->uniform_layout.total_usc_half_regs,
                                         0u, dynamic_flag, opt_tag ^ 0x202ULL);
            if (st != AGX_SABI_OK) return st;
            break;
        }

        case AGX_DWM_PRESET_ACRYLIC_BLUR_H:
        case AGX_DWM_PRESET_ACRYLIC_BLUR_V: {
            const bool is_vertical = (preset_id == AGX_DWM_PRESET_ACRYLIC_BLUR_V);
            const uint32_t radius = (opt->blur_radius == 0u || opt->blur_radius > AGX_DWM_MAX_BLUR_RADIUS)
                                        ? 4u
                                        : opt->blur_radius;
            out_pipeline->name = is_vertical
                                     ? ((opt->backdrop_style == AGX_DWM_BACKDROP_MICA)
                                            ? "DWM Mica Separable Gaussian Blur (Pass 2 V + Wallpaper Tint)"
                                            : "DWM Acrylic Separable Gaussian Blur (Pass 2 V + Tint/Noise)")
                                     : "DWM Acrylic/Mica Separable Gaussian Blur (Pass 1 H)";
            out_pipeline->is_compute = false;

            /* Root Sig: 12 32-bit constants (dir/tint/luma) + CBV (Gaussian kernel) + SRV + Sampler */
            rs->param_count = 4u;
            rs->params[0] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_32BIT_CONSTANTS, .shader_register = 0u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_PS, .count = 12u
            };
            rs->params[1] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_CBV, .shader_register = 1u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_PS, .count = 1u
            };
            rs->params[2] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_DESC_TABLE_CBV_SRV_UAV, .shader_register = 0u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_PS,
                .count = is_vertical ? 2u : 1u /* Optional noise/wallpaper tex on Pass 2 */
            };
            rs->params[3] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_DESC_TABLE_SAMPLER, .shader_register = 0u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_PS, .count = 1u
            };
            st = agx_root_sig_compile(profile, rs, &out_pipeline->uniform_layout);
            if (st != AGX_SABI_OK) return st;

            if (!agx_dwm_emit_fullscreen_vs(&out_pipeline->vs, 16u)) {
                return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            }
            st = agx_dwm_finalize_shader(profile, &out_pipeline->vs, AGX_STAGE_VERTEX,
                                         16u, out_pipeline->uniform_layout.total_usc_half_regs,
                                         0u, AGX_SHADER_FLAG_NONE, opt_tag ^ 0x301ULL);
            if (st != AGX_SABI_OK) return st;

            /* PS: separable bilinear Gaussian loop (center + radius paired +/- taps) */
            agx_dwm_shader_binary_t *ps = &out_pipeline->ps;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_LD_VARY, 0u, 0u, 0u, 0x0002u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_LD_UNIFORM, 2u, 16u, 0u, 12u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            /* Center tap */
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_TEX_SAMPLE, 8u, 0u, 0u, 0x0100u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_FMAD32, 12u, 8u, 2u, 0x0000u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            /* Paired +/- bilinear taps (reduces texture fetches by ~2x) */
            const uint32_t pairs = (radius + 1u) / 2u;
            for (uint32_t p = 0u; p < pairs; ++p) {
                const uint32_t dir_flag = is_vertical ? 0x1000u : 0x0000u;
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_TEX_SAMPLE, 16u, 0u, 2u, dir_flag | (p * 2u + 1u))) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_FMAD32, 12u, 16u, 3u, p + 1u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_TEX_SAMPLE, 20u, 0u, 2u, dir_flag | 0x8000u | (p * 2u + 1u))) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_FMAD32, 12u, 20u, 3u, p + 1u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            }
            if (is_vertical) {
                /* Acrylic luminosity + tint + subtle noise (or Mica wallpaper blend) */
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_TEX_SAMPLE, 24u, 0u, 1u, 0x0201u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_FADD16, 12u, 12u, 24u, (uint32_t)opt->backdrop_style)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_BLEND_PREMUL, 12u, 12u, 4u, 0x0002u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (out_10bit) {
                    if (!agx_dwm_emit_inst(ps, AGX_USC_OP_PACK_10BIT, 12u, 12u, 0u, (uint32_t)opt->output_format)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                }
            }
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_ST_TILE, 0u, 12u, 0u, rtv_fmt)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_STOP, 0u, 0u, 0u, 0u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;

            st = agx_dwm_finalize_shader(profile, ps, AGX_STAGE_PIXEL,
                                         48u, out_pipeline->uniform_layout.total_usc_half_regs,
                                         0u, dynamic_flag | AGX_SHADER_FLAG_USES_WAVE_OPS,
                                         opt_tag ^ (is_vertical ? 0x303ULL : 0x302ULL));
            if (st != AGX_SABI_OK) return st;
            break;
        }

        case AGX_DWM_PRESET_NV12_TO_RGB:
        case AGX_DWM_PRESET_YUY2_TO_RGB: {
            const bool is_nv12 = (preset_id == AGX_DWM_PRESET_NV12_TO_RGB);
            out_pipeline->name = is_nv12
                                     ? "DWM Hardware Video NV12 -> BGRA/X2R10G10B10"
                                     : "DWM Hardware Video YUY2 -> BGRA/X2R10G10B10";
            out_pipeline->is_compute = false;

            /* Root Sig: 16 32-bit constants (YUV->RGB 3x4 matrix + params) + SRV table (Y+UV or YUY2) + Sampler */
            rs->param_count = 3u;
            rs->params[0] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_32BIT_CONSTANTS, .shader_register = 0u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_PS, .count = 16u
            };
            rs->params[1] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_DESC_TABLE_CBV_SRV_UAV, .shader_register = 0u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_PS,
                .count = is_nv12 ? 2u : 1u
            };
            rs->params[2] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_DESC_TABLE_SAMPLER, .shader_register = 0u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_PS, .count = 1u
            };
            st = agx_root_sig_compile(profile, rs, &out_pipeline->uniform_layout);
            if (st != AGX_SABI_OK) return st;

            if (!agx_dwm_emit_fullscreen_vs(&out_pipeline->vs, 16u)) {
                return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            }
            st = agx_dwm_finalize_shader(profile, &out_pipeline->vs, AGX_STAGE_VERTEX,
                                         16u, out_pipeline->uniform_layout.total_usc_half_regs,
                                         0u, AGX_SHADER_FLAG_NONE, opt_tag ^ 0x401ULL);
            if (st != AGX_SABI_OK) return st;

            agx_dwm_shader_binary_t *ps = &out_pipeline->ps;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_LD_VARY, 0u, 0u, 0u, 0x0002u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_LD_UNIFORM, 2u, 16u, 0u, 16u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (is_nv12) {
                /* Sample planar Y (R8_UNORM) + half-res interleaved UV (R8G8_UNORM) */
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_TEX_SAMPLE, 8u, 0u, 0u, AGX_DXGI_FMT_NV12)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_TEX_SAMPLE, 10u, 0u, 1u, AGX_DXGI_FMT_NV12 | 0x1000u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            } else {
                /* Fetch packed YUY2 (Y0 U Y1 V) and select even/odd luma by pixel.x & 1 */
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_GET_SR, 6u, 0u, 0u, 0x02u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_TEX_LOAD, 8u, 0u, 6u, AGX_DXGI_FMT_YUY2)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            }
            /* 3x4 color matrix multiply (BT.601 / BT.709 / BT.2020) */
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_FMAD32, 12u, 8u, 2u, (uint32_t)opt->yuv_color_space)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_FMAD32, 14u, 10u, 3u, opt->yuv_limited_range ? 1u : 0u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_FMAD32, 16u, 10u, 4u, 0x0002u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (out_10bit) {
                if (!agx_dwm_emit_inst(ps, AGX_USC_OP_PACK_10BIT, 12u, 12u, 0u, (uint32_t)opt->output_format)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            }
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_ST_TILE, 0u, 12u, 0u, rtv_fmt)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (!agx_dwm_emit_inst(ps, AGX_USC_OP_STOP, 0u, 0u, 0u, 0u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;

            st = agx_dwm_finalize_shader(profile, ps, AGX_STAGE_PIXEL,
                                         32u, out_pipeline->uniform_layout.total_usc_half_regs,
                                         0u, dynamic_flag, opt_tag ^ (is_nv12 ? 0x402ULL : 0x403ULL));
            if (st != AGX_SABI_OK) return st;
            break;
        }

        case AGX_DWM_PRESET_COMPUTE_TILE_BLIT:
        case AGX_DWM_PRESET_COMPUTE_MIPMAP: {
            const bool is_mipmap = (preset_id == AGX_DWM_PRESET_COMPUTE_MIPMAP);
            out_pipeline->name = is_mipmap
                                     ? "AGX Compute 2x2 Box-Filter Mipmap Generator"
                                     : "AGX Compute 32x32 TBDR Tile-Blit / Format Convert";
            out_pipeline->is_compute = true;
            out_pipeline->tg_size_x  = (opt->threadgroup_x > 0u && opt->threadgroup_x <= 32u)
                                           ? opt->threadgroup_x
                                           : 8u;
            out_pipeline->tg_size_y  = (opt->threadgroup_y > 0u && opt->threadgroup_y <= 32u)
                                           ? opt->threadgroup_y
                                           : 8u;
            out_pipeline->tg_size_z  = 1u;

            rs->flags &= ~AGX_ROOT_SIG_FLAG_ALLOW_INPUT_ASSEMBLER;
            rs->param_count = 3u;
            rs->params[0] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_32BIT_CONSTANTS, .shader_register = 0u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_CS, .count = 8u
            };
            rs->params[1] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_SRV, .shader_register = 0u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_CS, .count = 1u
            };
            rs->params[2] = (agx_root_param_desc_t){
                .type = AGX_ROOT_PARAM_UAV, .shader_register = 0u,
                .register_space = 0u, .visibility_mask = AGX_STAGE_VIS_CS, .count = 1u
            };
            st = agx_root_sig_compile(profile, rs, &out_pipeline->uniform_layout);
            if (st != AGX_SABI_OK) return st;

            agx_dwm_shader_binary_t *cs = &out_pipeline->cs;
            if (!agx_dwm_emit_inst(cs, AGX_USC_OP_GET_SR, 0u, 0u, 0u, 0x03u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (!agx_dwm_emit_inst(cs, AGX_USC_OP_LD_UNIFORM, 2u, 16u, 0u, 8u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (is_mipmap) {
                /* Load 2x2 texel quad, average in TGSM, barrier, write mip N+1 */
                if (!agx_dwm_emit_inst(cs, AGX_USC_OP_TEX_LOAD, 8u, 0u, 0u, 0x0000u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(cs, AGX_USC_OP_TEX_LOAD, 12u, 0u, 0u, 0x0001u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(cs, AGX_USC_OP_TEX_LOAD, 16u, 0u, 0u, 0x0010u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(cs, AGX_USC_OP_TEX_LOAD, 20u, 0u, 0u, 0x0011u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(cs, AGX_USC_OP_FADD16, 8u, 8u, 12u, 0u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(cs, AGX_USC_OP_FADD16, 16u, 16u, 20u, 0u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(cs, AGX_USC_OP_FMAD32, 8u, 8u, 16u, 0x3E800000u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (!agx_dwm_emit_inst(cs, AGX_USC_OP_TG_BARRIER, 0u, 0u, 0u, 0u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            } else {
                if (!agx_dwm_emit_inst(cs, AGX_USC_OP_TEX_LOAD, 8u, 0u, 0u, 0x0000u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                if (out_10bit) {
                    if (!agx_dwm_emit_inst(cs, AGX_USC_OP_PACK_10BIT, 8u, 8u, 0u, (uint32_t)opt->output_format)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
                }
            }
            if (!agx_dwm_emit_inst(cs, AGX_USC_OP_DEVICE_STORE, 0u, 8u, 2u, rtv_fmt)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;
            if (!agx_dwm_emit_inst(cs, AGX_USC_OP_STOP, 0u, 0u, 0u, 0u)) return AGX_SABI_ERR_BUFFER_TOO_SMALL;

            const uint32_t tgsm_bytes = is_mipmap
                                            ? (out_pipeline->tg_size_x * out_pipeline->tg_size_y * 16u)
                                            : 0u;
            st = agx_dwm_finalize_shader(profile, cs, AGX_STAGE_COMPUTE,
                                         is_mipmap ? 40u : 24u,
                                         out_pipeline->uniform_layout.total_usc_half_regs,
                                         tgsm_bytes,
                                         dynamic_flag | AGX_SHADER_FLAG_USES_WAVE_OPS,
                                         opt_tag ^ (is_mipmap ? 0x502ULL : 0x501ULL));
            if (st != AGX_SABI_OK) return st;
            break;
        }

        default:
            return AGX_SABI_ERR_INVALID_ARG;
    }

    /* Populate canonical PSO descriptor & compute 128-bit PSO cache key */
    agx_pso_desc_t *pso = &out_pipeline->pso_desc;
    pso->is_compute    = out_pipeline->is_compute;
    pso->root_sig_hash = out_pipeline->uniform_layout.root_sig_hash;
    if (out_pipeline->is_compute) {
        pso->stage_mask = AGX_STAGE_VIS_CS;
        pso->stage_digest_lo[AGX_STAGE_COMPUTE] = out_pipeline->cs.header.source_digest_lo;
        pso->stage_digest_hi[AGX_STAGE_COMPUTE] = out_pipeline->cs.header.source_digest_hi;
    } else {
        pso->stage_mask = AGX_STAGE_VIS_VS | AGX_STAGE_VIS_PS;
        pso->stage_digest_lo[AGX_STAGE_VERTEX] = out_pipeline->vs.header.source_digest_lo;
        pso->stage_digest_hi[AGX_STAGE_VERTEX] = out_pipeline->vs.header.source_digest_hi;
        pso->stage_digest_lo[AGX_STAGE_PIXEL]  = out_pipeline->ps.header.source_digest_lo;
        pso->stage_digest_hi[AGX_STAGE_PIXEL]  = out_pipeline->ps.header.source_digest_hi;
        pso->blend_state_hash                  = opt->premultiplied_alpha ? 0xB1E4D001ULL : 0xB1E4D000ULL;
        pso->rasterizer_state_hash             = 0x2A57E201ULL; /* Solid, no-cull, scissor on */
        pso->depth_stencil_state_hash          = 0xDE974000ULL; /* Depth off for 2D DWM */
        pso->input_layout_hash                 = 0x1A907000ULL; /* Procedural SV_VertexID */
        pso->sample_mask                       = 0xFFFFFFFFu;
        pso->primitive_topology                = 3u; /* D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST */
        pso->num_render_targets                = 1u;
        pso->rtv_formats[0]                    = rtv_fmt;
        pso->sample_count                      = 1u;
    }

    st = agx_pso_compute_cache_key(profile, pso, &out_pipeline->pso_key);
    if (st != AGX_SABI_OK) {
        return st;
    }

    out_pipeline->compiled = true;
    return AGX_SABI_OK;
}

agx_shader_abi_status_t agx_dwm_shader_library_init(
    agx_dwm_shader_library_t *lib,
    const agx_hw_profile_t *profile,
    dcp_pixel_format_t output_format) {
    if (lib == NULL || profile == NULL || !agx_hw_profile_validate(profile)) {
        return AGX_SABI_ERR_INVALID_ARG;
    }

    agx_dwm_zero(lib, sizeof(*lib));
    lib->profile       = profile;
    lib->output_format = output_format;

    agx_dwm_compile_options_t opt = agx_dwm_default_options(output_format);
    for (uint32_t i = 0u; i < (uint32_t)AGX_DWM_PRESET_COUNT; ++i) {
        agx_shader_abi_status_t st = agx_dwm_compile_preset(
            profile, (agx_dwm_preset_id_t)i, &opt, &lib->presets[i]);
        if (st != AGX_SABI_OK) {
            return st;
        }
        lib->compiled_count++;
    }

    lib->initialized = true;
    return AGX_SABI_OK;
}

const agx_dwm_compiled_pipeline_t *agx_dwm_shader_library_get(
    const agx_dwm_shader_library_t *lib,
    agx_dwm_preset_id_t preset_id) {
    if (lib == NULL || !lib->initialized ||
        (uint32_t)preset_id >= (uint32_t)AGX_DWM_PRESET_COUNT) {
        return NULL;
    }
    if (!lib->presets[preset_id].compiled) {
        return NULL;
    }
    return &lib->presets[preset_id];
}

bool agx_dwm_compute_gaussian_kernel(float sigma,
                                     uint32_t radius,
                                     agx_dwm_gaussian_kernel_t *out_kernel) {
    if (out_kernel == NULL || sigma <= 0.05f ||
        radius == 0u || radius > AGX_DWM_MAX_BLUR_RADIUS) {
        return false;
    }

    agx_dwm_zero(out_kernel, sizeof(*out_kernel));
    out_kernel->radius    = radius;
    out_kernel->tap_count = radius * 2u + 1u;
    out_kernel->sigma     = sigma;

    const float inv_2sigma2 = 1.0f / (2.0f * sigma * sigma);
    float sum = 0.0f;

    for (uint32_t i = 0u; i < out_kernel->tap_count; ++i) {
        const float d = (float)i - (float)radius;
        const float w = agx_dwm_exp_neg(d * d * inv_2sigma2);
        out_kernel->weights[i] = w;
        sum += w;
    }
    if (sum <= 0.0f) {
        return false;
    }
    const float inv_sum = 1.0f / sum;
    for (uint32_t i = 0u; i < out_kernel->tap_count; ++i) {
        out_kernel->weights[i] *= inv_sum;
    }

    /* Compute hardware bilinear-paired half-kernel samples (center + positive pairs) */
    uint32_t sample_idx = 0u;
    out_kernel->bilinear_weights[sample_idx] = out_kernel->weights[radius];
    out_kernel->bilinear_offsets[sample_idx] = 0.0f;
    sample_idx++;

    for (uint32_t k = 1u; k <= radius; k += 2u) {
        const float w0 = out_kernel->weights[radius + k];
        if (k + 1u <= radius) {
            const float w1   = out_kernel->weights[radius + k + 1u];
            const float wsum = w0 + w1;
            out_kernel->bilinear_weights[sample_idx] = wsum;
            out_kernel->bilinear_offsets[sample_idx] =
                (wsum > 0.0f)
                    ? (((float)k * w0 + (float)(k + 1u) * w1) / wsum)
                    : (float)k;
        } else {
            out_kernel->bilinear_weights[sample_idx] = w0;
            out_kernel->bilinear_offsets[sample_idx] = (float)k;
        }
        sample_idx++;
    }
    out_kernel->bilinear_samples = sample_idx;
    return true;
}

bool agx_dwm_fill_yuv_constants(agx_dwm_color_space_t color_space,
                                bool limited_range,
                                uint32_t width,
                                uint32_t height,
                                dcp_pixel_format_t output_format,
                                agx_dwm_yuv_constants_t *out_consts) {
    if (out_consts == NULL || width == 0u || height == 0u) {
        return false;
    }
    agx_dwm_zero(out_consts, sizeof(*out_consts));

    /* ITU-R Kr, Kb coefficients for BT.601 / BT.709 / BT.2020 */
    float kr = 0.2126f;
    float kb = 0.0722f;
    if (color_space == AGX_DWM_CS_BT601) {
        kr = 0.2990f;
        kb = 0.1140f;
    } else if (color_space == AGX_DWM_CS_BT2020) {
        kr = 0.2627f;
        kb = 0.0593f;
    }
    const float kg = 1.0f - kr - kb;

    const float y_scale  = limited_range ? (255.0f / 219.0f) : 1.0f;
    const float uv_scale = limited_range ? (255.0f / 224.0f) : 1.0f;
    const float y_bias   = limited_range ? (16.0f / 255.0f) : 0.0f;
    const float uv_bias  = 128.0f / 255.0f;

    const float r_v = uv_scale * 2.0f * (1.0f - kr);
    const float g_u = -uv_scale * 2.0f * kb * (1.0f - kb) / kg;
    const float g_v = -uv_scale * 2.0f * kr * (1.0f - kr) / kg;
    const float b_u = uv_scale * 2.0f * (1.0f - kb);

    out_consts->row_r[0] = y_scale;
    out_consts->row_r[1] = 0.0f;
    out_consts->row_r[2] = r_v;
    out_consts->row_r[3] = -(y_scale * y_bias) - (r_v * uv_bias);

    out_consts->row_g[0] = y_scale;
    out_consts->row_g[1] = g_u;
    out_consts->row_g[2] = g_v;
    out_consts->row_g[3] = -(y_scale * y_bias) - ((g_u + g_v) * uv_bias);

    out_consts->row_b[0] = y_scale;
    out_consts->row_b[1] = b_u;
    out_consts->row_b[2] = 0.0f;
    out_consts->row_b[3] = -(y_scale * y_bias) - (b_u * uv_bias);

    out_consts->params[0] = 1.0f / (float)width;
    out_consts->params[1] = 1.0f / (float)height;
    out_consts->params[2] = limited_range ? 1.0f : 0.0f;
    out_consts->params[3] = (output_format != DCP_FMT_B8G8R8X8) ? 1.0f : 0.0f;
    return true;
}
