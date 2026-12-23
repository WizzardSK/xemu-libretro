/*
 * Geforce NV2A PGRAPH GLSL Shader Generator
 *
 * Copyright (c) 2015 espes
 * Copyright (c) 2015 Jannik Vogel
 * Copyright (c) 2020-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#ifndef HW_XBOX_NV2A_PGRAPH_GLSL_GEOM_H
#define HW_XBOX_NV2A_PGRAPH_GLSL_GEOM_H

#include "common.h"
#include "hw/xbox/nv2a/pgraph/vsh_regs.h"

typedef struct {
    enum ShaderPrimitiveMode primitive_mode;
    enum ShaderPolygonMode polygon_front_mode;
    enum ShaderPolygonMode polygon_back_mode;
    bool smooth_shading;
    bool first_vertex_is_provoking;
    bool z_perspective;
    /* OpenGL only: the host cannot rasterize lines this wide, so the
     * geometry shader draws each segment as a rectangle. Lives in the
     * padding byte: the key keeps its size and every recorded seed. */
    bool wide_lines;
    int8_t tri_rot0;
    /* Half-Pixel Offset for this draw: GEOM_HP_ON (above 1x), with
     * GEOM_HP_ROT90 when the draw reads texture 0; 0 off. Takes the high
     * byte of the old short tri_rot0 (always 0), so the key keeps its size
     * and old seeds read as off. */
    uint8_t half_pixel;
    short tri_rot1;
} GeomState;

#define GEOM_HP_ON    1
#define GEOM_HP_ROT90 2 /* the rotation check, quarter turns straight */

typedef struct GenGeomGlslOptions {
    bool vulkan;
    bool locations;
    /* The device lacks shaderTessellationAndGeometryPointSize (Adreno's
     * driver): the shader leaves gl_PointSize alone, so points that polygon
     * mode POINT emits are one pixel. Off, the text is as before. */
    bool no_point_size;
} GenGeomGlslOptions;

void pgraph_glsl_set_geom_state(PGRAPHState *pg, GeomState *geom);
/* GeomState.half_pixel for the pending draw: the option and the render
 * target's scale, which change without the geometry registers changing
 * (shaders.c checks it) */
int pgraph_glsl_geom_half_pixel(PGRAPHState *pg);

bool pgraph_glsl_need_geom(const GeomState *state);

MString *pgraph_glsl_gen_geom(const GeomState *state, GenGeomGlslOptions opts);

#endif
