/*
 * QEMU Geforce NV2A pixel shader translation
 *
 * Copyright (c) 2013 espes
 * Copyright (c) 2015 Jannik Vogel
 * Copyright (c) 2020-2025 Matt Borgerson
 *
 * Based on:
 * Cxbx, PixelShader.cpp
 * Copyright (c) 2004 Aaron Robinson <caustik@caustik.com>
 *                    Kingofc <kingofc@freenet.de>
 * Xeon, XBD3DPixelShader.cpp
 * Copyright (c) 2003 _SF_
 * Copyright (c) 2026 Réda Chérif-Touil
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 or
 * (at your option) version 3 of the License.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/fast-hash.h"
#include "hw/xbox/nv2a/debug.h"
#include "hw/xbox/nv2a/pgraph/pgraph.h"
#include "shaders.h"
#include "psh.h"

DEF_UNIFORM_INFO_ARR(PshUniform, PSH_UNIFORM_DECL_X)

static void psh_zero_combiner_fields(PshState *state)
{
    state->combiner_control = 0;
    state->final_inputs_0 = 0;
    state->final_inputs_1 = 0;
    memset(state->rgb_inputs, 0, sizeof(state->rgb_inputs));
    memset(state->rgb_outputs, 0, sizeof(state->rgb_outputs));
    memset(state->alpha_inputs, 0, sizeof(state->alpha_inputs));
    memset(state->alpha_outputs, 0, sizeof(state->alpha_outputs));
}

static void psh_zero_alpha_fields(PshState *state)
{
    state->alpha_test = false;
    memset(state->alphakill, 0, sizeof(state->alphakill));
}

static uint64_t psh_family_hash(const PshState *state)
{
    PshState family = *state;
    psh_zero_combiner_fields(&family);
    psh_zero_alpha_fields(&family);
    family.combiner_dynamic = false;
    family.alpha_dynamic = false;
    return fast_hash((const uint8_t *)&family, sizeof(family));
}

/* Combiner families (a state minus its combiner program and alpha state):
 * specialising pays while the program stays put. From a family's third
 * distinct program on, its dynamic sibling (combiner and alpha in uniforms)
 * is queued for compile, as first-meet cover while exact programs build.
 * HEURISTIC: the session's first 256 families are tracked; a later one stays
 * specialised (performance only). */
static struct {
    uint64_t family, comb, comb2;
    bool vary, queued, ready;
} psh_seen[256];
static unsigned psh_seen_n;

static PshState psh_pending[8];
static unsigned psh_pending_r, psh_pending_w;

static int psh_family_note(const PshState *state)
{
    uint64_t fh = psh_family_hash(state);

    uint32_t sig[35];
    sig[0] = state->combiner_control;
    sig[1] = state->final_inputs_0;
    sig[2] = state->final_inputs_1;
    memcpy(&sig[3], state->rgb_inputs, sizeof(state->rgb_inputs));
    memcpy(&sig[11], state->rgb_outputs, sizeof(state->rgb_outputs));
    memcpy(&sig[19], state->alpha_inputs, sizeof(state->alpha_inputs));
    memcpy(&sig[27], state->alpha_outputs, sizeof(state->alpha_outputs));
    uint64_t ch = fast_hash((const uint8_t *)sig, sizeof(sig));

    for (unsigned i = 0; i < psh_seen_n; i++) {
        if (psh_seen[i].family != fh) {
            continue;
        }
        if (psh_seen[i].comb != ch) {
            if (!psh_seen[i].comb2) {
                psh_seen[i].comb2 = ch;
            } else if (psh_seen[i].comb2 != ch && !psh_seen[i].vary) {
                /* Bump on the transition only: each bump forces one state
                 * rebuild past the NOTDIRTY fast path. */
                psh_seen[i].vary = true;
                pgraph_glsl_dynamic_gen++;
            }
        }
        return i;
    }

    if (psh_seen_n < ARRAY_SIZE(psh_seen)) {
        psh_seen[psh_seen_n].family = fh;
        psh_seen[psh_seen_n].comb = ch;
        psh_seen[psh_seen_n].comb2 = 0;
        psh_seen[psh_seen_n].vary = false;
        psh_seen[psh_seen_n].queued = false;
        psh_seen[psh_seen_n].ready = false;
        return psh_seen_n++;
    }
    return -1;
}

bool pgraph_glsl_psh_dynamic_pending_take(PshState *out)
{
    if (psh_pending_r == psh_pending_w) {
        return false;
    }
    *out = psh_pending[psh_pending_r % ARRAY_SIZE(psh_pending)];
    psh_pending_r++;
    return true;
}

void pgraph_glsl_psh_dynamic_ready(const PshState *state)
{
    pgraph_glsl_dynamic_gen++;
    uint64_t fh = psh_family_hash(state);
    for (unsigned i = 0; i < psh_seen_n; i++) {
        if (psh_seen[i].family == fh) {
            psh_seen[i].ready = true;
            return;
        }
    }
}

/* Canonical dynamic sibling of a state: same family, combiner and alpha
 * carried in uniforms. Returns false when the state already is its own
 * sibling (or the interpreter path is disabled). */
bool pgraph_glsl_psh_canonicalize_dynamic(PshState *state)
{
    if (!pgraph_gpu_boost_gl() || state->combiner_dynamic) {
        return false;
    }
    state->alpha_dynamic = true;
    psh_zero_alpha_fields(state);
    state->combiner_dynamic = true;
    psh_zero_combiner_fields(state);
    return true;
}

// TODO: https://github.com/xemu-project/xemu/issues/2260
//   Investigate how color keying is handled for components with no alpha or
//   only alpha.
static uint32_t get_colorkey_mask(unsigned int color_format)
{
    switch (color_format) {
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_X1R5G5B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_X8R8G8B8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_X1R5G5B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_X8R8G8B8:
        return 0x00FFFFFF;

    default:
        return 0xFFFFFFFF;
    }
}

static uint32_t get_color_key_mask_for_texture(PGRAPHState *pg, int i)
{
    assert(i < NV2A_MAX_TEXTURES);
    uint32_t fmt = pgraph_reg_r(pg, NV_PGRAPH_TEXFMT0 + i * 4);
    unsigned int color_format = GET_MASK(fmt, NV_PGRAPH_TEXFMT0_COLOR);
    return get_colorkey_mask(color_format);
}

#ifdef LIBRETRO
/* Native 2D Sampling, Texture Filtering (ui/libretro.c) */
extern int xemu_libretro_native_2d;
extern int xemu_libretro_texture_nearest;
#else
static int xemu_libretro_native_2d;
static int xemu_libretro_texture_nearest;
#endif

/* PshState.clamp_tex_scale for the pending draw: the Internal Resolution
 * Scale while Native 2D Sampling applies (on, above 1x), else 0. Additively
 * blended draws are no longer left out: that missed MM3's transparent
 * headlight texture, which then took the post-processing texture beside it
 * (xemu-project/xemu#1771), and Breakdown's menu; with the option off by
 * default and meant per game, a miss is worse than a glare sampled at 1x
 * (NNshi) */
int pgraph_glsl_native_2d_scale(PGRAPHState *pg)
{
    if (!qatomic_read(&xemu_libretro_native_2d) ||
        pg->surface_scale_factor <= 1) {
        return 0;
    }
    return MIN(pg->surface_scale_factor, 255);
}

/* Colour formats whose signed channels are decoded as they are (G8B8 has
 * its own byte mapping) */
static bool signed_rgba_format(unsigned int color_format)
{
    switch (color_format) {
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_A1R5G5B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_X1R5G5B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_A4R4G4B4:
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_R5G6B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_A8R8G8B8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_X8R8G8B8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_L_DXT1_A1R5G5B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_L_DXT23_A8R8G8B8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_L_DXT45_A8R8G8B8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_A1R5G5B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_R5G6B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_A8R8G8B8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_X1R5G5B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_A4R4G4B4:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_X8R8G8B8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_A8B8G8R8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_B8G8R8A8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_R8G8B8A8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_A8B8G8R8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_B8G8R8A8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_R8G8B8A8:
        return true;
    default:
        return false;
    }
}

static bool signed_rgba_has_alpha(unsigned int color_format)
{
    switch (color_format) {
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_X1R5G5B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_R5G6B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_X8R8G8B8:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_R5G6B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_X1R5G5B5:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_X8R8G8B8:
        return false;
    default:
        return true;
    }
}

int pgraph_glsl_signed_blend(PGRAPHState *pg)
{
    const uint32_t blend = pgraph_reg_r(pg, NV_PGRAPH_BLEND);
    const unsigned int equation = GET_MASK(blend, NV_PGRAPH_BLEND_EQN);
    return (blend & NV_PGRAPH_BLEND_EN) && equation >= 5 ? equation : 0;
}

void pgraph_glsl_set_psh_state(PGRAPHState *pg, PshState *state)
{
    state->clamp_tex_scale = pgraph_glsl_native_2d_scale(pg);
    state->signed_blend = pgraph_glsl_signed_blend(pg);
    state->signed_rgba = 0;
    state->signed_clamp = 0;
    /* the game's own render targets (bloom, blur, the 3D picture) are read
     * as the game asks (NNshi) */
    state->clamp_tex_rt = state->clamp_tex_scale ? pg->tex_units_rt : 0;
    /* high 4 bits: the units that are scaled depth buffers, low 4: those
     * read through zpickTex (shaders.c compares the high ones) */
    state->zeta_pick = (pg->tex_units_zeta & 0xf) << 4;
    state->zeta_y16 = pg->tex_units_y16 & 0xf;
    state->zeta_direct = pg->tex_units_zdirect & 0xf;
    state->window_clip_exclusive = pgraph_reg_r(pg, NV_PGRAPH_SETUPRASTER) &
                                   NV_PGRAPH_SETUPRASTER_WINDOWCLIPTYPE;
    state->combiner_control = pgraph_reg_r(pg, NV_PGRAPH_COMBINECTL);
    state->shader_stage_program = pgraph_reg_r(pg, NV_PGRAPH_SHADERPROG);
    state->other_stage_input = pgraph_reg_r(pg, NV_PGRAPH_SHADERCTL);
    state->final_inputs_0 = pgraph_reg_r(pg, NV_PGRAPH_COMBINESPECFOG0);
    state->final_inputs_1 = pgraph_reg_r(pg, NV_PGRAPH_COMBINESPECFOG1);

    state->alpha_test = pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0) &
                        NV_PGRAPH_CONTROL_0_ALPHATESTENABLE;

    state->point_sprite = pgraph_reg_r(pg, NV_PGRAPH_SETUPRASTER) &
                          NV_PGRAPH_SETUPRASTER_POINTSMOOTHENABLE;

    state->shadow_depth_func =
        (enum PshShadowDepthFunc)GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_SHADOWCTL),
                                          NV_PGRAPH_SHADOWCTL_SHADOW_ZFUNC);
    state->z_perspective = pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0) &
                           NV_PGRAPH_CONTROL_0_Z_PERSPECTIVE_ENABLE;

    state->smooth_shading = GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_CONTROL_3),
                                     NV_PGRAPH_CONTROL_3_SHADEMODE) ==
                            NV_PGRAPH_CONTROL_3_SHADEMODE_SMOOTH;

    state->depth_clipping =
        GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_ZCOMPRESSOCCLUDE),
                 NV_PGRAPH_ZCOMPRESSOCCLUDE_ZCLAMP_EN) ==
        NV_PGRAPH_ZCOMPRESSOCCLUDE_ZCLAMP_EN_CULL;

    int num_stages = pgraph_reg_r(pg, NV_PGRAPH_COMBINECTL) & 0xFF;
    for (int i = 0; i < num_stages; i++) {
        state->rgb_inputs[i] =
            pgraph_reg_r(pg, NV_PGRAPH_COMBINECOLORI0 + i * 4);
        state->rgb_outputs[i] =
            pgraph_reg_r(pg, NV_PGRAPH_COMBINECOLORO0 + i * 4);
        state->alpha_inputs[i] =
            pgraph_reg_r(pg, NV_PGRAPH_COMBINEALPHAI0 + i * 4);
        state->alpha_outputs[i] =
            pgraph_reg_r(pg, NV_PGRAPH_COMBINEALPHAO0 + i * 4);
    }

    for (int i = 0; i < 4; i++) {
        state->g8b8_signed[i] = 0;
        for (int j = 0; j < 4; j++) {
            state->compare_mode[i][j] =
                (pgraph_reg_r(pg, NV_PGRAPH_SHADERCLIPMODE) >> (4 * i + j)) & 1;
        }

        uint32_t ctl_0 = pgraph_reg_r(pg, NV_PGRAPH_TEXCTL0_0 + i * 4);
        bool enabled = pgraph_is_texture_stage_active(pg, i) &&
                       (ctl_0 & NV_PGRAPH_TEXCTL0_0_ENABLE);
        if (!enabled) {
            continue;
        }

        state->alphakill[i] = ctl_0 & NV_PGRAPH_TEXCTL0_0_ALPHAKILLEN;
        state->colorkey_mode[i] = ctl_0 & NV_PGRAPH_TEXCTL0_0_COLORKEYMODE;

        uint32_t tex_fmt = pgraph_reg_r(pg, NV_PGRAPH_TEXFMT0 + i * 4);
        state->dim_tex[i] = GET_MASK(tex_fmt, NV_PGRAPH_TEXFMT0_DIMENSIONALITY);

        unsigned int color_format = GET_MASK(tex_fmt, NV_PGRAPH_TEXFMT0_COLOR);
        BasicColorFormatInfo f = kelvin_color_format_info_map[color_format];
        state->rect_tex[i] = f.linear;
        state->tex_x8y24[i] =
            color_format ==
                NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_DEPTH_X8_Y24_FIXED ||
            color_format ==
                NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_DEPTH_X8_Y24_FLOAT;

        uint32_t border_source =
            GET_MASK(tex_fmt, NV_PGRAPH_TEXFMT0_BORDER_SOURCE);
        bool cubemap = GET_MASK(tex_fmt, NV_PGRAPH_TEXFMT0_CUBEMAPENABLE);
        state->tex_cubemap[i] = cubemap;
        state->border_adjust[i] = false;
        if (border_source != NV_PGRAPH_TEXFMT0_BORDER_SOURCE_COLOR) {
            if (!f.linear && !cubemap) {
                state->border_adjust[i] = true;
            } else {
                NV2A_UNIMPLEMENTED(
                    "Border source texture with linear %d cubemap %d", f.linear,
                    cubemap);
            }
        }

        state->shadow_map[i] = f.depth;

        uint32_t filter = pgraph_reg_r(pg, NV_PGRAPH_TEXFILTER0 + i * 4);
        unsigned int min_filter = GET_MASK(filter, NV_PGRAPH_TEXFILTER0_MIN);
        enum ConvolutionFilter kernel = CONVOLUTION_FILTER_DISABLED;
        /* FIXME: We do not distinguish between min and mag when
         * performing convolution. Just use it if specified for min (common AA
         * case).
         */
        if (min_filter == NV_PGRAPH_TEXFILTER0_MIN_CONVOLUTION_2D_LOD0) {
            int k = GET_MASK(filter, NV_PGRAPH_TEXFILTER0_CONVOLUTION_KERNEL);
            assert(k == NV_PGRAPH_TEXFILTER0_CONVOLUTION_KERNEL_QUINCUNX ||
                   k == NV_PGRAPH_TEXFILTER0_CONVOLUTION_KERNEL_GAUSSIAN_3);
            kernel = (enum ConvolutionFilter)k;
        }

        state->conv_tex[i] = kernel;
        /* Signed G8B8. Mixed LOD0 filters choose reconstruction from the
         * sampler's computed LOD; mipmapped filtering decodes each mip's taps. */
        bool gb = color_format == NV097_SET_TEXTURE_FORMAT_COLOR_SZ_G8B8 ||
                  color_format == NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_G8B8;
        /* Other colour formats read with signed channels: the same decode
         * on each channel as it is (NNshi: Fable A8R8G8B8, Midnight Club 3
         * DXT1, Gunvalkyrie R5G6B5, Crimson Skies A8B8G8R8) */
        bool rgba = signed_rgba_format(color_format);
        bool sg = gb || rgba;
        unsigned mode = (state->shader_stage_program >> (i * 5)) & 31;
        unsigned mag_filter = GET_MASK(filter, NV_PGRAPH_TEXFILTER0_MAG);
        bool linear_filter = mag_filter == 2 &&
            (min_filter == NV_PGRAPH_TEXFILTER0_MIN_TENT_LOD0 ||
             min_filter == NV_PGRAPH_TEXFILTER0_MIN_TENT_NEARESTLOD ||
             min_filter == NV_PGRAPH_TEXFILTER0_MIN_TENT_TENT_LOD);
        bool point_filter = mag_filter == 1 &&
            (min_filter == NV_PGRAPH_TEXFILTER0_MIN_BOX_LOD0 ||
             min_filter == NV_PGRAPH_TEXFILTER0_MIN_BOX_NEARESTLOD ||
             min_filter == NV_PGRAPH_TEXFILTER0_MIN_BOX_TENT_LOD);
        /* Native 2D Sampling: bit 4 + n of clamp_tex_rt, unit n is read
         * with a filtering (not point) mag filter, which takes the 1x
         * centre as it is (clampTex below) - unless Texture Filtering forces
         * Nearest Neighbor, whose sampler is point */
        if (state->clamp_tex_scale && mag_filter != 1 &&
            !qatomic_read(&xemu_libretro_texture_nearest)) {
            state->clamp_tex_rt |= 1 << (4 + i);
        }
        /* Scaled depth: a point-sampled depth buffer at the
         * internal resolution (PshState.zeta_pick) */
        if ((pg->tex_units_zeta & (1 << i)) && mag_filter == 1 &&
            !cubemap && state->dim_tex[i] == 2) {
            state->zeta_pick |= 1 << i;
        }
        bool mixed_filter =
            (mag_filter == 1 && min_filter == NV_PGRAPH_TEXFILTER0_MIN_TENT_LOD0) ||
            (mag_filter == 2 && min_filter == NV_PGRAPH_TEXFILTER0_MIN_BOX_LOD0);
        bool mip_filter = false;
        bool mip_lod0 = false;
        unsigned clamp_uv = 0;
        if (sg && !f.linear && !cubemap && state->dim_tex[i] == 2 &&
            GET_MASK(tex_fmt, NV_PGRAPH_TEXFMT0_MIPMAP_LEVELS) > 1 &&
            (linear_filter || point_filter)) {
            uint32_t address = pgraph_reg_r(pg, NV_PGRAPH_TEXADDRESS0 + i * 4);
            TextureShape shape = pgraph_get_texture_shape(pg, i);
            mip_lod0 = shape.max_mipmap_level == 0;
            /* GL uses BASE_LEVEL for the lower clamp, while Vulkan uses
             * minLod. Leave nonzero lower clamps and other address modes on
             * the existing path until their backend differences are covered.
             * The other formats also take clamp to edge. */
            unsigned addr_u = GET_MASK(address, NV_PGRAPH_TEXADDRESS0_ADDRU);
            unsigned addr_v = GET_MASK(address, NV_PGRAPH_TEXADDRESS0_ADDRV);
            bool u_ok = addr_u == NV_PGRAPH_TEXADDRESS0_ADDRU_WRAP ||
                (rgba && addr_u == NV_PGRAPH_TEXADDRESS0_ADDRU_CLAMP_TO_EDGE);
            bool v_ok = addr_v == NV_PGRAPH_TEXADDRESS0_ADDRU_WRAP ||
                (rgba && addr_v == NV_PGRAPH_TEXADDRESS0_ADDRU_CLAMP_TO_EDGE);
            clamp_uv = (addr_u == NV_PGRAPH_TEXADDRESS0_ADDRU_CLAMP_TO_EDGE ?
                        1 : 0) |
                       (addr_v == NV_PGRAPH_TEXADDRESS0_ADDRU_CLAMP_TO_EDGE ?
                        2 : 0);
            mip_filter = shape.min_mipmap_level == 0 && u_ok && v_ok &&
                min_filter >= NV_PGRAPH_TEXFILTER0_MIN_BOX_NEARESTLOD &&
                min_filter <= NV_PGRAPH_TEXFILTER0_MIN_TENT_TENT_LOD;
        }
        if (sg && mode == PS_TEXTUREMODES_PROJECT2D && !cubemap &&
            state->dim_tex[i] == 2 && !state->border_adjust[i] &&
            (GET_MASK(tex_fmt, NV_PGRAPH_TEXFMT0_MIPMAP_LEVELS) == 1 || mip_filter) &&
            state->colorkey_mode[i] == COLOR_KEY_NONE &&
            !(state->alphakill[i] && (filter & NV_PGRAPH_TEXFILTER0_ASIGNED)) &&
            (linear_filter || point_filter || mixed_filter)) {
            unsigned signs =
                ((filter & NV_PGRAPH_TEXFILTER0_BSIGNED) ? 1 : 0) |
                ((filter & NV_PGRAPH_TEXFILTER0_GSIGNED) ? 2 : 0) |
                ((filter & NV_PGRAPH_TEXFILTER0_RSIGNED) ? 4 : 0) |
                ((filter & NV_PGRAPH_TEXFILTER0_ASIGNED) ? 8 : 0);
            /* A format without alpha reads it as 1.0, not as a signed
             * 0xFF (-1/127) */
            if (rgba && !signed_rgba_has_alpha(color_format)) {
                signs &= ~8u;
            }
            if (signs && rgba) {
                state->signed_rgba |= 1 << i;
                if (mip_filter) {
                    state->signed_clamp |= ((clamp_uv & 1) << i) |
                                           ((clamp_uv >> 1) << (4 + i));
                }
            }
            if (signs) {
                state->g8b8_signed[i] = signs | (linear_filter ? 16 : 0) |
                    (mixed_filter ? 64 | (mag_filter == 2 ? 32 : 16) : 0) |
                    (mip_filter ? 128 | (min_filter >=
                        NV_PGRAPH_TEXFILTER0_MIN_BOX_TENT_LOD ? 64 : 0) |
                        (mip_lod0 ? 32 : 0) : 0);
            }
        }
        /* Debug > Profiler, Renderer Counters: every texture read with
         * signed channels, and whether its shader decodes them */
        if (filter & (NV_PGRAPH_TEXFILTER0_ASIGNED |
                      NV_PGRAPH_TEXFILTER0_RSIGNED |
                      NV_PGRAPH_TEXFILTER0_GSIGNED |
                      NV_PGRAPH_TEXFILTER0_BSIGNED) &&
            qatomic_read(&nv2a_prof_signed_on)) {
            uint32_t address = pgraph_reg_r(pg, NV_PGRAPH_TEXADDRESS0 + i * 4);
            nv2a_signed_tex_note(
                i, color_format,
                ((filter & NV_PGRAPH_TEXFILTER0_RSIGNED) ? 4 : 0) |
                ((filter & NV_PGRAPH_TEXFILTER0_GSIGNED) ? 2 : 0) |
                ((filter & NV_PGRAPH_TEXFILTER0_BSIGNED) ? 1 : 0) |
                ((filter & NV_PGRAPH_TEXFILTER0_ASIGNED) ? 8 : 0),
                mode, mag_filter, min_filter,
                GET_MASK(tex_fmt, NV_PGRAPH_TEXFMT0_MIPMAP_LEVELS),
                state->dim_tex[i], cubemap, f.linear,
                GET_MASK(address, NV_PGRAPH_TEXADDRESS0_ADDRU),
                GET_MASK(address, NV_PGRAPH_TEXADDRESS0_ADDRV),
                state->border_adjust[i], state->colorkey_mode[i],
                state->alphakill[i], mip_filter, state->g8b8_signed[i]);
        }
    }

    state->surface_zeta_format = pg->surface_shape.zeta_format;
    unsigned int z_format = GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_SETUPRASTER),
                                     NV_PGRAPH_SETUPRASTER_Z_FORMAT);

    switch (pg->surface_shape.zeta_format) {
    case NV097_SET_SURFACE_FORMAT_ZETA_Z16:
        state->depth_format =
            z_format ? DEPTH_FORMAT_F16 : DEPTH_FORMAT_D16;
        break;
    case NV097_SET_SURFACE_FORMAT_ZETA_Z24S8:
        state->depth_format =
            z_format ? DEPTH_FORMAT_F24 : DEPTH_FORMAT_D24;
        break;
    default:
        fprintf(stderr, "Unknown zeta surface format: 0x%x\n", pg->surface_shape.zeta_format);
        assert(!"Unknown zeta surface format");
        break;
    }

    state->combiner_dynamic = false;
    state->alpha_dynamic = false;
    if (pgraph_gpu_boost_gl()) {
        int i = psh_family_note(state);
        /* The sibling is transient cover, not a destination: the raw state
         * flows, and first meet serves the sibling only while the exact
         * program builds off-thread. A sibling queued or already compiled
         * needs nothing more here. */
        if (i >= 0 && psh_seen[i].vary && !psh_seen[i].ready &&
            !psh_seen[i].queued &&
            psh_pending_w - psh_pending_r < ARRAY_SIZE(psh_pending)) {
            PshState dyn = *state;
            pgraph_glsl_psh_canonicalize_dynamic(&dyn);
            psh_pending[psh_pending_w % ARRAY_SIZE(psh_pending)] = dyn;
            psh_pending_w++;
            psh_seen[i].queued = true;
        }
    }
}

struct InputInfo {
    int reg, mod, chan;
};

struct InputVarInfo {
    struct InputInfo a, b, c, d;
};

struct FCInputInfo {
    struct InputInfo a, b, c, d, e, f, g;
    bool v1r0_sum, clamp_sum, inv_v1, inv_r0, enabled;
};

struct OutputInfo {
    int ab, cd, muxsum, flags, ab_op, cd_op, muxsum_op,
        mapping, ab_alphablue, cd_alphablue;
};

struct PSStageInfo {
    struct InputVarInfo rgb_input, alpha_input;
    struct OutputInfo rgb_output, alpha_output;
    int c0, c1;
};

struct PixelShader {
    GenPshGlslOptions opts;
    const PshState *state;

    int num_stages, flags;
    struct PSStageInfo stage[8];
    struct FCInputInfo final_input;
    int tex_modes[4], input_tex[4], dot_map[4];

    MString *varE, *varF;
    MString *code;
    int cur_stage;

    int num_var_refs;
    char var_refs[32][32];
    int num_const_refs;
    char const_refs[32][32];
};

static void add_var_ref(struct PixelShader *ps, const char *var)
{
    int i;
    for (i=0; i<ps->num_var_refs; i++) {
        if (strcmp((char*)ps->var_refs[i], var) == 0) return;
    }
    strcpy((char*)ps->var_refs[ps->num_var_refs++], var);
}

static void add_const_ref(struct PixelShader *ps, const char *var)
{
    int i;
    for (i=0; i<ps->num_const_refs; i++) {
        if (strcmp((char*)ps->const_refs[i], var) == 0) return;
    }
    strcpy((char*)ps->const_refs[ps->num_const_refs++], var);
}

static MString* get_var(struct PixelShader *ps, int reg, bool is_dest)
{
    switch (reg) {
    case PS_REGISTER_DISCARD:
        if (is_dest) {
            return mstring_from_str("");
        } else {
            return mstring_from_str("vec4(0.0)");
        }
        break;
    case PS_REGISTER_C0:
        if (ps->flags & PS_COMBINERCOUNT_UNIQUE_C0 || ps->cur_stage == 8) {
            MString *reg_name = mstring_from_fmt("c0_%d", ps->cur_stage);
            add_const_ref(ps, mstring_get_str(reg_name));
            return reg_name;
        } else {  // Same c0
            add_const_ref(ps, "c0_0");
            return mstring_from_str("c0_0");
        }
        break;
    case PS_REGISTER_C1:
        if (ps->flags & PS_COMBINERCOUNT_UNIQUE_C1 || ps->cur_stage == 8) {
            MString *reg_name = mstring_from_fmt("c1_%d", ps->cur_stage);
            add_const_ref(ps, mstring_get_str(reg_name));
            return reg_name;
        } else {  // Same c1
            add_const_ref(ps, "c1_0");
            return mstring_from_str("c1_0");
        }
        break;
    case PS_REGISTER_FOG:
        return mstring_from_str("pFog");
    case PS_REGISTER_V0:
        return mstring_from_str("v0");
    case PS_REGISTER_V1:
        return mstring_from_str("v1");
    case PS_REGISTER_T0:
        return mstring_from_str("t0");
    case PS_REGISTER_T1:
        return mstring_from_str("t1");
    case PS_REGISTER_T2:
        return mstring_from_str("t2");
    case PS_REGISTER_T3:
        return mstring_from_str("t3");
    case PS_REGISTER_R0:
        add_var_ref(ps, "r0");
        return mstring_from_str("r0");
    case PS_REGISTER_R1:
        add_var_ref(ps, "r1");
        return mstring_from_str("r1");
    case PS_REGISTER_V1R0_SUM:
        add_var_ref(ps, "r0");
        if (ps->final_input.clamp_sum) {
            return mstring_from_fmt(
                    "clamp(vec4(%s.rgb + %s.rgb, 0.0), 0.0, 1.0)",
                    ps->final_input.inv_v1 ? "(1.0 - v1)" : "v1",
                    ps->final_input.inv_r0 ? "(1.0 - r0)" : "r0");
        } else {
            return mstring_from_fmt(
                    "vec4(%s.rgb + %s.rgb, 0.0)",
                    ps->final_input.inv_v1 ? "(1.0 - v1)" : "v1",
                    ps->final_input.inv_r0 ? "(1.0 - r0)" : "r0");
        }
    case PS_REGISTER_EF_PROD:
        return mstring_from_fmt("vec4(%s * %s, 0.0)",
                                mstring_get_str(ps->varE),
                                mstring_get_str(ps->varF));
    default:
        fprintf(stderr, "Invalid register for get var: %d\n", reg);
        assert(!"Invalid register for get_var");
        return NULL;
    }
}

static MString* get_input_var(struct PixelShader *ps, struct InputInfo in, bool is_alpha)
{
    MString *reg = get_var(ps, in.reg, false);

    if (!is_alpha) {
        switch (in.chan) {
        case PS_CHANNEL_RGB:
            mstring_append(reg, ".rgb");
            break;
        case PS_CHANNEL_ALPHA:
            mstring_append(reg, ".aaa");
            break;
        default:
            fprintf(stderr, "Invalid PS_CHANNEL format: %d\n", in.chan);
            assert(!"Invalid PS_CHANNEL format - expected RGB or ALPHA");
            break;
        }
    } else {
        switch (in.chan) {
        case PS_CHANNEL_BLUE:
            mstring_append(reg, ".b");
            break;
        case PS_CHANNEL_ALPHA:
            mstring_append(reg, ".a");
            break;
        default:
            fprintf(stderr, "Invalid PS_CHANNEL format: %d\n", in.chan);
            assert(!"Invalid PS_CHANNEL format - expected BLUE or ALPHA");
            break;
        }
    }

    MString *res;
    switch (in.mod) {
    case PS_INPUTMAPPING_UNSIGNED_IDENTITY:
        res = mstring_from_fmt("max(%s, 0.0)", mstring_get_str(reg));
        break;
    case PS_INPUTMAPPING_UNSIGNED_INVERT:
        res = mstring_from_fmt("(1.0 - clamp(%s, 0.0, 1.0))", mstring_get_str(reg));
        break;
    case PS_INPUTMAPPING_EXPAND_NORMAL:
        res = mstring_from_fmt("(2.0 * max(%s, 0.0) - 1.0)", mstring_get_str(reg));
        break;
    case PS_INPUTMAPPING_EXPAND_NEGATE:
        res = mstring_from_fmt("(-2.0 * max(%s, 0.0) + 1.0)", mstring_get_str(reg));
        break;
    case PS_INPUTMAPPING_HALFBIAS_NORMAL:
        res = mstring_from_fmt("(max(%s, 0.0) - 0.5)", mstring_get_str(reg));
        break;
    case PS_INPUTMAPPING_HALFBIAS_NEGATE:
        res = mstring_from_fmt("(-max(%s, 0.0) + 0.5)", mstring_get_str(reg));
        break;
    case PS_INPUTMAPPING_SIGNED_IDENTITY:
        mstring_ref(reg);
        res = reg;
        break;
    case PS_INPUTMAPPING_SIGNED_NEGATE:
        res = mstring_from_fmt("-%s", mstring_get_str(reg));
        break;
    default:
        fprintf(stderr, "Invalid PS_INPUTMAPPING mode: %d\n", in.mod);
        assert(!"Invalid PS_INPUTMAPPING mode");
        break;
    }

    mstring_unref(reg);
    return res;
}

static MString* get_output(MString *reg, int mapping)
{
    MString *res;
    switch (mapping) {
    case PS_COMBINEROUTPUT_IDENTITY:
        mstring_ref(reg);
        res = reg;
        break;
    case PS_COMBINEROUTPUT_BIAS:
        res = mstring_from_fmt("(%s - 0.5)", mstring_get_str(reg));
        break;
    case PS_COMBINEROUTPUT_SHIFTLEFT_1:
        res = mstring_from_fmt("(%s * 2.0)", mstring_get_str(reg));
        break;
    case PS_COMBINEROUTPUT_SHIFTLEFT_1_BIAS:
        res = mstring_from_fmt("((%s - 0.5) * 2.0)", mstring_get_str(reg));
        break;
    case PS_COMBINEROUTPUT_SHIFTLEFT_2:
        res = mstring_from_fmt("(%s * 4.0)", mstring_get_str(reg));
        break;
    case PS_COMBINEROUTPUT_SHIFTRIGHT_1:
        res = mstring_from_fmt("(%s / 2.0)", mstring_get_str(reg));
        break;
    default:
        /* The field's encodings 0x28 and 0x38 have no defined meaning; it
         * comes from a guest register, so pass through unscaled, no abort. */
        mstring_ref(reg);
        res = reg;
        break;
    }
    return res;
}

static MString* add_stage_code(struct PixelShader *ps,
                               struct InputVarInfo input,
                               struct OutputInfo output,
                               const char *write_mask, bool is_alpha)
{
    MString *ret = mstring_new();
    MString *a = get_input_var(ps, input.a, is_alpha);
    MString *b = get_input_var(ps, input.b, is_alpha);
    MString *c = get_input_var(ps, input.c, is_alpha);
    MString *d = get_input_var(ps, input.d, is_alpha);

    const char *caster = "";
    if (strlen(write_mask) == 3) {
        caster = "vec3";
    }

    MString *ab;
    if (output.ab_op == PS_COMBINEROUTPUT_AB_DOT_PRODUCT) {
        ab = mstring_from_fmt("dot(%s, %s)",
                              mstring_get_str(a), mstring_get_str(b));
    } else {
        ab = mstring_from_fmt("(%s * %s)",
                              mstring_get_str(a), mstring_get_str(b));
    }

    MString *cd;
    if (output.cd_op == PS_COMBINEROUTPUT_CD_DOT_PRODUCT) {
        cd = mstring_from_fmt("dot(%s, %s)",
                              mstring_get_str(c), mstring_get_str(d));
    } else {
        cd = mstring_from_fmt("(%s * %s)",
                              mstring_get_str(c), mstring_get_str(d));
    }

    MString *ab_mapping = get_output(ab, output.mapping);
    MString *cd_mapping = get_output(cd, output.mapping);
    MString *ab_dest = get_var(ps, output.ab, true);
    MString *cd_dest = get_var(ps, output.cd, true);
    MString *muxsum_dest = get_var(ps, output.muxsum, true);

    bool assign_ab = false;
    bool assign_cd = false;
    bool assign_muxsum = false;

    if (mstring_get_length(ab_dest)) {
        mstring_append_fmt(ps->code, "ab.%s = clamp(%s(%s), -1.0, 1.0);\n",
                           write_mask, caster, mstring_get_str(ab_mapping));
        assign_ab = true;
    } else {
        mstring_unref(ab_dest);
        mstring_ref(ab_mapping);
        ab_dest = ab_mapping;
    }

    if (mstring_get_length(cd_dest)) {
        mstring_append_fmt(ps->code, "cd.%s = clamp(%s(%s), -1.0, 1.0);\n",
                           write_mask, caster, mstring_get_str(cd_mapping));
        assign_cd = true;
    } else {
        mstring_unref(cd_dest);
        mstring_ref(cd_mapping);
        cd_dest = cd_mapping;
    }

    MString *muxsum;
    if (output.muxsum_op == PS_COMBINEROUTPUT_AB_CD_SUM) {
        muxsum = mstring_from_fmt("(%s + %s)", mstring_get_str(ab),
                                  mstring_get_str(cd));
    } else {
        muxsum = mstring_from_fmt("((%s) ? %s(%s) : %s(%s))",
                                  (ps->flags & PS_COMBINERCOUNT_MUX_MSB) ?
                                      "r0.a >= 0.5" :
                                      "(uint(r0.a * 255.0) & 1u) == 1u",
                                  caster, mstring_get_str(cd), caster,
                                  mstring_get_str(ab));
    }

    MString *muxsum_mapping = get_output(muxsum, output.mapping);
    if (mstring_get_length(muxsum_dest)) {
        mstring_append_fmt(ps->code, "mux_sum.%s = clamp(%s(%s), -1.0, 1.0);\n",
                           write_mask, caster, mstring_get_str(muxsum_mapping));
        assign_muxsum = true;
    }

    if (assign_ab) {
        mstring_append_fmt(ret, "%s.%s = ab.%s;\n",
                           mstring_get_str(ab_dest), write_mask, write_mask);

        if (!is_alpha && output.flags & PS_COMBINEROUTPUT_AB_BLUE_TO_ALPHA) {
            mstring_append_fmt(ret, "%s.a = ab.b;\n",
                               mstring_get_str(ab_dest));
        }
    }
    if (assign_cd) {
        mstring_append_fmt(ret, "%s.%s = cd.%s;\n",
                           mstring_get_str(cd_dest), write_mask, write_mask);

        if (!is_alpha && output.flags & PS_COMBINEROUTPUT_CD_BLUE_TO_ALPHA) {
            mstring_append_fmt(ret, "%s.a = cd.b;\n",
                               mstring_get_str(cd_dest));
        }
    }
    if (assign_muxsum) {
        mstring_append_fmt(ret, "%s.%s = mux_sum.%s;\n",
                           mstring_get_str(muxsum_dest), write_mask, write_mask);
    }

    mstring_unref(a);
    mstring_unref(b);
    mstring_unref(c);
    mstring_unref(d);
    mstring_unref(ab);
    mstring_unref(cd);
    mstring_unref(ab_mapping);
    mstring_unref(cd_mapping);
    mstring_unref(ab_dest);
    mstring_unref(cd_dest);
    mstring_unref(muxsum_dest);
    mstring_unref(muxsum);
    mstring_unref(muxsum_mapping);

    return ret;
}

static void add_final_stage_code(struct PixelShader *ps, struct FCInputInfo final)
{
    ps->varE = get_input_var(ps, final.e, false);
    ps->varF = get_input_var(ps, final.f, false);

    MString *a = get_input_var(ps, final.a, false);
    MString *b = get_input_var(ps, final.b, false);
    MString *c = get_input_var(ps, final.c, false);
    MString *d = get_input_var(ps, final.d, false);
    MString *g = get_input_var(ps, final.g, true);

    mstring_append_fmt(ps->code, "fragColor.rgb = %s + mix(vec3(%s), vec3(%s), vec3(%s));\n",
                       mstring_get_str(d), mstring_get_str(c),
                       mstring_get_str(b), mstring_get_str(a));
    mstring_append_fmt(ps->code, "fragColor.a = %s;\n", mstring_get_str(g));

    mstring_unref(a);
    mstring_unref(b);
    mstring_unref(c);
    mstring_unref(d);
    mstring_unref(g);

    mstring_unref(ps->varE);
    mstring_unref(ps->varF);
    ps->varE = ps->varF = NULL;
}

static const char *get_sampler_type(struct PixelShader *ps, enum PS_TEXTUREMODES mode, int i)
{
    const char *sampler2D = "sampler2D";
    const char *sampler3D = "sampler3D";
    const char *samplerCube = "samplerCube";
    const struct PshState *state = ps->state;
    int dim = state->dim_tex[i];

    // FIXME: Cleanup
    switch (mode) {
    default:
    case PS_TEXTUREMODES_NONE:
        return NULL;

    case PS_TEXTUREMODES_PROJECT2D:
        if (dim == 2) {
            if (state->tex_x8y24[i] && ps->opts.vulkan &&
                !(state->zeta_direct & (1 << i))) {
                return "usampler2D";
            }
            if (state->tex_cubemap[i]) {
                return samplerCube;
            }
            return sampler2D;
        }
        if (dim == 3) return sampler3D;
        fprintf(stderr, "Unhandled texture dimensions in get_sampler_type: mode=%d stage=%d dim=%d\n", mode, i, dim);
        assert(!"Unhandled texture dimensions");
        return NULL;

    case PS_TEXTUREMODES_BUMPENVMAP:
    case PS_TEXTUREMODES_BUMPENVMAP_LUM:
    case PS_TEXTUREMODES_DOT_ST:
        if (state->shadow_map[i]) {
            fprintf(stderr, "Shadow map support not implemented for mode %d\n", mode);
            assert(!"Shadow map support not implemented for this mode");
        }
        if (dim == 2) return sampler2D;
        if (dim == 3 && mode != PS_TEXTUREMODES_DOT_ST) return sampler3D;
        fprintf(stderr, "Unhandled texture dimensions in get_sampler_type: mode=%d stage=%d dim=%d\n", mode, i, dim);
        assert(!"Unhandled texture dimensions");
        return NULL;

    case PS_TEXTUREMODES_PROJECT3D:
    case PS_TEXTUREMODES_DOT_STR_3D:
        if (state->tex_x8y24[i] && ps->opts.vulkan &&
            !(state->zeta_direct & (1 << i))) {
            return "usampler2D";
        }
        if (state->shadow_map[i]) {
            return sampler2D;
        }
        return dim == 2 ? sampler2D : sampler3D;

    case PS_TEXTUREMODES_CUBEMAP:
    case PS_TEXTUREMODES_DOT_RFLCT_DIFF:
    case PS_TEXTUREMODES_DOT_RFLCT_SPEC:
    case PS_TEXTUREMODES_DOT_STR_CUBE:
        if (state->shadow_map[i]) {
            fprintf(stderr, "Shadow map support not implemented for mode %d\n", mode);
            assert(!"Shadow map support not implemented for this mode");
        }
        assert(dim == 2);
        if (state->tex_cubemap[i]) {
            return samplerCube;
        }
        return sampler2D;

    case PS_TEXTUREMODES_DPNDNT_AR:
    case PS_TEXTUREMODES_DPNDNT_GB:
        if (state->shadow_map[i]) {
            fprintf(stderr, "Shadow map support not implemented for mode %d\n", mode);
            assert(!"Shadow map support not implemented for this mode");
        }
        assert(dim == 2);
        return sampler2D;
    }
}

static const char *shadow_comparison_map[] = {
    [SHADOW_DEPTH_FUNC_LESS] = "<",
    [SHADOW_DEPTH_FUNC_EQUAL] = "==",
    [SHADOW_DEPTH_FUNC_LEQUAL] = "<=",
    [SHADOW_DEPTH_FUNC_GREATER] = ">",
    [SHADOW_DEPTH_FUNC_NOTEQUAL] = "!=",
    [SHADOW_DEPTH_FUNC_GEQUAL] = ">=",
};

static void psh_append_shadowmap(const struct PixelShader *ps, int i, bool compare_z, MString *vars)
{
    if (ps->state->shadow_depth_func == SHADOW_DEPTH_FUNC_NEVER) {
        mstring_append_fmt(vars, "vec4 t%d = vec4(0.0);\n", i);
        return;
    }

    if (ps->state->shadow_depth_func == SHADOW_DEPTH_FUNC_ALWAYS) {
        mstring_append_fmt(vars, "vec4 t%d = vec4(1.0);\n", i);
        return;
    }

    g_autofree gchar *normalize_tex_coords = g_strdup_printf("norm%d", i);
    const char *tex_remap = ps->state->rect_tex[i] ? normalize_tex_coords : "";

    const char *comparison = shadow_comparison_map[ps->state->shadow_depth_func];

    /* the X8_Y24 copy holds the depth in its top 24 bits; a depth buffer
     * sampled in place (zeta_direct) gives it normalized, as the copy's
     * >> 8 / 0xFFFFFF does, its view's swizzle the same (R, 1, 0, 0) */
    bool extract_msb_24b = ps->state->tex_x8y24[i] && ps->opts.vulkan &&
                           !(ps->state->zeta_direct & (1 << i));

    mstring_append_fmt(
        vars, "%svec4 t%d_depth%s = textureProj(texSamp%d, %s(pT%d.xyw));\n",
        extract_msb_24b ? "u" : "", i, extract_msb_24b ? "_raw" : "", i,
        tex_remap, i);

    if (extract_msb_24b) {
        mstring_append_fmt(vars,
                           "vec4 t%d_depth = vec4(float(t%d_depth_raw.x >> 8) "
                           "/ 0xFFFFFF, 1.0, 0.0, 0.0);\n",
                           i, i);
    } else if (ps->state->tex_x8y24[i] && ps->opts.vulkan) {
        /* in place: 24 bits (y) as the copy says, also for a border texel,
         * which the view's swizzle may leave as the border colour is */
        mstring_append_fmt(vars,
                           "t%d_depth = vec4(t%d_depth.x, 1.0, 0.0, 0.0);\n",
                           i, i);
    }

    // Depth.y != 0 indicates 24 bit; depth.z != 0 indicates float.
    if (compare_z) {
        mstring_append_fmt(
            vars,
            "float t%d_max_depth;\n"
            "if (t%d_depth.y > 0) {\n"
            "  t%d_max_depth = 0xFFFFFF;\n"
            "} else {\n"
            "  t%d_max_depth = t%d_depth.z > 0 ? 511.9375 : 0xFFFF;\n"
            "}\n"
            "t%d_depth.x *= t%d_max_depth;\n"
            "pT%d.z = clamp(pT%d.z / pT%d.w, 0, t%d_max_depth);\n"
            "vec4 t%d = vec4(t%d_depth.x %s pT%d.z ? 1.0 : 0.0);\n",
            i, i, i, i, i,
            i, i, i, i, i, i,
            i, i, comparison, i);
    } else {
        mstring_append_fmt(
            vars,
            "vec4 t%d = vec4(t%d_depth.x %s 0.0 ? 1.0 : 0.0);\n",
            i, i, comparison);
    }
}

static void psh_append_depth_range_test(const struct PixelShader *ps,
                                        MString *out)
{
    if (ps->state->depth_clipping) {
        mstring_append(out, "if (zvalue < clipRange.z || clipRange.w < zvalue) {\n"
                            "  discard;\n"
                            "}\n");
    } else {
        mstring_append(out, "zvalue = clamp(zvalue, clipRange.z, clipRange.w);\n");
    }
}

// Adjust the s, t coordinates in the given VAR to account for the 4 texel
// border supported by the hardware.
static void apply_border_adjustment(const struct PixelShader *ps, MString *vars, int tex_index, const char *var_template)
{
    int i = tex_index;
    if (!ps->state->border_adjust[i]) {
        return;
    }

    char var_name[32] = {0};
    snprintf(var_name, sizeof(var_name), var_template, i);

    mstring_append_fmt(
        vars,
        "%s.xyz = (%s.xyz * borderLogicalSize[%d] + vec3(4, 4, 4)) *"
        " borderInvRealSize[%d];\n",
        var_name, var_name, i, i);
}

static void apply_convolution_filter(const struct PixelShader *ps, MString *vars, int tex)
{
    assert(ps->state->dim_tex[tex] == 2);
    // FIXME: Quincunx

    g_autofree gchar *normalize_tex_coords = g_strdup_printf("norm%d", tex);
    const char *tex_remap = ps->state->rect_tex[tex] ? normalize_tex_coords : "";

    mstring_append_fmt(vars,
        "vec4 t%d = vec4(0.0);\n"
        "for (int i = 0; i < 9; i++) {\n"
        "    vec3 texCoordDelta = vec3(convolution3x3[i], 0);\n"
        "    texCoordDelta.xy /= textureSize(texSamp%d, 0);\n"
        "    t%d += textureProj(texSamp%d, %s(pT%d.xyw) + texCoordDelta) * gaussian3x3[i];\n"
        "}\n", tex, tex, tex, tex, tex_remap, tex);
}

static void define_colorkey_comparator(MString *preflight)
{
    // clang-format off
    mstring_append(
        preflight,
        "bool check_color_key(vec4 texel, uint color_key, uint color_key_mask) {\n"
        "    uvec4 c = uvec4(texel * 255.0 + 0.5);\n"
        "    uint color = (c.a << 24) | (c.r << 16) | (c.g << 8) | c.b;\n"
        "    return (color & color_key_mask) == (color_key & color_key_mask);\n"
        "}\n");
    // clang-format on
}

/* Register-driven combiner: the stage programs stay in PGRAPH register form
 * (combCtl/combRgbIn/...) and one generated shader interprets them, exactly as
 * the hardware does. Emitted only for states flagged combiner_dynamic. */
static void emit_dynamic_combiner(struct PixelShader *ps, MString *preflight)
{
    mstring_append(preflight,
        "vec4 cregs[16];\n"
        "vec4 comb_fetch(uint reg, int stage) {\n"
        "    if (reg == 1u) {\n"
        "        return consts[((stage == 8 || (combCtl & 0x1000u) != 0u)"
                             " ? stage : 0) * 2];\n"
        "    }\n"
        "    if (reg == 2u) {\n"
        "        return consts[((stage == 8 || (combCtl & 0x10000u) != 0u)"
                             " ? stage : 0) * 2 + 1];\n"
        "    }\n"
        "    return cregs[reg];\n"
        "}\n"
        /* Mapping switches compile poorly (select-chain blowup at link);
         * scale/bias tables express the same eight functions. */
        "const float cmap_s[8] = float[8](1.0, -1.0, 2.0, -2.0, 1.0, -1.0,"
                                        " 1.0, -1.0);\n"
        "const float cmap_b[8] = float[8](0.0, 1.0, -1.0, 1.0, -0.5, 0.5,"
                                        " 0.0, 0.0);\n"
        "const float omap_s[8] = float[8](1.0, 1.0, 2.0, 2.0, 4.0, 1.0,"
                                        " 0.5, 1.0);\n"
        "const float omap_b[8] = float[8](0.0, -0.5, 0.0, -0.5, 0.0, 0.0,"
                                        " 0.0, 0.0);\n"
        "vec3 comb_in_rgb(uint b, int stage) {\n"
        "    vec4 v = comb_fetch(b & 0xFu, stage);\n"
        "    vec3 x = ((b & 0x10u) != 0u) ? v.aaa : v.rgb;\n"
        "    uint m = (b >> 5) & 7u;\n"
        "    vec3 base = (m == 1u) ? clamp(x, 0.0, 1.0)"
                     " : ((m >= 6u) ? x : max(x, 0.0));\n"
        "    return base * cmap_s[m] + cmap_b[m];\n"
        "}\n"
        "float comb_in_a(uint b, int stage) {\n"
        "    vec4 v = comb_fetch(b & 0xFu, stage);\n"
        "    float x = ((b & 0x10u) != 0u) ? v.a : v.b;\n"
        "    uint m = (b >> 5) & 7u;\n"
        "    float base = (m == 1u) ? clamp(x, 0.0, 1.0)"
                     " : ((m >= 6u) ? x : max(x, 0.0));\n"
        "    return base * cmap_s[m] + cmap_b[m];\n"
        "}\n"
        "vec3 comb_map3(vec3 x, uint m) {\n"
        "    return (x + omap_b[m]) * omap_s[m];\n"
        "}\n"
        "float comb_map1(float x, uint m) {\n"
        "    return (x + omap_b[m]) * omap_s[m];\n"
        "}\n"
        "void comb_write3(uint reg, vec3 x) {\n"
        "    if (reg != 0u) { cregs[reg].rgb = x; }\n"
        "}\n"
        "void comb_write1(uint reg, float x) {\n"
        "    if (reg != 0u) { cregs[reg].a = x; }\n"
        "}\n"
        "void comb_stage(int s) {\n"
        "    uint rin = combRgbIn[s];\n"
        "    uint rout = combRgbOut[s];\n"
        "    uint ain = combAlphaIn[s];\n"
        "    uint aout = combAlphaOut[s];\n"
        "    uint rf = rout >> 12;\n"
        "    uint af = aout >> 12;\n"
        "    vec3 ra = comb_in_rgb((rin >> 24) & 0xFFu, s);\n"
        "    vec3 rb = comb_in_rgb((rin >> 16) & 0xFFu, s);\n"
        "    vec3 rc = comb_in_rgb((rin >> 8) & 0xFFu, s);\n"
        "    vec3 rd = comb_in_rgb(rin & 0xFFu, s);\n"
        "    float a_a = comb_in_a((ain >> 24) & 0xFFu, s);\n"
        "    float a_b = comb_in_a((ain >> 16) & 0xFFu, s);\n"
        "    float a_c = comb_in_a((ain >> 8) & 0xFFu, s);\n"
        "    float a_d = comb_in_a(ain & 0xFFu, s);\n"
        "    vec3 rab = ((rf & 2u) != 0u) ? vec3(dot(ra, rb)) : (ra * rb);\n"
        "    vec3 rcd = ((rf & 1u) != 0u) ? vec3(dot(rc, rd)) : (rc * rd);\n"
        "    float aab = a_a * a_b;\n"
        "    float acd = a_c * a_d;\n"
        "    bool mux = ((combCtl & 0x100u) != 0u)"
                     " ? (cregs[12].a >= 0.5)"
                     " : ((uint(cregs[12].a * 255.0) & 1u) == 1u);\n"
        "    vec3 rmux = ((rf & 4u) != 0u) ? (mux ? rcd : rab) : (rab + rcd);\n"
        "    float amux = ((af & 4u) != 0u) ? (mux ? acd : aab) : (aab + acd);\n"
        "    uint rmap = (rf >> 3) & 7u;\n"
        "    uint amap = (af >> 3) & 7u;\n"
        "    rab = clamp(comb_map3(rab, rmap), -1.0, 1.0);\n"
        "    rcd = clamp(comb_map3(rcd, rmap), -1.0, 1.0);\n"
        "    rmux = clamp(comb_map3(rmux, rmap), -1.0, 1.0);\n"
        "    aab = clamp(comb_map1(aab, amap), -1.0, 1.0);\n"
        "    acd = clamp(comb_map1(acd, amap), -1.0, 1.0);\n"
        "    amux = clamp(comb_map1(amux, amap), -1.0, 1.0);\n"
        "    comb_write3((rout >> 4) & 0xFu, rab);\n"
        "    if ((rf & 0x80u) != 0u) { comb_write1((rout >> 4) & 0xFu, rab.b); }\n"
        "    comb_write3(rout & 0xFu, rcd);\n"
        "    if ((rf & 0x40u) != 0u) { comb_write1(rout & 0xFu, rcd.b); }\n"
        "    comb_write3((rout >> 8) & 0xFu, rmux);\n"
        "    comb_write1((aout >> 4) & 0xFu, aab);\n"
        "    comb_write1(aout & 0xFu, acd);\n"
        "    comb_write1((aout >> 8) & 0xFu, amux);\n"
        "}\n"
        "void comb_final() {\n"
        "    if ((combFinal0 | combFinal1) == 0u) {\n"
        /* All-zero registers output zero: fragColor is never left unset. */
        "        fragColor = vec4(0.0);\n"
        "        return;\n"
        "    }\n"
        "    uint flags = combFinal1 & 0xFFu;\n"
        "    vec3 s1 = ((flags & 0x40u) != 0u) ? (1.0 - cregs[5]).rgb"
                                              " : cregs[5].rgb;\n"
        "    vec3 s2 = ((flags & 0x20u) != 0u) ? (1.0 - cregs[12]).rgb"
                                              " : cregs[12].rgb;\n"
        "    vec3 sum = s1 + s2;\n"
        "    if ((flags & 0x80u) != 0u) { sum = clamp(sum, 0.0, 1.0); }\n"
        "    cregs[14] = vec4(sum, 0.0);\n"
        "    vec3 fe = comb_in_rgb((combFinal1 >> 24) & 0xFFu, 8);\n"
        "    vec3 ff = comb_in_rgb((combFinal1 >> 16) & 0xFFu, 8);\n"
        "    cregs[15] = vec4(fe * ff, 0.0);\n"
        "    vec3 fa = comb_in_rgb((combFinal0 >> 24) & 0xFFu, 8);\n"
        "    vec3 fb = comb_in_rgb((combFinal0 >> 16) & 0xFFu, 8);\n"
        "    vec3 fc = comb_in_rgb((combFinal0 >> 8) & 0xFFu, 8);\n"
        "    vec3 fd = comb_in_rgb(combFinal0 & 0xFFu, 8);\n"
        "    fragColor.rgb = fd + mix(fc, fb, fa);\n"
        "    fragColor.a = comb_in_a((combFinal1 >> 8) & 0xFFu, 8);\n"
        "}\n");

    mstring_append(ps->code, "// Dynamic combiner\n");
    for (int i = 0; i < 16; i++) {
        const char *init;
        switch (i) {
        case 3: init = "pFog"; break;
        case 4: init = "v0"; break;
        case 5: init = "v1"; break;
        case 8: init = "t0"; break;
        case 9: init = "t1"; break;
        case 10: init = "t2"; break;
        case 11: init = "t3"; break;
        case 12: init = ps->tex_modes[0] != PS_TEXTUREMODES_NONE ?
                        "vec4(0.0, 0.0, 0.0, t0.a)" : "vec4(0.0, 0.0, 0.0, 1.0)";
            break;
        default: init = "vec4(0.0)"; break;
        }
        mstring_append_fmt(ps->code, "cregs[%d] = %s;\n", i, init);
    }
    mstring_append(ps->code,
        "for (int s = 0; s < int(combCtl & 0xFFu); s++) { comb_stage(s); }\n"
        "comb_final();\n");
}

/* Decode before filtering within a mip and between mips. The sampler query
 * supplies bias, mip selection and upper clamping. texelFetch needs explicit
 * wrap addressing. No implicit derivatives are used after the query. */
static void psh_append_signed_g8b8_mips(const struct PixelShader *ps, MString *vars,
                                        int source, unsigned signs)
{
    bool linear = signs & 16;
    bool trilinear = signs & 64;
    mstring_append_fmt(vars,
        "vec2 gbCoord%d = pT%d.xy / %spT%d.w%s;\n",
        source, source, ps->opts.vulkan ? "max(" : "(", source,
        ps->opts.vulkan ? ", 1e-15)" : ")");
    if (signs & 32) {
        /* Some drivers' LOD queries ignore a zero maximum even when their
         * sampling honors it. Also avoid querying an overridden footprint. */
        mstring_append_fmt(vars, "float gbLod%d = 0.0;\n", source);
    } else {
        mstring_append_fmt(vars,
            "float gbLod%d = max(textureQueryLod(texSamp%d, gbCoord%d).x, 0.0);\n",
            source, source, source);
    }
    for (int mip = 0; mip < (trilinear ? 2 : 1); mip++) {
        mstring_append_fmt(vars,
            "int gbLevel%d_%d = int(%s(gbLod%d));\n"
            "vec2 gbSize%d_%d = vec2(textureSize(texSamp%d, gbLevel%d_%d));\n"
            "vec2 gbPos%d_%d = gbCoord%d * gbSize%d_%d%s;\n"
            "vec2 gbBase%d_%d = floor(gbPos%d_%d);\n",
            source, mip, mip ? "ceil" : "floor", source,
            source, mip, source, source, mip,
            source, mip, source, source, mip, linear ? " - 0.5" : "",
            source, mip, source, mip);
        for (int tap = 0; tap < (linear ? 4 : 1); tap++) {
            mstring_append_fmt(vars,
                "vec2 gbTap%d_%d_%d = texelFetch(texSamp%d, "
                "ivec2(mod(gbBase%d_%d + vec2(%d.0, %d.0), gbSize%d_%d)), "
                "gbLevel%d_%d).bg;\n"
                "gbTap%d_%d_%d = vec2(sign3(gbTap%d_%d_%d.x), "
                "sign3(gbTap%d_%d_%d.y));\n",
                source, mip, tap, source, source, mip, tap & 1, tap >> 1,
                source, mip, source, mip,
                source, mip, tap, source, mip, tap, source, mip, tap);
        }
        if (linear) {
            mstring_append_fmt(vars,
                "vec2 gbWeight%d_%d = fract(gbPos%d_%d);\n"
                "vec2 gbMip%d_%d = mix(mix(gbTap%d_%d_0, gbTap%d_%d_1, gbWeight%d_%d.x), "
                "mix(gbTap%d_%d_2, gbTap%d_%d_3, gbWeight%d_%d.x), gbWeight%d_%d.y);\n",
                source, mip, source, mip, source, mip,
                source, mip, source, mip, source, mip,
                source, mip, source, mip, source, mip, source, mip);
        }
    }
    const char *value = linear ? "gbMip" : "gbTap";
    const char *suffix = linear ? "" : "_0";
    if (trilinear) {
        mstring_append_fmt(vars,
            "vec2 signedGB%d = mix(%s%d_0%s, %s%d_1%s, fract(gbLod%d));\n",
            source, value, source, suffix, value, source, suffix, source);
    } else {
        mstring_append_fmt(vars, "vec2 signedGB%d = %s%d_0%s;\n",
                           source, value, source, suffix);
    }
}

/* A G8B8 texel's first byte feeds R/B, its second feeds G/A. Gather
 * preserves the sampler's address modes while decoding each tap before the
 * interpolation. Keep this result separate until dependent texture stages
 * finish: their byte mappings differ from the signed combiner input. */
static void psh_append_signed_g8b8(const struct PixelShader *ps, MString *vars,
                                   int source)
{
    unsigned signs = ps->state->g8b8_signed[source];
    if (!signs) {
        return;
    }
    if ((signs & 128) && (signs & (16 | 64))) {
        psh_append_signed_g8b8_mips(ps, vars, source, signs);
        return;
    }
    mstring_append_fmt(vars, "vec2 signedGB%d = vec2(sign3(t%d.b), sign3(t%d.g));\n",
                       source, source, source);
    if (!(signs & (16 | 64))) {
        return;
    }
    if (ps->state->rect_tex[source]) {
        mstring_append_fmt(vars,
            "vec2 gbCoord%d = norm%d(pT%d.xy / %spT%d.w%s);\n",
            source, source, source, ps->opts.vulkan ? "max(" : "(", source,
            ps->opts.vulkan ? ", 1e-15)" : ")");
    } else {
        mstring_append_fmt(vars,
            "vec2 gbCoord%d = pT%d.xy / %spT%d.w%s;\n",
            source, source, ps->opts.vulkan ? "max(" : "(", source,
            ps->opts.vulkan ? ", 1e-15)" : ")");
    }
    mstring_append_fmt(vars,
        "vec2 gbFrac%d = fract(gbCoord%d * vec2(textureSize(texSamp%d, 0)) - 0.5);\n",
        source, source, source);
    if (signs & 64) {
        mstring_append_fmt(vars,
            "bool gbLinear%d = textureQueryLod(texSamp%d, gbCoord%d).y %s 0.0;\n",
            source, source, source, signs & 16 ? ">" : "<=");
    }
    for (int axis = 0; axis < 2; axis++) {
        if (!(signs & (axis == 0 ? 5 : 10))) {
            continue;
        }
        mstring_append_fmt(vars,
            "vec4 gbTaps%d_%d = textureGather(texSamp%d, gbCoord%d, %d);\n",
            source, axis, source, source, axis == 0 ? 2 : 1);
        mstring_append_fmt(vars,
            "gbTaps%d_%d = vec4(sign3(gbTaps%d_%d.x), sign3(gbTaps%d_%d.y), "
            "sign3(gbTaps%d_%d.z), sign3(gbTaps%d_%d.w));\n",
            source, axis, source, axis, source, axis, source, axis, source, axis);
        /* Gather order: lower-left, lower-right, upper-right, upper-left. */
        g_autofree gchar *destination = signs & 64 ?
            g_strdup_printf("float gbFiltered%d_%d", source, axis) :
            g_strdup_printf("signedGB%d.%c", source, "xy"[axis]);
        mstring_append_fmt(vars,
            "%s = mix(mix(gbTaps%d_%d.w, gbTaps%d_%d.z, gbFrac%d.x), "
            "mix(gbTaps%d_%d.x, gbTaps%d_%d.y, gbFrac%d.x), gbFrac%d.y);\n",
            destination,
            source, axis, source, axis, source,
            source, axis, source, axis, source, source);
        if (signs & 64) {
            mstring_append_fmt(vars,
                "signedGB%d.%c = gbLinear%d ? gbFiltered%d_%d : signedGB%d.%c;\n",
                source, "xy"[axis], source, source, axis, source, "xy"[axis]);
        }
    }
}

/* Signed channels of the other colour formats (signed_rgba): R/G/B/A as
 * they are, B/G/R/A signs in bits 0..3 as for G8B8 */
static const unsigned signed_rgba_bit[4] = { 4, 2, 1, 8 };

static void psh_append_sign3_vec4(MString *vars, const char *name)
{
    mstring_append_fmt(vars,
        "%s = vec4(sign3(%s.x), sign3(%s.y), sign3(%s.z), sign3(%s.w));\n",
        name, name, name, name, name);
}

/* As psh_append_signed_g8b8_mips, on all four channels, and with clamp to
 * the edge as well as wrap */
static void psh_append_signed_rgba_mips(const struct PixelShader *ps,
                                        MString *vars, int source,
                                        unsigned signs)
{
    bool linear = signs & 16;
    bool trilinear = signs & 64;
    bool clamp_u = ps->state->signed_clamp & (1 << source);
    bool clamp_v = ps->state->signed_clamp & (16 << source);
    mstring_append_fmt(vars,
        "vec2 sgCoord%d = pT%d.xy / %spT%d.w%s;\n",
        source, source, ps->opts.vulkan ? "max(" : "(", source,
        ps->opts.vulkan ? ", 1e-15)" : ")");
    if (signs & 32) {
        mstring_append_fmt(vars, "float sgLod%d = 0.0;\n", source);
    } else {
        mstring_append_fmt(vars,
            "float sgLod%d = max(textureQueryLod(texSamp%d, sgCoord%d).x, 0.0);\n",
            source, source, source);
    }
    for (int mip = 0; mip < (trilinear ? 2 : 1); mip++) {
        mstring_append_fmt(vars,
            "int sgLevel%d_%d = int(%s(sgLod%d));\n"
            "vec2 sgSize%d_%d = vec2(textureSize(texSamp%d, sgLevel%d_%d));\n"
            "vec2 sgPos%d_%d = sgCoord%d * sgSize%d_%d%s;\n"
            "vec2 sgBase%d_%d = floor(sgPos%d_%d);\n",
            source, mip, mip ? "ceil" : "floor", source,
            source, mip, source, source, mip,
            source, mip, source, source, mip, linear ? " - 0.5" : "",
            source, mip, source, mip);
        for (int tap = 0; tap < (linear ? 4 : 1); tap++) {
            g_autofree gchar *u = g_strdup_printf(
                clamp_u ? "clamp(sgBase%d_%d.x + %d.0, 0.0, sgSize%d_%d.x - 1.0)"
                        : "mod(sgBase%d_%d.x + %d.0, sgSize%d_%d.x)",
                source, mip, tap & 1, source, mip);
            g_autofree gchar *v = g_strdup_printf(
                clamp_v ? "clamp(sgBase%d_%d.y + %d.0, 0.0, sgSize%d_%d.y - 1.0)"
                        : "mod(sgBase%d_%d.y + %d.0, sgSize%d_%d.y)",
                source, mip, tap >> 1, source, mip);
            g_autofree gchar *name =
                g_strdup_printf("sgTap%d_%d_%d", source, mip, tap);
            mstring_append_fmt(vars,
                "vec4 %s = texelFetch(texSamp%d, ivec2(%s, %s), sgLevel%d_%d);\n",
                name, source, u, v, source, mip);
            psh_append_sign3_vec4(vars, name);
        }
        if (linear) {
            mstring_append_fmt(vars,
                "vec2 sgWeight%d_%d = fract(sgPos%d_%d);\n"
                "vec4 sgMip%d_%d = mix(mix(sgTap%d_%d_0, sgTap%d_%d_1, sgWeight%d_%d.x), "
                "mix(sgTap%d_%d_2, sgTap%d_%d_3, sgWeight%d_%d.x), sgWeight%d_%d.y);\n",
                source, mip, source, mip, source, mip,
                source, mip, source, mip, source, mip,
                source, mip, source, mip, source, mip, source, mip);
        }
    }
    const char *value = linear ? "sgMip" : "sgTap";
    const char *suffix = linear ? "" : "_0";
    if (trilinear) {
        mstring_append_fmt(vars,
            "vec4 signedT%d = mix(%s%d_0%s, %s%d_1%s, fract(sgLod%d));\n",
            source, value, source, suffix, value, source, suffix, source);
    } else {
        mstring_append_fmt(vars, "vec4 signedT%d = %s%d_0%s;\n",
                           source, value, source, suffix);
    }
}

/* As psh_append_signed_g8b8, on the channels as they are */
static void psh_append_signed_rgba(const struct PixelShader *ps,
                                   MString *vars, int source)
{
    unsigned signs = ps->state->g8b8_signed[source];
    if (!signs) {
        return;
    }
    if ((signs & 128) && (signs & (16 | 64))) {
        psh_append_signed_rgba_mips(ps, vars, source, signs);
        return;
    }
    g_autofree gchar *point = g_strdup_printf("signedT%d", source);
    mstring_append_fmt(vars, "vec4 %s = t%d;\n", point, source);
    psh_append_sign3_vec4(vars, point);
    if (!(signs & (16 | 64))) {
        return;
    }
    if (ps->state->rect_tex[source]) {
        mstring_append_fmt(vars,
            "vec2 sgCoord%d = norm%d(pT%d.xy / %spT%d.w%s);\n",
            source, source, source, ps->opts.vulkan ? "max(" : "(", source,
            ps->opts.vulkan ? ", 1e-15)" : ")");
    } else {
        mstring_append_fmt(vars,
            "vec2 sgCoord%d = pT%d.xy / %spT%d.w%s;\n",
            source, source, ps->opts.vulkan ? "max(" : "(", source,
            ps->opts.vulkan ? ", 1e-15)" : ")");
    }
    mstring_append_fmt(vars,
        "vec2 sgFrac%d = fract(sgCoord%d * vec2(textureSize(texSamp%d, 0)) - 0.5);\n",
        source, source, source);
    if (signs & 64) {
        mstring_append_fmt(vars,
            "bool sgLinear%d = textureQueryLod(texSamp%d, sgCoord%d).y %s 0.0;\n",
            source, source, source, signs & 16 ? ">" : "<=");
    }
    for (int c = 0; c < 4; c++) {
        if (!(signs & signed_rgba_bit[c])) {
            continue;
        }
        g_autofree gchar *taps = g_strdup_printf("sgTaps%d_%d", source, c);
        mstring_append_fmt(vars,
            "vec4 %s = textureGather(texSamp%d, sgCoord%d, %d);\n",
            taps, source, source, c);
        psh_append_sign3_vec4(vars, taps);
        /* Gather order: lower-left, lower-right, upper-right, upper-left. */
        g_autofree gchar *destination = signs & 64 ?
            g_strdup_printf("float sgFiltered%d_%d", source, c) :
            g_strdup_printf("signedT%d.%c", source, "xyzw"[c]);
        mstring_append_fmt(vars,
            "%s = mix(mix(%s.w, %s.z, sgFrac%d.x), "
            "mix(%s.x, %s.y, sgFrac%d.x), sgFrac%d.y);\n",
            destination, taps, taps, source, taps, taps, source, source);
        if (signs & 64) {
            mstring_append_fmt(vars,
                "signedT%d.%c = sgLinear%d ? sgFiltered%d_%d : signedT%d.%c;\n",
                source, "xyzw"[c], source, source, c, source, "xyzw"[c]);
        }
    }
}

static void psh_append_signed_bump(const struct PixelShader *ps, MString *vars,
                                   int stage, const char *target)
{
    int source = ps->input_tex[stage];
    unsigned signs = ps->state->g8b8_signed[source];
    /* The other formats: du (B) and dv (G) as decoded before filtering
     * (signedT), not the filtered value's sign (NNshi: Gunvalkyrie,
     * Crimson Skies) */
    if (ps->state->signed_rgba & (1 << source)) {
        if (signs & 1) {
            mstring_append_fmt(vars, "%s%d.x = signedT%d.z;\n", target, stage,
                               source);
        }
        if (signs & 2) {
            mstring_append_fmt(vars, "%s%d.y = signedT%d.y;\n", target, stage,
                               source);
        }
        return;
    }
    for (int axis = 0; axis < 2; axis++) {
        if (signs & (1u << axis)) {
            mstring_append_fmt(vars, "%s%d.%c = signedGB%d.%c;\n",
                               target, stage, "xy"[axis], source, "xy"[axis]);
        }
    }
}

static MString* psh_convert(struct PixelShader *ps)
{
    MString *preflight = mstring_new();
    /* Separable programs match stages by location: by name, an input the
     * vertex stage never writes lets the driver pack the rest differently
     * on each side (seen on AMD Windows GL). */
    pgraph_glsl_get_vtx_header(preflight, ps->opts.vulkan || ps->opts.locations,
                             ps->state->smooth_shading, true, false, false);

    if (ps->opts.vulkan) {
        mstring_append_fmt(
            preflight,
            "layout(location = 0) out vec4 fragColor;\n"
            "layout(binding = %d, std140) uniform PshUniforms {\n",
            ps->opts.ubo_binding);
    } else {
        mstring_append_fmt(preflight,
                           "layout(location = 0) out vec4 fragColor;\n");
    }

    const char *u = ps->opts.vulkan ? "" : "uniform ";
    for (int i = 0; i < ARRAY_SIZE(PshUniformInfo); i++) {
        const UniformInfo *info = &PshUniformInfo[i];
        const char *type_str = uniform_element_type_to_str[info->type];
        if (info->count == 1) {
            mstring_append_fmt(preflight, "%s%s %s;\n", u, type_str,
                               info->name);
        } else {
            mstring_append_fmt(preflight, "%s%s %s[%zd];\n", u, type_str,
                               info->name, info->count);
        }
    }

    for (int i = 0; i < 9; i++) {
        for (int j = 0; j < 2; j++) {
            mstring_append_fmt(preflight, "#define c%d_%d consts[%d]\n", j, i, i*2+j);
        }
    }

    if (ps->opts.vulkan) {
        mstring_append(preflight, "};\n");
    }

    const char *dotmap_funcs[] = {
        "dotmap_zero_to_one",
        "dotmap_minus1_to_1_d3d",
        "dotmap_minus1_to_1_gl",
        "dotmap_minus1_to_1",
        "dotmap_hilo_1",
        "dotmap_hilo_hemisphere_d3d",
        "dotmap_hilo_hemisphere_gl",
        "dotmap_hilo_hemisphere",
    };

    mstring_append_fmt(preflight,
        "float sign1(float x) {\n"
        "    x *= 255.0;\n"
        "    return (x-128.0)/127.0;\n"
        "}\n"
        "float sign2(float x) {\n"
        "    x *= 255.0;\n"
        "    if (x >= 128.0) return (x-255.5)/127.5;\n"
        "               else return (x+0.5)/127.5;\n"
        "}\n"
        "float sign3(float x) {\n"
        "    x *= 255.0;\n"
        "    if (x >= 128.0) return (x-256.0)/127.0;\n"
        "               else return (x)/127.0;\n"
        "}\n"
        "float sign3_to_0_to_1(float x) {\n"
        "    if (x >= 0) return x/2;\n"
        "           else return 1+x/2;\n"
        "}\n"
        "vec3 dotmap_zero_to_one(vec4 col) {\n"
        "    return col.rgb;\n"
        "}\n"
        "vec3 dotmap_minus1_to_1_d3d(vec4 col) {\n"
        "    return vec3(sign1(col.r),sign1(col.g),sign1(col.b));\n"
        "}\n"
        "vec3 dotmap_minus1_to_1_gl(vec4 col) {\n"
        "    return vec3(sign2(col.r),sign2(col.g),sign2(col.b));\n"
        "}\n"
        "vec3 dotmap_minus1_to_1(vec4 col) {\n"
        "    return vec3(sign3(col.r),sign3(col.g),sign3(col.b));\n"
        "}\n"
        "vec3 dotmap_hilo_1(vec4 col) {\n"
        "    uint hi_i = uint(col.a * float(0xff)) << 8\n"
        "              | uint(col.r * float(0xff));\n"
        "    uint lo_i = uint(col.g * float(0xff)) << 8\n"
        "              | uint(col.b * float(0xff));\n"
        "    float hi_f = float(hi_i) / float(0xffff);\n"
        "    float lo_f = float(lo_i) / float(0xffff);\n"
        "    return vec3(hi_f, lo_f, 1.0);\n"
        "}\n"
        "vec3 dotmap_hilo_hemisphere_d3d(vec4 col) {\n"
        "    return col.rgb;\n" // FIXME
        "}\n"
        "vec3 dotmap_hilo_hemisphere_gl(vec4 col) {\n"
        "    return col.rgb;\n" // FIXME
        "}\n"
        "vec3 dotmap_hilo_hemisphere(vec4 col) {\n"
        "    return col.rgb;\n" // FIXME
        "}\n"
        // Kahan's algorithm for computing determinant using FMA for higher
        // precision. See e.g.:
        // Muller et al, "Handbook of Floating-Point Arithmetic", 2nd ed.
        // or
        // Claude-Pierre Jeannerod, Nicolas Louvet, and Jean-Michel Muller,
        // Further analysis of Kahan's algorithm for the accurate
        // computation of 2x2 determinants,
        // Mathematics of Computation 82(284), October 2013.
        "float kahan_det(vec2 a, vec2 b) {\n"
        "    precise float cd = a.y*b.x;\n"
        "    precise float err = fma(-a.y, b.x, cd);\n"
        "    precise float res = fma(a.x, b.y, -cd) + err;\n"
        "    return res;\n"
        "}\n"
        "float area(vec2 a, vec2 b, vec2 c) {\n"
        "    return kahan_det(b - a, c - a);\n"
        "}\n"
        "const float[9] gaussian3x3 = float[9](\n"
        "    1.0/16.0, 2.0/16.0, 1.0/16.0,\n"
        "    2.0/16.0, 4.0/16.0, 2.0/16.0,\n"
        "    1.0/16.0, 2.0/16.0, 1.0/16.0);\n"
        "const vec2[9] convolution3x3 = vec2[9](\n"
        "    vec2(-1.0,-1.0),vec2(0.0,-1.0),vec2(1.0,-1.0),\n"
        "    vec2(-1.0, 0.0),vec2(0.0, 0.0),vec2(1.0, 0.0),\n"
        "    vec2(-1.0, 1.0),vec2(0.0, 1.0),vec2(1.0, 1.0));\n"
        "vec2 remapCubeTo2D(vec3 texCoord) {\n"
        "    vec2 uv;\n"
        "    vec3 absTexCoord = abs(texCoord);\n"
        "    if (absTexCoord.x > absTexCoord.y && absTexCoord.x > absTexCoord.z) {\n"
        "        if (texCoord.x > 0.0) {\n"
        "            // +X: Right\n"
        "            uv = vec2(-texCoord.z, texCoord.y);\n"
        "        } else {\n"
        "            // -X: Left\n"
        "            uv = vec2(texCoord.z, texCoord.y);\n"
        "        }\n"
        "        uv /= absTexCoord.x;\n"
        "    }\n"
        "    else if (absTexCoord.y > absTexCoord.x && absTexCoord.y > absTexCoord.z) {\n"
        "        if (texCoord.y > 0.0) {\n"
        "            // +Y: Top\n"
        "            uv = vec2(texCoord.x, -texCoord.z);\n"
        "        } else {\n"
        "            // -Y: Bottom\n"
        "            uv = vec2(texCoord.x, texCoord.z);\n"
        "        }\n"
        "        uv /= absTexCoord.y;\n"
        "    }\n"
        "    else {\n"
        "        if (texCoord.z > 0.0) {\n"
        "            // +Z: Front\n"
        "            uv = vec2(texCoord.x, texCoord.y);\n"
        "        } else {\n"
        "            // -Z: Back\n"
        "            uv = vec2(-texCoord.x, texCoord.y);\n"
        "        }\n"
        "        uv /= absTexCoord.z;\n"
        "    }\n"
        "    return uv;\n"
        "}\n"
        "\n"
        "vec3 remap2DToCube(vec3 texCoord2DProjective) {\n"
        "    vec2 st = (texCoord2DProjective.xy / texCoord2DProjective.z);"
        "    return normalize(vec3(1.0, st.y, -st.x));"
        "}\n"
        );

    MString *clip = mstring_new();
    mstring_append_fmt(clip, "/*  Window-clip (%slusive) */\n",
                       ps->state->window_clip_exclusive ? "Exc" : "Inc");
    if (!ps->state->window_clip_exclusive) {
        mstring_append(clip, "bool clipContained = false;\n");
    }
    mstring_append(clip, "vec2 coord = gl_FragCoord.xy - 0.5;\n"
                         "for (int i = 0; i < 8; i++) {\n"
                         "  bool outside = any(bvec4(\n"
                         "      lessThan(coord, vec2(clipRegion[i].xy)),\n"
                         "      greaterThanEqual(coord, vec2(clipRegion[i].zw))));\n"
                         "  if (!outside) {\n");
    if (ps->state->window_clip_exclusive) {
        mstring_append(clip, "    discard;\n");
    } else {
        mstring_append(clip, "    clipContained = true;\n"
                             "    break;\n");
    }
    mstring_append(clip, "  }\n"
                         "}\n");
    if (!ps->state->window_clip_exclusive) {
        mstring_append(clip, "if (!clipContained) {\n"
                             "  discard;\n"
                             "}\n");
    }

    /* Barycentric depth: the perspective mode divides the weights by w
     * (perspective-correct) and interpolates w instead of z. */
    mstring_append(
        clip,
        "vec2 unscaled_xy = gl_FragCoord.xy / surfaceScale;\n"
        "precise float bc0 = area(unscaled_xy, vtxPos1.xy, vtxPos2.xy);\n"
        "precise float bc1 = area(unscaled_xy, vtxPos2.xy, vtxPos0.xy);\n"
        "precise float bc2 = area(unscaled_xy, vtxPos0.xy, vtxPos1.xy);\n");
    if (ps->state->z_perspective) {
        mstring_append(clip, "bc0 /= vtxPos0.w;\n"
                             "bc1 /= vtxPos1.w;\n"
                             "bc2 /= vtxPos2.w;\n");
    }
    mstring_append(
        clip,
        "float inv_bcsum = 1.0 / (bc0 + bc1 + bc2);\n"
        // Denominator can be zero in case the rasterized primitive is a
        // point or a degenerate line or triangle.
        "if (isinf(inv_bcsum)) {\n"
        "  inv_bcsum = 0.0;\n"
        "}\n"
        "bc1 *= inv_bcsum;\n"
        "bc2 *= inv_bcsum;\n");
    if (ps->state->z_perspective) {
        mstring_append(
            clip,
            "precise float zvalue = vtxPos0.w + (bc1*(vtxPos1.w - vtxPos0.w) + bc2*(vtxPos2.w - vtxPos0.w));\n"
            // If GPU clipping is inaccurate, the point gl_FragCoord.xy might
            // be above the horizon of the plane of a rasterized triangle
            // making the interpolated w-coordinate above zero or negative. We
            // should prevent such wrapping through infinity by clamping to
            // infinity.
            "if (zvalue > 0.0) {\n"
            "  float zslopeofs = depthFactor*triMZ*zvalue*zvalue;\n"
            "  zvalue += depthOffset;\n"
            "  zvalue += zslopeofs;\n"
            "} else {\n"
            "  zvalue = uintBitsToFloat(0x7F7FFFFFu);\n"
            "}\n"
            "if (isnan(zvalue)) {\n"
            "  zvalue = uintBitsToFloat(0x7F7FFFFFu);\n"
            "}\n");
    } else {
        mstring_append(
            clip,
            "precise float zvalue = vtxPos0.z + (bc1*(vtxPos1.z - vtxPos0.z) + bc2*(vtxPos2.z - vtxPos0.z));\n"
            "zvalue += depthOffset;\n"
            "zvalue += depthFactor*triMZ;\n");
    }

    /* Depth clipping. A DOT_ZW stage replaces the depth later (NV_texture_shader
     * 3.8.13.1.21: the range test applies to the replaced value), so the test
     * is emitted after that stage instead. */
    bool depth_replace = false;
    for (int i = 2; i < 4; i++) {
        depth_replace |= ps->tex_modes[i] == PS_TEXTUREMODES_DOT_ZW;
    }
    if (!depth_replace) {
        psh_append_depth_range_test(ps, clip);
    }

    MString *vars = mstring_new();
    mstring_append(vars, "vec4 pD0 = vtxD0;\n");
    mstring_append(vars, "vec4 pD1 = vtxD1;\n");
    mstring_append(vars, "vec4 pB0 = vtxB0;\n");
    mstring_append(vars, "vec4 pB1 = vtxB1;\n");
    mstring_append(vars, "vec4 pFog = vec4(fogColor.rgb, clamp(vtxFog, 0.0, 1.0));\n");
    mstring_append(vars, "vec4 pT0 = vtxT0;\n");
    mstring_append(vars, "vec4 pT1 = vtxT1;\n");
    mstring_append(vars, "vec4 pT2 = vtxT2;\n");
    if (ps->state->point_sprite) {
        assert(!ps->state->rect_tex[3]);
        mstring_append(vars, "vec4 pT3 = vec4(gl_PointCoord, 1.0, 1.0);\n");
    } else {
        mstring_append(vars, "vec4 pT3 = vtxT3;\n");
    }
    mstring_append(vars, "\n");
    /* With two-sided lighting the rasterizer picks the front or back
     * colour set by triangle facing; with it off, front colours serve
     * both faces. */
    mstring_append(vars,
        "bool useBack = twoSideSel != 0u && !gl_FrontFacing;\n");
    mstring_append(vars, "vec4 v0 = useBack ? pB0 : pD0;\n");
    mstring_append(vars, "vec4 v1 = useBack ? pB1 : pD1;\n");
    mstring_append(vars, "vec4 ab;\n");
    mstring_append(vars, "vec4 cd;\n");
    mstring_append(vars, "vec4 mux_sum;\n");

    ps->code = mstring_new();

    bool color_key_comparator_defined = false;

    for (int i = 0; i < 4; i++) {

        const char *sampler_type = get_sampler_type(ps, ps->tex_modes[i], i);

        g_autofree gchar *normalize_tex_coords = g_strdup_printf("norm%d", i);
        const char *tex_remap = ps->state->rect_tex[i] ? normalize_tex_coords : "";

        assert(ps->dot_map[i] < 8);
        const char *dotmap_func = dotmap_funcs[ps->dot_map[i]];
        /* 4 (dotmap_hilo_1) is fully implemented above; only the three
         * hemisphere variants are stubs returning col.rgb. Warning from 4
         * flagged a working path as missing. */
        if (ps->dot_map[i] > 4) {
            NV2A_UNIMPLEMENTED("Dot Mapping mode %s", dotmap_func);
        }

        switch (ps->tex_modes[i]) {
        case PS_TEXTUREMODES_NONE:
            mstring_append_fmt(vars, "vec4 t%d = vec4(0.0, 0.0, 0.0, 1.0); /* PS_TEXTUREMODES_NONE */\n",
                               i);
            break;
        case PS_TEXTUREMODES_PROJECT2D: {
            if (ps->state->shadow_map[i]) {
                psh_append_shadowmap(ps, i, false, vars);
            } else {
                apply_border_adjustment(ps, vars, i, "pT%d");
                if (((ps->state->conv_tex[i] == CONVOLUTION_FILTER_GAUSSIAN) ||
                     (ps->state->conv_tex[i] == CONVOLUTION_FILTER_QUINCUNX))) {
                    apply_convolution_filter(ps, vars, i);
                } else {
                    if (ps->state->dim_tex[i] == 2) {
                        if (ps->state->tex_cubemap[i]) {
                            mstring_append_fmt(
                                vars,
                                "vec4 t%d = texture(texSamp%d, remap2DToCube(%s(pT%d.xyw)));\n",
                                i, i, tex_remap, i);
                        } else {
                            /* The projective divide saturates for q <= 0
                             * on hardware — no finite mirror image, no
                             * null sample. The saturated coordinates then
                             * resolve through the sampler's address mode:
                             * border yields the (transparent) border (CT
                             * headlight/shadow pools), repeat folds the
                             * pattern (VC3 fog sheet), clamp yields the
                             * edge (VC3 decor lightmaps). Clamping the
                             * divisor to a positive minimum reproduces
                             * exactly that. */
                            /* Native 2D Sampling: the same test as for
                             * clampTex's definition below (a render target
                             * has none) */
                            if (ps->state->zeta_y16 & (1 << i)) {
                                mstring_append_fmt(
                                    vars,
                                    "vec3 tp%d = %s(pT%d.xyw);\n"
                                    "vec4 t%d = y16Tex%d("
                                    "tp%d.xy / max(tp%d.z, 1e-15));\n",
                                    i, tex_remap, i, i, i, i, i);
                            } else if (ps->state->clamp_tex_scale &&
                                !(ps->state->clamp_tex_rt & (1 << i))) {
                                mstring_append_fmt(
                                    vars,
                                    "vec3 tp%d = %s(pT%d.xyw);\n"
                                    "vec4 t%d = clampTex%d("
                                    "tp%d.xy / max(tp%d.z, 1e-15));\n",
                                    i, tex_remap, i, i, i, i, i);
                            } else if (ps->state->zeta_pick & (1 << i)) {
                                mstring_append_fmt(
                                    vars,
                                    "vec3 tp%d = %s(pT%d.xyw);\n"
                                    "vec4 t%d = zpickTex%d("
                                    "tp%d.xy / max(tp%d.z, 1e-15));\n",
                                    i, tex_remap, i, i, i, i, i);
                            } else {
                                mstring_append_fmt(
                                    vars,
                                    "vec3 tp%d = %s(pT%d.xyw);\n"
                                    "vec4 t%d = texture(texSamp%d,"
                                    " tp%d.xy / max(tp%d.z, 1e-15));\n",
                                    i, tex_remap, i, i, i, i, i);
                            }
                        }
                    } else if (ps->state->dim_tex[i] == 3) {
                        mstring_append_fmt(vars, "vec4 t%d = textureProj(texSamp%d, vec4(pT%d.xy, 0.0, pT%d.w));\n",
                                           i, i, i, i);
                    } else {
                        fprintf(stderr, "Unhandled texture dimensions in PROJECT2D: stage=%d dim_tex=%d cubemap=%d rect=%d\n",
                                i, ps->state->dim_tex[i], ps->state->tex_cubemap[i], ps->state->rect_tex[i]);
                        assert(!"Unhandled texture dimensions");
                    }
                }
            }
            break;
        }
        case PS_TEXTUREMODES_PROJECT3D:
            if (ps->state->shadow_map[i]) {
                psh_append_shadowmap(ps, i, true, vars);
            } else {
                apply_border_adjustment(ps, vars, i, "pT%d");
                mstring_append_fmt(vars, "vec4 t%d = textureProj(texSamp%d, %s(pT%d.xyzw));\n",
                                   i, i, tex_remap, i);
            }
            break;
        case PS_TEXTUREMODES_CUBEMAP:
            if (!ps->state->tex_cubemap[i]) {
                mstring_append_fmt(vars,
                    "pT%d.xy = remapCubeTo2D(pT%d.xyz);\n",
                    i, i);
            }
            mstring_append_fmt(vars,
                "vec4 t%d = texture(texSamp%d, pT%d.xy%s);\n",
                i, i, i, ps->state->tex_cubemap[i] ? "z" : "");
            break;
        case PS_TEXTUREMODES_PASSTHRU:
            assert(!ps->state->border_adjust[i] && "Unexpected border texture on passthru");
            mstring_append_fmt(vars, "vec4 t%d = clamp(pT%d, 0.0, 1.0);\n", i, i);
            break;
        case PS_TEXTUREMODES_CLIPPLANE: {
            int j;
            mstring_append_fmt(vars, "vec4 t%d = vec4(0.0); /* PS_TEXTUREMODES_CLIPPLANE */\n",
                               i);
            for (j = 0; j < 4; j++) {
                mstring_append_fmt(vars, "  if(pT%d.%c %s 0.0) { discard; };\n",
                                   i, "xyzw"[j],
                                   ps->state->compare_mode[i][j] ? ">=" : "<");
            }
            break;
        }
        case PS_TEXTUREMODES_BUMPENVMAP:
            assert(i >= 1);

            mstring_append_fmt(vars, "vec2 dsdt%d = vec2(sign3(t%d.b), sign3(t%d.g));\n",
                               i, ps->input_tex[i], ps->input_tex[i]);

            psh_append_signed_bump(ps, vars, i, "dsdt");
            mstring_append_fmt(vars, "dsdt%d = bumpMat[%d] * dsdt%d;\n", i, i, i);

            if (ps->state->dim_tex[i] == 2) {
                mstring_append_fmt(vars, "vec4 t%d = texture(texSamp%d, %s(pT%d.xy + dsdt%d));\n",
                    i, i, tex_remap, i, i);
            } else if (ps->state->dim_tex[i] == 3) {
                // FIXME: Does hardware pass through the r/z coordinate or is it 0?
                mstring_append_fmt(vars, "vec4 t%d = texture(texSamp%d, vec3(pT%d.xy + dsdt%d, pT%d.z));\n",
                    i, i, i, i, i);
            } else {
                fprintf(stderr,"Unhandled texture dimensions in BUMPENVMAP: stage=%d dim_tex=%d\n",
                        i, ps->state->dim_tex[i]);
                assert(!"Unhandled texture dimensions");
            }
            break;
        case PS_TEXTUREMODES_BUMPENVMAP_LUM:
            assert(i >= 1);

            mstring_append_fmt(vars, "vec3 dsdtl%d = vec3(sign3(t%d.b), sign3(t%d.g), t%d.r);\n",
                               i, ps->input_tex[i], ps->input_tex[i], ps->input_tex[i]);

            psh_append_signed_bump(ps, vars, i, "dsdtl");
            mstring_append_fmt(vars, "dsdtl%d.st = bumpMat[%d] * dsdtl%d.st;\n",
                               i, i, i);

            if (ps->state->dim_tex[i] == 2) {
                mstring_append_fmt(vars, "vec4 t%d = texture(texSamp%d, %s(pT%d.xy + dsdtl%d.st));\n",
                    i, i, tex_remap, i, i);
            } else if (ps->state->dim_tex[i] == 3) {
                // FIXME: Does hardware pass through the r/z coordinate or is it 0?
                mstring_append_fmt(vars, "vec4 t%d = texture(texSamp%d, vec3(pT%d.xy + dsdtl%d.st, pT%d.z));\n",
                    i, i, i, i, i);
            } else {
                fprintf(stderr, "Unhandled texture dimensions in BUMPENVMAP_LUM: stage=%d dim_tex=%d\n",
                        i, ps->state->dim_tex[i]);
                assert(!"Unhandled texture dimensions");
            }

            mstring_append_fmt(vars, "t%d = t%d * (bumpScale[%d] * dsdtl%d.p + bumpOffset[%d]);\n",
                i, i, i, i, i);
            break;
        case PS_TEXTUREMODES_BRDF:
            assert(i >= 2);
            mstring_append_fmt(vars, "vec4 t%d = vec4(0.0); /* PS_TEXTUREMODES_BRDF */\n",
                               i);
            NV2A_UNIMPLEMENTED("PS_TEXTUREMODES_BRDF");
            break;
        case PS_TEXTUREMODES_DOT_ST:
            assert(i >= 2);
            mstring_append_fmt(vars, "/* PS_TEXTUREMODES_DOT_ST */\n");
            mstring_append_fmt(vars,
               "float dot%d = dot(pT%d.xyz, %s(t%d));\n"
               "vec2 dotST%d = vec2(dot%d, dot%d);\n",
                i, i, dotmap_func, ps->input_tex[i], i, i-1, i);

            apply_border_adjustment(ps, vars, i, "dotST%d");
            mstring_append_fmt(vars, "vec4 t%d = texture(texSamp%d, %s(dotST%d));\n",
                i, i, tex_remap, i);
            break;
        case PS_TEXTUREMODES_DOT_ZW:
            assert(i >= 2);
            mstring_append_fmt(vars, "/* PS_TEXTUREMODES_DOT_ZW */\n");
            mstring_append_fmt(vars, "float dot%d = dot(pT%d.xyz, %s(t%d));\n",
                i, i, dotmap_func, ps->input_tex[i]);
            /* Depth replace (NV_texture_shader 3.8.13.1.21): the window-space
             * depth becomes dotP / dotC, previous-stage dot product over this
             * one; polygon offset is lost; a zero divisor lands beyond the far
             * plane. Units are the rasterizer's window z (see zvalue). */
            mstring_append_fmt(vars,
                "zvalue = (dot%d != 0.0) ? dot%d / dot%d"
                " : uintBitsToFloat(0x7F7FFFFFu);\n",
                i, i - 1, i);
            psh_append_depth_range_test(ps, vars);
            mstring_append_fmt(vars, "vec4 t%d = vec4(0.0);\n", i);
            break;
        case PS_TEXTUREMODES_DOT_RFLCT_DIFF:
            assert(i == 2);
            mstring_append_fmt(vars, "/* PS_TEXTUREMODES_DOT_RFLCT_DIFF */\n");
            mstring_append_fmt(vars, "float dot%d = dot(pT%d.xyz, %s(t%d));\n",
                i, i, dotmap_func, ps->input_tex[i]);
            assert(ps->dot_map[i+1] < 8);
            mstring_append_fmt(vars, "float dot%d_n = dot(pT%d.xyz, %s(t%d));\n",
                i, i+1, dotmap_funcs[ps->dot_map[i+1]], ps->input_tex[i+1]);
            mstring_append_fmt(vars, "vec3 n_%d = vec3(dot%d, dot%d, dot%d_n);\n",
                i, i-1, i, i);
            apply_border_adjustment(ps, vars, i, "n_%d");
            if (!ps->state->tex_cubemap[i]) {
                mstring_append_fmt(vars,
                    "n_%d.xy = remapCubeTo2D(n_%d);\n", i, i);
            }
            mstring_append_fmt(vars,
                "vec4 t%d = texture(texSamp%d, n_%d%s);\n",
                i, i, i, ps->state->tex_cubemap[i] ? "" : ".xy");
            break;
        case PS_TEXTUREMODES_DOT_RFLCT_SPEC:
            assert(i == 3);
            mstring_append_fmt(vars, "/* PS_TEXTUREMODES_DOT_RFLCT_SPEC */\n");
            mstring_append_fmt(vars, "float dot%d = dot(pT%d.xyz, %s(t%d));\n",
                i, i, dotmap_func, ps->input_tex[i]);
            mstring_append_fmt(vars, "vec3 n_%d = vec3(dot%d, dot%d, dot%d);\n",
                i, i-2, i-1, i);
            mstring_append_fmt(vars, "vec3 e_%d = vec3(pT%d.w, pT%d.w, pT%d.w);\n",
                i, i-2, i-1, i);
            mstring_append_fmt(vars, "vec3 rv_%d = 2*n_%d*dot(n_%d,e_%d)/dot(n_%d,n_%d) - e_%d;\n",
                i, i, i, i, i, i, i);
            apply_border_adjustment(ps, vars, i, "rv_%d");
            if (!ps->state->tex_cubemap[i]) {
                mstring_append_fmt(vars,
                    "rv_%d.xy = remapCubeTo2D(rv_%d);\n", i, i);
            }
            mstring_append_fmt(vars,
                "vec4 t%d = texture(texSamp%d, rv_%d%s);\n",
                i, i, i, ps->state->tex_cubemap[i] ? "" : ".xy");
            break;
        case PS_TEXTUREMODES_DOT_STR_3D:
            assert(i == 3);
            mstring_append_fmt(vars, "/* PS_TEXTUREMODES_DOT_STR_3D */\n");
            mstring_append_fmt(vars,
               "float dot%d = dot(pT%d.xyz, %s(t%d));\n"
               "vec3 dotSTR%d = vec3(dot%d, dot%d, dot%d);\n",
                i, i, dotmap_func, ps->input_tex[i],
                i, i-2, i-1, i);

            apply_border_adjustment(ps, vars, i, "dotSTR%d");
            mstring_append_fmt(vars,
                "vec4 t%d = texture(texSamp%d, %s(dotSTR%d%s));\n",
                i, i, tex_remap, i, ps->state->dim_tex[i] == 2 ? ".xy" : "");
            break;
        case PS_TEXTUREMODES_DOT_STR_CUBE:
            assert(i == 3);
            mstring_append_fmt(vars, "/* PS_TEXTUREMODES_DOT_STR_CUBE */\n");
            mstring_append_fmt(vars, "float dot%d = dot(pT%d.xyz, %s(t%d));\n",
                i, i, dotmap_func, ps->input_tex[i]);
            mstring_append_fmt(vars, "vec3 dotSTR%dCube = vec3(dot%d, dot%d, dot%d);\n",
                               i, i-2, i-1, i);
            apply_border_adjustment(ps, vars, i, "dotSTR%dCube");
            if (!ps->state->tex_cubemap[i]) {
                mstring_append_fmt(vars,
                    "dotSTR%dCube.xy = remapCubeTo2D(dotSTR%dCube);\n",
                    i, i);
            }
            mstring_append_fmt(vars,
                "vec4 t%d = texture(texSamp%d, dotSTR%dCube%s);\n",
                i, i, i, ps->state->tex_cubemap[i] ? "" : ".xy");
            break;
        case PS_TEXTUREMODES_DPNDNT_AR:
            assert(i >= 1);
            assert(!ps->state->rect_tex[i]);
            mstring_append_fmt(vars, "vec2 t%dAR = t%d.ar;\n", i, ps->input_tex[i]);
            apply_border_adjustment(ps, vars, i, "t%dAR");
            mstring_append_fmt(vars, "vec4 t%d = texture(texSamp%d, %s(t%dAR));\n",
                i, i, tex_remap, i);
            break;
        case PS_TEXTUREMODES_DPNDNT_GB:
            assert(i >= 1);
            assert(!ps->state->rect_tex[i]);
            mstring_append_fmt(vars, "vec2 t%dGB = t%d.gb;\n", i, ps->input_tex[i]);
            apply_border_adjustment(ps, vars, i, "t%dGB");
            mstring_append_fmt(vars, "vec4 t%d = texture(texSamp%d, %s(t%dGB));\n",
                i, i, tex_remap, i);
            break;
        case PS_TEXTUREMODES_DOTPRODUCT:
            assert(i == 1 || i == 2);
            mstring_append_fmt(vars, "/* PS_TEXTUREMODES_DOTPRODUCT */\n");
            mstring_append_fmt(vars, "float dot%d = dot(pT%d.xyz, %s(t%d));\n",
                i, i, dotmap_func, ps->input_tex[i]);
            mstring_append_fmt(vars, "vec4 t%d = vec4(0.0);\n", i);
            break;
        case PS_TEXTUREMODES_DOT_RFLCT_SPEC_CONST:
            assert(i == 3);
            mstring_append_fmt(vars, "vec4 t%d = vec4(0.0); /* PS_TEXTUREMODES_DOT_RFLCT_SPEC_CONST */\n",
                               i);
            NV2A_UNIMPLEMENTED("PS_TEXTUREMODES_DOT_RFLCT_SPEC_CONST");
            break;
        default:
            fprintf(stderr, "Unknown ps tex mode: 0x%x\n", ps->tex_modes[i]);
            assert(!"Unknown ps texture mode.");
            break;
        }

        if (sampler_type != NULL) {
            if (ps->opts.vulkan) {
                mstring_append_fmt(preflight, "layout(binding = %d) ", ps->opts.tex_binding + i);
            }
            mstring_append_fmt(preflight, "uniform %s texSamp%d;\n", sampler_type, i);

            /* Native 2D Sampling: above 1x, an unrotated draw without
             * perspective (its three corners at one w: UI, menus, text,
             * full-screen images) takes its texture coordinate at the centre
             * of the native (1x) pixel, so it picks the texels 1x picks:
             * read at every fine pixel, a point-sampled draw whose 1x
             * centres sit on texel edges showed the texel beside it in half
             * of each 1x pixel (KOTOR's menu text moved half a pixel), and
             * neighbours in an atlas or the far side of a repeating texture
             * bled into the edges (Splinter Cell's icons, DW3's stripes).
             * - The 1x centre's coordinate is rounded to 1/8192 of a texel,
             *   as 1x computes it, and a point-sampled read takes the texel
             *   it falls in, an exact texel edge the one after it (floor at
             *   1x), nudged by 1/16384 so the host's nearest rounding
             *   cannot tie: Gunvalkyrie's HUD and Onimusha's transitions
             *   have corners exactly on texel edges (1x shows the texel
             *   after), KOTOR's glyphs 1/4096 before one (1x shows the
             *   texel before) (NNshi's captures).
             * - A filtered read (bit 4 + n of clamp_tex_rt) takes the 1x
             *   centre through the game's own sampler, unbiased: bilinear
             *   1:1 draws on texel edges blend two texels at 1x (Onimusha's
             *   "hard disk"), and a bias blended in a transparent row's
             *   neighbour (a line above Onimusha's "o").
             * - The read stays inside the texels the triangle spans (tlo,
             *   thi): fine pixels just inside a bottom or right edge on a
             *   1x centre took the next glyph in KOTOR's atlas.
             * - A draw at one texel per 1x pixel ("one") reads the centre of
             *   that texel; a scaled one reads at the 1x centre with the 1x
             *   gradients, the 1x picture scaled up.
             * Render targets, projected, cube, 3D, shadow and convolution
             * reads are left
             * alone. Tried on the texture-upscale branch and dropped:
             * coarser rounding with a tie bias, blending four 1x reads,
             * leaving out mipmapped textures (NNshi's tests). */
            /* Scaled depth (PshState.zeta_pick): a point-sampled
             * depth buffer at the internal resolution, read one texel per
             * pixel, is read half a native pixel further on. Its coordinate
             * follows D3D's convention, which puts a 1x pixel's centre on
             * the edge of its texel; at Nx that edge lies N/2 fine texels
             * before the fine pixel's own one, and at depth edges the
             * fine pixels read their neighbours' depth (outlines). */
            /* A 32-bit depth buffer read as a Y16 image twice its width
             * (zeta_y16): each depth pixel is two 16-bit halves side by
             * side, so at Nx the halves of neighbouring fine pixels
             * interleave and no single coordinate picks the half a 1x read
             * takes for all the fine pixels it covers (Midtown Madness 3's
             * stripes and dotted lines). The half and the 1x depth pixel come
             * from the coordinate of the fragment's 1x pixel centre, as the
             * game reads it at 1x; the fine depth pixel inside it from the
             * fragment's place in its 1x pixel, so each fine pixel reads its
             * own depth. Point read, clamped to the image. */
            if ((ps->state->zeta_y16 & (1 << i)) &&
                ps->tex_modes[i] == PS_TEXTUREMODES_PROJECT2D) {
                mstring_append_fmt(preflight,
                    "vec4 y16Tex%d(vec2 uv) {\n"
                    "    ivec2 fsz = textureSize(texSamp%d, 0);\n"
                    "    ivec2 n = max(surfaceScale, ivec2(1));\n"
                    "    vec2 s = vec2(n);\n"
                    "    vec2 t = uv * vec2(fsz) / s;\n"
                    "    vec2 dx = dFdx(t), dy = dFdy(t);\n"
                    "    vec2 cell = floor(gl_FragCoord.xy / s);\n"
                    "    vec2 d = (cell + 0.5) * s - gl_FragCoord.xy;\n"
                    "    vec2 tc = t + dx * d.x + dy * d.y;\n"
                    "    ivec2 k = clamp(ivec2(floor(tc)), ivec2(0),\n"
                    "                    fsz / n - ivec2(1));\n"
                    "    ivec2 j = clamp(ivec2(floor(gl_FragCoord.xy - cell * s)),\n"
                    "                    ivec2(0), n - ivec2(1));\n"
                    "    if (dx.x < 0.0) j.x = n.x - 1 - j.x;\n"
                    "    if (dy.y < 0.0) j.y = n.y - 1 - j.y;\n"
                    "    ivec2 f = ivec2(2 * ((k.x >> 1) * n.x + j.x) + (k.x & 1),\n"
                    "                    k.y * n.y + j.y);\n"
                    "    return texelFetch(texSamp%d, clamp(f, ivec2(0), fsz - ivec2(1)), 0);\n"
                    "}\n",
                    i, i, i);
            }
            if ((ps->state->zeta_pick & (1 << i)) &&
                ps->tex_modes[i] == PS_TEXTUREMODES_PROJECT2D) {
                mstring_append_fmt(preflight,
                    "vec4 zpickTex%d(vec2 uv) {\n"
                    "    vec2 sz = vec2(textureSize(texSamp%d, 0));\n"
                    "    vec2 t = uv * sz, dx = dFdx(t), dy = dFdy(t);\n"
                    "    bool one = abs(length(dx) - 1.0) < 0.01 &&\n"
                    "               abs(length(dy) - 1.0) < 0.01 &&\n"
                    "               min(abs(dx.x), abs(dx.y)) < 0.01 &&\n"
                    "               min(abs(dy.x), abs(dy.y)) < 0.01;\n"
                    "    if (one) {\n"
                    "        vec2 h = 0.5 * vec2(surfaceScale);\n"
                    "        t += dx * h.x + dy * h.y;\n"
                    "    }\n"
                    "    return texture(texSamp%d, t / sz);\n"
                    "}\n",
                    i, i, i);
            }
            if (ps->state->clamp_tex_scale &&
                !(ps->state->clamp_tex_rt & (1 << i)) &&
                ps->tex_modes[i] == PS_TEXTUREMODES_PROJECT2D &&
                !ps->state->shadow_map[i] && ps->state->dim_tex[i] == 2 &&
                !ps->state->tex_cubemap[i] &&
                ps->state->conv_tex[i] != CONVOLUTION_FILTER_GAUSSIAN &&
                ps->state->conv_tex[i] != CONVOLUTION_FILTER_QUINCUNX) {
                const char *bias =
                    (ps->state->clamp_tex_rt & (1 << (4 + i))) ?
                        "" : "+ 1.0 / 16384.0";
                mstring_append_fmt(preflight,
                    "vec4 clampTex%d(vec2 uv) {\n"
                    "    vec2 sz = vec2(textureSize(texSamp%d, 0));\n"
                    "    vec2 t = uv * sz, dx = dFdx(t), dy = dFdy(t);\n"
                    "    float s = 1.0 / %d.0, e = 0.01 * s;\n"
                    "    bool one = abs(length(dx) - s) < e &&\n"
                    "               abs(length(dy) - s) < e &&\n"
                    "               min(abs(dx.x), abs(dx.y)) < e &&\n"
                    "               min(abs(dy.x), abs(dy.y)) < e;\n",
                    i, i, ps->state->clamp_tex_scale);
                mstring_append_fmt(preflight,
                    "    vec2 ax = abs(dx), ay = abs(dy);\n"
                    "    bool axis = min(ax.x, ax.y) <= 1e-3 * max(ax.x, ax.y) &&\n"
                    "                min(ay.x, ay.y) <= 1e-3 * max(ay.x, ay.y);\n"
                    "    bool flat2d = vtxPos0.w == vtxPos1.w && vtxPos1.w == vtxPos2.w;\n"
                    "    vec2 gx = dFdx(uv), gy = dFdy(uv);\n"
                    "    vec2 tlo = vec2(-1e9), thi = vec2(1e9);\n"
                    "    if (axis && flat2d) {\n"
                    "        vec2 e0 = vtxPos0.xy / s - gl_FragCoord.xy;\n"
                    "        vec2 e1 = vtxPos1.xy / s - gl_FragCoord.xy;\n"
                    "        vec2 e2 = vtxPos2.xy / s - gl_FragCoord.xy;\n"
                    "        vec2 t0 = t + dx * e0.x + dy * e0.y;\n"
                    "        vec2 t1 = t + dx * e1.x + dy * e1.y;\n"
                    "        vec2 t2 = t + dx * e2.x + dy * e2.y;\n"
                    "        tlo = min(min(t0, t1), t2);\n"
                    "        thi = max(max(t0, t1), t2);\n"
                    "        vec2 o = (floor(gl_FragCoord.xy * s) + 0.5) / s - gl_FragCoord.xy;\n"
                    "        t = round((t + dx * o.x + dy * o.y) * %s) / %s %s;\n"
                    "        if (one) {\n"
                    "            vec2 blo = floor(tlo + 1.0 / 64.0);\n"
                    "            vec2 bhi = max(ceil(thi - 1.0 / 64.0), blo + 1.0);\n"
                    "            return textureGrad(texSamp%d, clamp(t, blo + 1.0 / 128.0,\n"
                    "                bhi - 1.0 / 128.0) / sz, gx / s, gy / s);\n"
                    "        }\n"
                    "        if (!one) {\n"
                    "            return textureGrad(texSamp%d, t / sz, gx / s, gy / s);\n"
                    "        }\n"
                    "    }\n",
                    "8192.0", "8192.0", bias, i, i);
                mstring_append_fmt(preflight,
                    "    vec2 f = floor(t), fc = clamp(f, vec2(0.0), sz - 1.0);\n"
                    "    vec2 flo = floor(tlo + 1.0 / 64.0);\n"
                    "    f = clamp(f, flo, max(ceil(thi - 1.0 / 64.0) - 1.0, flo));\n"
                    "    vec2 c = one ? (f + 0.5) / sz : uv;\n"
                    "    return textureGrad(texSamp%d, c, dFdx(uv), dFdy(uv));\n"
                    "}\n",
                    i);
            }

            /* As this means a texture fetch does happen, do alphakill */
            if (ps->state->alpha_dynamic) {
                mstring_append_fmt(vars,
                    "if ((alphaKillMask & %du) != 0u && t%d.a == 0.0)"
                    " { discard; };\n", 1 << i, i);
            } else if (ps->state->alphakill[i]) {
                mstring_append_fmt(vars, "if (t%d.a == 0.0) { discard; };\n",
                                   i);
            }

            enum PS_COLORKEYMODE color_key_mode = ps->state->colorkey_mode[i];
            if (color_key_mode != COLOR_KEY_NONE) {
                if (!color_key_comparator_defined) {
                    define_colorkey_comparator(preflight);
                    color_key_comparator_defined = true;
                }

                // clang-format off
                mstring_append_fmt(
                    vars,
                    "if (check_color_key(t%d, colorKey[%d], colorKeyMask[%d])) {\n",
                    i, i, i);
                // clang-format on

                switch (color_key_mode) {
                case COLOR_KEY_DISCARD:
                    mstring_append(vars, "  discard;\n");
                    break;

                case COLOR_KEY_KILL_ALPHA:
                    mstring_append_fmt(vars, "  t%d.a = 0.0;\n", i);
                    break;

                case COLOR_KEY_KILL_COLOR_AND_ALPHA:
                    mstring_append_fmt(vars, "  t%d = vec4(0.0);\n", i);
                    break;

                default:
                    fprintf(stderr, "Unhandled color key mode: stage=%d mode=%d\n", i, color_key_mode);
                    assert(!"Unhandled key mode.");
                }

                mstring_append(vars, "}\n");
            }

            if (ps->state->rect_tex[i]) {
                mstring_append_fmt(preflight,
                "vec2 norm%d(vec2 coord) {\n"
                "    return coord / (textureSize(texSamp%d, 0) / texScale[%d]);\n"
                "}\n",
                i, i, i);
                mstring_append_fmt(preflight,
                "vec3 norm%d(vec3 coord) {\n"
                "    return vec3(norm%d(coord.xy), coord.z);\n"
                "}\n",
                i, i);
                mstring_append_fmt(preflight,
                "vec4 norm%d(vec4 coord) {\n"
                "    return vec4(norm%d(coord.xy), 0, coord.w);\n"
                "}\n",
                i, i);
            }
            if (ps->state->signed_rgba & (1 << i)) {
                psh_append_signed_rgba(ps, vars, i);
            } else {
                psh_append_signed_g8b8(ps, vars, i);
            }
        }
    }

    for (int unit = 0; unit < 4; unit++) {
        unsigned signs = ps->state->g8b8_signed[unit];
        if (ps->state->signed_rgba & (1 << unit)) {
            for (int c = 0; c < 4; c++) {
                if (signs & signed_rgba_bit[c]) {
                    mstring_append_fmt(vars,
                        "t%d.%c = clamp(signedT%d.%c, -1.0, 1.0);\n",
                        unit, "rgba"[c], unit, "xyzw"[c]);
                }
            }
            continue;
        }
        for (int component = 0; component < 4; component++) {
            unsigned bit = component == 0 ? 4 : component == 1 ? 2 :
                           component == 2 ? 1 : 8;
            if (signs & bit) {
                mstring_append_fmt(vars, "t%d.%c = clamp(signedGB%d.%c, -1.0, 1.0);\n",
                                   unit, "rgba"[component], unit,
                                   component == 0 || component == 2 ? 'x' : 'y');
            }
        }
    }

    if (ps->state->combiner_dynamic) {
        emit_dynamic_combiner(ps, preflight);
    } else {
        for (int i = 0; i < ps->num_stages; i++) {
            ps->cur_stage = i;
            mstring_append_fmt(ps->code, "// Stage %d\n", i);
            MString* color = add_stage_code(ps, ps->stage[i].rgb_input, ps->stage[i].rgb_output, "rgb", false);
            MString* alpha = add_stage_code(ps, ps->stage[i].alpha_input, ps->stage[i].alpha_output, "a", true);

            mstring_append(ps->code, mstring_get_str(color));
            mstring_append(ps->code, mstring_get_str(alpha));
            mstring_unref(color);
            mstring_unref(alpha);
        }

        if (ps->final_input.enabled) {
            ps->cur_stage = 8;
            mstring_append(ps->code, "// Final Combiner\n");
            add_final_stage_code(ps, ps->final_input);
        }
    }

    if (ps->state->alpha_dynamic || ps->state->alpha_test) {
        /* The comparison function is a uniform: baking it in would compile
         * one shader variant per function for identical code. */
        if (ps->state->alpha_dynamic) {
            mstring_append(ps->code, "if (alphaTestEnable != 0) {\n");
        }
        mstring_append(ps->code,
            "int fragAlpha = int(round(fragColor.a * 255.0));\n"
            "bool alphaPass;\n"
            "switch (alphaFunc) {\n"
            "case 0: alphaPass = false; break;\n"
            "case 1: alphaPass = fragAlpha < alphaRef; break;\n"
            "case 2: alphaPass = fragAlpha == alphaRef; break;\n"
            "case 3: alphaPass = fragAlpha <= alphaRef; break;\n"
            "case 4: alphaPass = fragAlpha > alphaRef; break;\n"
            "case 5: alphaPass = fragAlpha != alphaRef; break;\n"
            "case 6: alphaPass = fragAlpha >= alphaRef; break;\n"
            "default: alphaPass = true; break;\n"
            "}\n"
            "if (!alphaPass) discard;\n");
        if (ps->state->alpha_dynamic) {
            mstring_append(ps->code, "}\n");
        }
    }

    for (int i = 0; i < ps->num_var_refs; i++) {
        mstring_append_fmt(vars, "vec4 %s = vec4(0);\n", ps->var_refs[i]);
        if (strcmp(ps->var_refs[i], "r0") == 0) {
            if (ps->tex_modes[0] != PS_TEXTUREMODES_NONE) {
                mstring_append(vars, "r0.a = t0.a;\n");
            } else {
                mstring_append(vars, "r0.a = 1.0;\n");
            }
        }
    }

    /* With integer depth buffers Xbox hardware floors values. For gl_FragDepth
     * range [0,1] Radeon floors values to integer depth buffer, but Intel UHD
     * 770 rounds to nearest. For 24-bit OpenGL/Vulkan integer depth buffer,
     * we divide the desired depth integer value by 16777216.0, then add 1 in
     * integer bit representation to get the same result as dividing the
     * desired depth integer by 16777215.0 would give. (GPUs can't divide by
     * 16777215.0, only multiply by 1.0/16777215.0 which gives different results
     * due to rounding.)
     */

    /* Signed blending: the source's bytes are two's complement (0x80..0xFF
     * are -1..-1/128 of full scale), added to or subtracted from the target
     * as it is, then clamped; checked against the hardware's captures of
     * nxdk_pgraph_tests Blend_tests spot_1_SADD and spot_1_SREVSUB by XCode32
     * (xemu-project/xemu#996). Midnight Club 3 builds its headlights so. */
    if (ps->state->signed_blend) {
        if (ps->opts.vulkan) {
            mstring_append_fmt(preflight,
                               "layout(binding = %d) uniform sampler2D blendDest;\n",
                               ps->opts.tex_binding + 4);
        } else {
            mstring_append(preflight, "uniform sampler2D blendDest;\n");
        }
        mstring_append_fmt(
            ps->code,
            "{\n"
            "    vec4 dst = texelFetch(blendDest, ivec2(gl_FragCoord.xy), 0);\n"
            "    vec4 b = round(clamp(fragColor, 0.0, 1.0) * 255.0);\n"
            "    vec4 s = (b - 256.0 * step(128.0, b)) / 127.0;\n"
            "    fragColor = clamp(dst %s s, 0.0, 1.0);\n"
            "}\n",
            ps->state->signed_blend == 6 ? "+" : "-");
    }

    switch (ps->state->depth_format) {
    case DEPTH_FORMAT_D16:
        // 16-bit unsigned int
        mstring_append(
            ps->code,
            "gl_FragDepth = floor(zvalue) / 65535.0;\n");
        break;
    case DEPTH_FORMAT_D24:
        // 24-bit unsigned int
        mstring_append(
            ps->code,
            "gl_FragDepth = uintBitsToFloat(floatBitsToUint(floor(zvalue) / 16777216.0) + 1u);\n");
        break;
    default:
        // TODO: handle floating-point depth buffers properly
        mstring_append(ps->code, "gl_FragDepth = zvalue / clipRange.y;\n");
        break;
    }

    MString *final = mstring_new();
    mstring_append_fmt(final, "#version %d\n\n",
                       ps->opts.vulkan ? 450 : (ps->opts.locations ? 410 : 400));
    mstring_append(final, mstring_get_str(preflight));
    mstring_append(final, "void main() {\n");
    mstring_append(final, mstring_get_str(clip));
    mstring_append(final, mstring_get_str(vars));
    mstring_append(final, mstring_get_str(ps->code));
    mstring_append(final, "}\n");

    mstring_unref(preflight);
    mstring_unref(vars);
    mstring_unref(ps->code);

    return final;
}

static void parse_input(struct InputInfo *var, int value)
{
    var->reg = value & 0xF;
    var->chan = value & 0x10;
    var->mod = value & 0xE0;
}

static void parse_combiner_inputs(uint32_t value,
                                struct InputInfo *a, struct InputInfo *b,
                                struct InputInfo *c, struct InputInfo *d)
{
    parse_input(d, value & 0xFF);
    parse_input(c, (value >> 8) & 0xFF);
    parse_input(b, (value >> 16) & 0xFF);
    parse_input(a, (value >> 24) & 0xFF);
}

static void parse_combiner_output(uint32_t value, struct OutputInfo *out)
{
    out->cd = value & 0xF;
    out->ab = (value >> 4) & 0xF;
    out->muxsum = (value >> 8) & 0xF;
    int flags = value >> 12;
    out->flags = flags;
    out->cd_op = flags & 1;
    out->ab_op = flags & 2;
    out->muxsum_op = flags & 4;
    out->mapping = flags & 0x38;
    out->ab_alphablue = flags & 0x80;
    out->cd_alphablue = flags & 0x40;
}

MString *pgraph_glsl_gen_psh(const PshState *state, GenPshGlslOptions opts)
{
    int i;
    struct PixelShader ps;
    memset(&ps, 0, sizeof(ps));

    ps.opts = opts;
    ps.state = state;

    ps.num_stages = state->combiner_control & 0xFF;
    ps.flags = state->combiner_control >> 8;
    for (i = 0; i < 4; i++) {
        ps.tex_modes[i] = (state->shader_stage_program >> (i * 5)) & 0x1F;
    }

    ps.dot_map[0] = 0;
    ps.dot_map[1] = (state->other_stage_input >> 0) & 0xf;
    ps.dot_map[2] = (state->other_stage_input >> 4) & 0xf;
    ps.dot_map[3] = (state->other_stage_input >> 8) & 0xf;

    ps.input_tex[0] = -1;
    ps.input_tex[1] = 0;
    ps.input_tex[2] = (state->other_stage_input >> 16) & 0xF;
    ps.input_tex[3] = (state->other_stage_input >> 20) & 0xF;
    for (i = 0; i < ps.num_stages; i++) {
        parse_combiner_inputs(state->rgb_inputs[i],
            &ps.stage[i].rgb_input.a, &ps.stage[i].rgb_input.b,
            &ps.stage[i].rgb_input.c, &ps.stage[i].rgb_input.d);
        parse_combiner_inputs(state->alpha_inputs[i],
            &ps.stage[i].alpha_input.a, &ps.stage[i].alpha_input.b,
            &ps.stage[i].alpha_input.c, &ps.stage[i].alpha_input.d);

        parse_combiner_output(state->rgb_outputs[i], &ps.stage[i].rgb_output);
        parse_combiner_output(state->alpha_outputs[i], &ps.stage[i].alpha_output);
    }

    struct InputInfo blank;
    ps.final_input.enabled = state->final_inputs_0 || state->final_inputs_1;
    if (ps.final_input.enabled) {
        parse_combiner_inputs(state->final_inputs_0,
                              &ps.final_input.a, &ps.final_input.b,
                              &ps.final_input.c, &ps.final_input.d);
        parse_combiner_inputs(state->final_inputs_1,
                              &ps.final_input.e, &ps.final_input.f,
                              &ps.final_input.g, &blank);
        int flags = state->final_inputs_1 & 0xFF;
        ps.final_input.clamp_sum = flags & PS_FINALCOMBINERSETTING_CLAMP_SUM;
        ps.final_input.inv_v1 = flags & PS_FINALCOMBINERSETTING_COMPLEMENT_V1;
        ps.final_input.inv_r0 = flags & PS_FINALCOMBINERSETTING_COMPLEMENT_R0;
    }

    return psh_convert(&ps);
}

void pgraph_glsl_set_psh_uniform_values(PGRAPHState *pg,
                                        const PshUniformLocs locs,
                                        PshUniformValues *values)
{
    if (locs[PshUniform_twoSideSel] != -1) {
        values->twoSideSel[0] = pg->two_side_light_en ? 1 : 0;
    }
    if (locs[PshUniform_consts] != -1) {
        for (int i = 0; i < 9; i++) {
            uint32_t constant[2];
            if (i == 8) {
                /* final combiner */
                constant[0] = pgraph_reg_r(pg, NV_PGRAPH_SPECFOGFACTOR0);
                constant[1] = pgraph_reg_r(pg, NV_PGRAPH_SPECFOGFACTOR1);
            } else {
                constant[0] =
                    pgraph_reg_r(pg, NV_PGRAPH_COMBINEFACTOR0 + i * 4);
                constant[1] =
                    pgraph_reg_r(pg, NV_PGRAPH_COMBINEFACTOR1 + i * 4);
            }

            for (int j = 0; j < 2; j++) {
                int idx = i * 2 + j;
                pgraph_argb_pack32_to_rgba_float(constant[j],
                                                 values->consts[idx]);
            }
        }
    }
    if (locs[PshUniform_combCtl] != -1) {
        values->combCtl[0] = pgraph_reg_r(pg, NV_PGRAPH_COMBINECTL);
        values->combFinal0[0] = pgraph_reg_r(pg, NV_PGRAPH_COMBINESPECFOG0);
        values->combFinal1[0] = pgraph_reg_r(pg, NV_PGRAPH_COMBINESPECFOG1);
        for (int i = 0; i < 8; i++) {
            values->combRgbIn[i] =
                pgraph_reg_r(pg, NV_PGRAPH_COMBINECOLORI0 + i * 4);
            values->combRgbOut[i] =
                pgraph_reg_r(pg, NV_PGRAPH_COMBINECOLORO0 + i * 4);
            values->combAlphaIn[i] =
                pgraph_reg_r(pg, NV_PGRAPH_COMBINEALPHAI0 + i * 4);
            values->combAlphaOut[i] =
                pgraph_reg_r(pg, NV_PGRAPH_COMBINEALPHAO0 + i * 4);
        }
    }
    if (locs[PshUniform_alphaKillMask] != -1) {
        uint32_t mask = 0;
        for (int i = 0; i < 4; i++) {
            uint32_t ctl_0 = pgraph_reg_r(pg, NV_PGRAPH_TEXCTL0_0 + i * 4);
            if (pgraph_is_texture_stage_active(pg, i) &&
                (ctl_0 & NV_PGRAPH_TEXCTL0_0_ENABLE) &&
                (ctl_0 & NV_PGRAPH_TEXCTL0_0_ALPHAKILLEN)) {
                mask |= 1u << i;
            }
        }
        values->alphaKillMask[0] = mask;
    }
    if (locs[PshUniform_alphaTestEnable] != -1) {
        values->alphaTestEnable[0] =
            (pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0) &
             NV_PGRAPH_CONTROL_0_ALPHATESTENABLE) ? 1 : 0;
    }
    if (locs[PshUniform_alphaFunc] != -1) {
        values->alphaFunc[0] = GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0),
                                        NV_PGRAPH_CONTROL_0_ALPHAFUNC);
    }
    if (locs[PshUniform_alphaRef] != -1) {
        int alpha_ref = GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0),
                                 NV_PGRAPH_CONTROL_0_ALPHAREF);
        values->alphaRef[0] = alpha_ref;
    }
    if (locs[PshUniform_colorKey] != -1) {
        values->colorKey[0] = pgraph_reg_r(pg, NV_PGRAPH_COLORKEYCOLOR0);
        values->colorKey[1] = pgraph_reg_r(pg, NV_PGRAPH_COLORKEYCOLOR1);
        values->colorKey[2] = pgraph_reg_r(pg, NV_PGRAPH_COLORKEYCOLOR2);
        values->colorKey[3] = pgraph_reg_r(pg, NV_PGRAPH_COLORKEYCOLOR3);
    }
    if (locs[PshUniform_colorKeyMask] != -1) {
       for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
            values->colorKeyMask[i] =
                get_color_key_mask_for_texture(pg, i);
        }
    }
    if (locs[PshUniform_borderLogicalSize] != -1) {
        /* Texture coordinates stay relative to the reported size; the real
         * texture is doubled and shifted by the 4 texel border. */
        for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
            uint32_t tex_fmt = pgraph_reg_r(pg, NV_PGRAPH_TEXFMT0 + i * 4);
            unsigned int sz[3] = {
                1u << GET_MASK(tex_fmt, NV_PGRAPH_TEXFMT0_BASE_SIZE_U),
                1u << GET_MASK(tex_fmt, NV_PGRAPH_TEXFMT0_BASE_SIZE_V),
                1u << GET_MASK(tex_fmt, NV_PGRAPH_TEXFMT0_BASE_SIZE_P),
            };
            for (int j = 0; j < 3; j++) {
                values->borderLogicalSize[i][j] = sz[j];
                values->borderInvRealSize[i][j] =
                    sz[j] < 8 ? 0.0625f : 1.0f / (sz[j] * 2.0f);
            }
        }
    }

    for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
        /* Bump luminance only during stages 1 - 3 */
        if (i > 0) {
            if (locs[PshUniform_bumpMat] != -1) {
                uint32_t m_u32[4];
                m_u32[0] = pgraph_reg_r(pg, NV_PGRAPH_BUMPMAT00 + 4 * (i - 1));
                m_u32[1] = pgraph_reg_r(pg, NV_PGRAPH_BUMPMAT01 + 4 * (i - 1));
                m_u32[2] = pgraph_reg_r(pg, NV_PGRAPH_BUMPMAT10 + 4 * (i - 1));
                m_u32[3] = pgraph_reg_r(pg, NV_PGRAPH_BUMPMAT11 + 4 * (i - 1));
                values->bumpMat[i][0] = *(float *)&m_u32[0];
                values->bumpMat[i][1] = *(float *)&m_u32[1];
                values->bumpMat[i][2] = *(float *)&m_u32[2];
                values->bumpMat[i][3] = *(float *)&m_u32[3];
            }
            if (locs[PshUniform_bumpScale] != -1) {
                uint32_t v =
                    pgraph_reg_r(pg, NV_PGRAPH_BUMPSCALE1 + (i - 1) * 4);
                values->bumpScale[i] = *(float *)&v;
            }
            if (locs[PshUniform_bumpOffset] != -1) {
                uint32_t v =
                    pgraph_reg_r(pg, NV_PGRAPH_BUMPOFFSET1 + (i - 1) * 4);
                values->bumpOffset[i] = *(float *)&v;
            }
        }
        if (locs[PshUniform_texScale] != -1) {
            values->texScale[0] = 1.0; /* Renderer will override this */
        }
    }

    if (locs[PshUniform_fogColor] != -1) {
        uint32_t fog_color = pgraph_reg_r(pg, NV_PGRAPH_FOGCOLOR);
        values->fogColor[0][0] =
            GET_MASK(fog_color, NV_PGRAPH_FOGCOLOR_RED) / 255.0;
        values->fogColor[0][1] =
            GET_MASK(fog_color, NV_PGRAPH_FOGCOLOR_GREEN) / 255.0;
        values->fogColor[0][2] =
            GET_MASK(fog_color, NV_PGRAPH_FOGCOLOR_BLUE) / 255.0;
        values->fogColor[0][3] =
            GET_MASK(fog_color, NV_PGRAPH_FOGCOLOR_ALPHA) / 255.0;
    }

    if (locs[PshUniform_clipRange] != -1) {
        pgraph_glsl_set_clip_range_uniform_value(pg, values->clipRange[0]);
    }

    bool polygon_offset_enabled = false;
    if (pg->primitive_mode >= PRIM_TYPE_TRIANGLES) {
        uint32_t raster = pgraph_reg_r(pg, NV_PGRAPH_SETUPRASTER);
        uint32_t polygon_mode =
            GET_MASK(raster, NV_PGRAPH_SETUPRASTER_FRONTFACEMODE);

        if ((polygon_mode == NV_PGRAPH_SETUPRASTER_FRONTFACEMODE_FILL &&
             (raster & NV_PGRAPH_SETUPRASTER_POFFSETFILLENABLE)) ||
            (polygon_mode == NV_PGRAPH_SETUPRASTER_FRONTFACEMODE_LINE &&
             (raster & NV_PGRAPH_SETUPRASTER_POFFSETLINEENABLE)) ||
            (polygon_mode == NV_PGRAPH_SETUPRASTER_FRONTFACEMODE_POINT &&
             (raster & NV_PGRAPH_SETUPRASTER_POFFSETPOINTENABLE))) {
            polygon_offset_enabled = true;
        }
    }

    if (locs[PshUniform_depthOffset] != -1) {
        float zbias = 0.0f;

        if (polygon_offset_enabled) {
            uint32_t zbias_u32 = pgraph_reg_r(pg, NV_PGRAPH_ZOFFSETBIAS);
            zbias = *(float *)&zbias_u32;
        }

        values->depthOffset[0] = zbias;
    }

    if (locs[PshUniform_depthFactor] != -1) {
        float zfactor = 0.0f;

        if (polygon_offset_enabled) {
            uint32_t zfactor_u32 = pgraph_reg_r(pg, NV_PGRAPH_ZOFFSETFACTOR);
            zfactor = *(float *)&zfactor_u32;
            if (zfactor != 0.0f &&
                (pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0) &
                 NV_PGRAPH_CONTROL_0_Z_PERSPECTIVE_ENABLE)) {
                /* FIXME: for w-buffering, polygon slope in screen-space is
                 * computed per-pixel, but Xbox appears to use constant that
                 * is the polygon slope at the first visible pixel in top-left
                 * order.
                 */
                NV2A_UNIMPLEMENTED("NV_PGRAPH_ZOFFSETFACTOR only partially implemented for w-buffering");
            }
        }

        values->depthFactor[0] = zfactor;
    }

    if (locs[PshUniform_surfaceScale] != -1) {
        unsigned int wscale = 1, hscale = 1;
        pgraph_apply_anti_aliasing_factor(pg, &wscale, &hscale);
        pgraph_apply_scaling_factor(pg, &wscale, &hscale);
        values->surfaceScale[0][0] = wscale;
        values->surfaceScale[0][1] = hscale;
    }

    unsigned int max_gl_width = pg->surface_binding_dim.width;
    unsigned int max_gl_height = pg->surface_binding_dim.height;
    pgraph_apply_scaling_factor(pg, &max_gl_width, &max_gl_height);

    for (int i = 0; i < 8; i++) {
        uint32_t x = pgraph_reg_r(pg, NV_PGRAPH_WINDOWCLIPX0 + i * 4);
        unsigned int x_min = GET_MASK(x, NV_PGRAPH_WINDOWCLIPX0_XMIN);
        unsigned int x_max = GET_MASK(x, NV_PGRAPH_WINDOWCLIPX0_XMAX) + 1;

        uint32_t y = pgraph_reg_r(pg, NV_PGRAPH_WINDOWCLIPY0 + i * 4);
        unsigned int y_min = GET_MASK(y, NV_PGRAPH_WINDOWCLIPY0_YMIN);
        unsigned int y_max = GET_MASK(y, NV_PGRAPH_WINDOWCLIPY0_YMAX) + 1;

        pgraph_apply_anti_aliasing_factor(pg, &x_min, &y_min);
        pgraph_apply_anti_aliasing_factor(pg, &x_max, &y_max);

        pgraph_apply_scaling_factor(pg, &x_min, &y_min);
        pgraph_apply_scaling_factor(pg, &x_max, &y_max);

        values->clipRegion[i][0] = x_min;
        values->clipRegion[i][1] = y_min;
        values->clipRegion[i][2] = x_max;
        values->clipRegion[i][3] = y_max;
    }
}
