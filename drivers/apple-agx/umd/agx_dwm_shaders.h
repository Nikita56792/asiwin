/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX2 DWM Shader Micro-Compiler & Pipeline Presets
 *
 * Generates validated AGX2 USC binary shader blobs, compiled D3D12 root
 * signature -> USC uniform layouts, and deterministic 128-bit PSO cache keys
 * for Windows 11 Desktop Window Manager (DWM) & DXGI acceleration:
 *   1. Textured quad composition (premultiplied alpha, sRGB/linear, 8/10-bit)
 *   2. 2-pass separable Gaussian blur (Windows 11 Acrylic & Mica backdrop)
 *   3. NV12 / YUY2 -> BGRA8 / X2R10G10B10 hardware video swapchain conversion
 *   4. Compute tile-blit (32x32 TBDR aligned) & 2x2 mipmap dispatch pipelines
 *
 * Freestanding C11 (zero libc/malloc/libm dependencies).
 */

#ifndef APPLE_AGX_UMD_DWM_SHADERS_H_
#define APPLE_AGX_UMD_DWM_SHADERS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "agx_hw_profile.h"
#include "dcp_color_blit.h"
#include "agx_shader_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_DWM_MAX_USC_CODE_BYTES    256u
#define AGX_DWM_MAX_BLUR_RADIUS       6u  /* Up to 13-tap separable Gaussian */
#define AGX_DWM_MAX_BLUR_TAPS         (AGX_DWM_MAX_BLUR_RADIUS * 2u + 1u)
#define AGX_DWM_MAX_BILINEAR_SAMPLES  (AGX_DWM_MAX_BLUR_RADIUS + 1u)

/* DXGI_FORMAT subset for DWM / DXGI PSO descriptors */
#define AGX_DXGI_FMT_UNKNOWN                  0u
#define AGX_DXGI_FMT_R16G16B16A16_FLOAT       10u
#define AGX_DXGI_FMT_R10G10B10A2_UNORM        24u
#define AGX_DXGI_FMT_R8G8B8A8_UNORM           28u
#define AGX_DXGI_FMT_R8G8B8A8_UNORM_SRGB      29u
#define AGX_DXGI_FMT_B8G8R8A8_UNORM           87u
#define AGX_DXGI_FMT_B8G8R8X8_UNORM           88u
#define AGX_DXGI_FMT_B8G8R8A8_UNORM_SRGB      91u
#define AGX_DXGI_FMT_NV12                     103u
#define AGX_DXGI_FMT_YUY2                     107u

/* AGX2 USC micro-opcode identifiers (little-endian 64-bit instruction words) */
#define AGX_USC_OP_NOP           0x00u
#define AGX_USC_OP_GET_SR        0x11u /* Load thread / pixel / vertex ID */
#define AGX_USC_OP_LD_UNIFORM    0x18u /* Read USC uniform half-register */
#define AGX_USC_OP_LD_VARY       0x21u /* Perspective-correct varying interpolate */
#define AGX_USC_OP_TEX_SAMPLE    0x31u /* Bindless texture sample (bilinear) */
#define AGX_USC_OP_TEX_LOAD      0x32u /* Unfiltered texel fetch (NV12/compute) */
#define AGX_USC_OP_FMAD32        0x41u /* FP32 fused multiply-add */
#define AGX_USC_OP_FADD16        0x42u /* FP16 packed dual ALU */
#define AGX_USC_OP_SRGB_TRANSFER 0x48u /* sRGB <-> linear transfer curve */
#define AGX_USC_OP_PACK_10BIT    0x4Au /* Linear -> X2R10G10B10 bit pack */
#define AGX_USC_OP_BLEND_PREMUL  0x4Cu /* Premultiplied alpha composite */
#define AGX_USC_OP_ST_VARY       0x51u /* Vertex output write */
#define AGX_USC_OP_ST_TILE       0x52u /* TBDR tilebuffer color writeout */
#define AGX_USC_OP_DEVICE_STORE  0x54u /* Compute UAV image/buffer store */
#define AGX_USC_OP_TG_BARRIER    0x61u /* Threadgroup shared memory barrier */
#define AGX_USC_OP_STOP          0x88u /* End of USC shader program */

typedef enum agx_dwm_preset_id {
    AGX_DWM_PRESET_TEXTURED_QUAD      = 0u, /* Window surface premul-alpha quad */
    AGX_DWM_PRESET_ACRYLIC_BLUR_H     = 1u, /* 2-pass Gaussian blur: horizontal */
    AGX_DWM_PRESET_ACRYLIC_BLUR_V     = 2u, /* 2-pass Gaussian blur: vertical + tint */
    AGX_DWM_PRESET_NV12_TO_RGB        = 3u, /* Planar NV12 -> BGRA8 / X2R10G10B10 */
    AGX_DWM_PRESET_YUY2_TO_RGB        = 4u, /* Packed YUY2 -> BGRA8 / X2R10G10B10 */
    AGX_DWM_PRESET_COMPUTE_TILE_BLIT  = 5u, /* 32x32 TBDR tile-aligned compute blit */
    AGX_DWM_PRESET_COMPUTE_MIPMAP     = 6u, /* 2x2 box-filter compute mipmap gen */
    AGX_DWM_PRESET_COUNT              = 7u
} agx_dwm_preset_id_t;

typedef enum agx_dwm_color_space {
    AGX_DWM_CS_BT601  = 0u, /* SD video */
    AGX_DWM_CS_BT709  = 1u, /* HD / SDR video (Windows default) */
    AGX_DWM_CS_BT2020 = 2u  /* UHD / HDR10 video */
} agx_dwm_color_space_t;

typedef enum agx_dwm_backdrop_style {
    AGX_DWM_BACKDROP_ACRYLIC = 0u, /* Translucency + blur + tint + subtle noise */
    AGX_DWM_BACKDROP_MICA    = 1u  /* Low-frequency wallpaper tint blend */
} agx_dwm_backdrop_style_t;

typedef struct agx_dwm_compile_options {
    dcp_pixel_format_t       output_format;       /* BGRA8, X2R10G10B10, X2B10G10R10 */
    bool                     premultiplied_alpha; /* Standard DWM window compositing */
    bool                     srgb_decode;         /* Decode sRGB texture to linear */
    bool                     srgb_encode;         /* Encode linear result to sRGB */
    agx_dwm_backdrop_style_t backdrop_style;      /* Acrylic vs Mica for blur V pass */
    agx_dwm_color_space_t    yuv_color_space;     /* BT.601 / BT.709 / BT.2020 */
    bool                     yuv_limited_range;   /* Studio 16..235 vs full 0..255 */
    uint32_t                 blur_radius;         /* 1..6 (0 => default 4 = 9-tap) */
    uint32_t                 threadgroup_x;       /* Compute CS X (0 => default 8) */
    uint32_t                 threadgroup_y;       /* Compute CS Y (0 => default 8) */
} agx_dwm_compile_options_t;

/* Single compiled USC shader binary (header + inline 16B-aligned bytecode) */
typedef struct agx_dwm_shader_binary {
    agx_shader_blob_header_t header;
    uint8_t                  usc_code[AGX_DWM_MAX_USC_CODE_BYTES];
    uint32_t                 instruction_count;
    bool                     valid;
} agx_dwm_shader_binary_t;

/* Complete compiled DWM pipeline preset (VS+PS or CS + root sig + PSO key) */
typedef struct agx_dwm_compiled_pipeline {
    agx_dwm_preset_id_t      preset_id;
    const char              *name;
    bool                     is_compute;
    agx_dwm_compile_options_t options;
    agx_dwm_shader_binary_t  vs;
    agx_dwm_shader_binary_t  ps;
    agx_dwm_shader_binary_t  cs;
    agx_root_sig_desc_t      root_sig;
    agx_usc_uniform_layout_t uniform_layout;
    agx_pso_desc_t           pso_desc;
    agx_pso_cache_key_t      pso_key;
    uint32_t                 tg_size_x;
    uint32_t                 tg_size_y;
    uint32_t                 tg_size_z;
    bool                     compiled;
} agx_dwm_compiled_pipeline_t;

/* Pre-compiled DWM preset library cached per UMD device */
typedef struct agx_dwm_shader_library {
    const agx_hw_profile_t     *profile;
    dcp_pixel_format_t          output_format;
    agx_dwm_compiled_pipeline_t presets[AGX_DWM_PRESET_COUNT];
    uint32_t                    compiled_count;
    bool                        initialized;
} agx_dwm_shader_library_t;

/* Separable Gaussian blur kernel with bilinear paired tap optimization */
typedef struct agx_dwm_gaussian_kernel {
    uint32_t radius;
    uint32_t tap_count;         /* 2*radius + 1 */
    uint32_t bilinear_samples;  /* Optimized sample count (center + paired taps) */
    float    sigma;
    float    weights[AGX_DWM_MAX_BLUR_TAPS];
    float    bilinear_weights[AGX_DWM_MAX_BILINEAR_SAMPLES];
    float    bilinear_offsets[AGX_DWM_MAX_BILINEAR_SAMPLES];
} agx_dwm_gaussian_kernel_t;

/* Root constants layout for NV12 / YUY2 -> RGB hardware video shader (16 floats) */
typedef struct agx_dwm_yuv_constants {
    float row_r[4]; /* [Y_scale, U_coeff, V_coeff, bias] */
    float row_g[4];
    float row_b[4];
    float params[4]; /* [inv_width, inv_height, range_flag, output_10bit_flag] */
} agx_dwm_yuv_constants_t;

/* Root constants layout for Textured Quad window composition (12 floats) */
typedef struct agx_dwm_quad_constants {
    float rect_ndc[4];     /* [x_scale, y_scale, x_offset, y_offset] */
    float uv_rect[4];      /* [u_min, v_min, u_scale, v_scale] */
    float tint_opacity[4]; /* [r, g, b, premul_alpha] */
} agx_dwm_quad_constants_t;

/* Root constants layout for Acrylic / Mica blur pass (12 floats) */
typedef struct agx_dwm_acrylic_constants {
    float texel_dir[4];    /* [dx, dy, blur_radius, noise_intensity] */
    float tint_color[4];   /* [r, g, b, tint_opacity] */
    float luminosity[4];   /* [luminosity_opacity, exclusion_blend, is_mica, pad] */
} agx_dwm_acrylic_constants_t;

/* ==========================================================================
 * Micro-Compiler, Library & Shader Constant Generators
 * ========================================================================== */

agx_dwm_compile_options_t agx_dwm_default_options(dcp_pixel_format_t output_fmt);

uint32_t agx_dwm_dcp_fmt_to_dxgi(dcp_pixel_format_t fmt, bool srgb);

agx_shader_abi_status_t agx_dwm_compile_preset(
    const agx_hw_profile_t *profile,
    agx_dwm_preset_id_t preset_id,
    const agx_dwm_compile_options_t *options,
    agx_dwm_compiled_pipeline_t *out_pipeline);

agx_shader_abi_status_t agx_dwm_shader_library_init(
    agx_dwm_shader_library_t *lib,
    const agx_hw_profile_t *profile,
    dcp_pixel_format_t output_format);

const agx_dwm_compiled_pipeline_t *agx_dwm_shader_library_get(
    const agx_dwm_shader_library_t *lib,
    agx_dwm_preset_id_t preset_id);

bool agx_dwm_compute_gaussian_kernel(float sigma,
                                     uint32_t radius,
                                     agx_dwm_gaussian_kernel_t *out_kernel);

bool agx_dwm_fill_yuv_constants(agx_dwm_color_space_t color_space,
                                bool limited_range,
                                uint32_t width,
                                uint32_t height,
                                dcp_pixel_format_t output_format,
                                agx_dwm_yuv_constants_t *out_consts);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_UMD_DWM_SHADERS_H_ */
