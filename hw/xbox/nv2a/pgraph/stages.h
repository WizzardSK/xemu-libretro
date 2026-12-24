/*
 * Host CPU time of the GPU thread by stage, for Profiler (F10) with
 * Debug > Profiler: PFIFO/PGRAPH on (NNshi): where the thread that reads the
 * pushbuffer and drives the renderer spends a frame, measured rather than
 * sampled. Each stage counts its own time; a stage started inside another
 * (a pipeline build inside a draw inside a method) is taken out of the
 * outer one's. Only the draw method is timed as a method: a timer around
 * each of the others cost more than most of them (NNshi).
 *
 * Only the GPU thread counts; off, a stage costs one load and a branch.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_XBOX_NV2A_PGRAPH_STAGES_H
#define HW_XBOX_NV2A_PGRAPH_STAGES_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define NV2A_STAGES_XMAC \
    _X(IDLE, "pfifo: waiting for the guest to push work") \
    _X(PUSHER, "pfifo: the pushbuffer and every method but the draw") \
    _X(PGRAPH_LOCK, "pfifo: waiting for pgraph.lock") \
    _X(PENDING, "pgraph: pending work between commands (flips, syncs)") \
    _X(REPORTS, "pgraph: pending reports") \
    _X(METHOD, "pgraph: the draw method NV097_SET_BEGIN_END (outside the stages below)") \
    _X(DRAW_BEGIN, "draw: begin (surfaces, state at BEGIN)") \
    _X(DRAW_END, "draw: end (outside the flush)") \
    _X(FLUSH, "draw: flush (outside the stages below)") \
    _X(VTX_ATTR, "draw: vertex attribute setup") \
    _X(VTX_UPLOAD, "draw: vertex uploads (RAM sync, remap, inline copies)") \
    _X(PRE_DRAW, "draw: pre-draw (reclaim, layouts, framebuffer)") \
    _X(TEXTURES, "draw: texture binds and uploads") \
    _X(SHADERS, "draw: shader lookup and bind") \
    _X(UNIFORMS, "draw: shader constants (outside the two below)") \
    _X(UNIFORMS_VSH, "draw: vertex shader constants") \
    _X(UNIFORMS_PSH, "draw: pixel shader constants") \
    _X(STATE_CHECK, "draw: pipeline state check") \
    _X(PIPELINE, "draw: pipeline lookup and build") \
    _X(DESCRIPTORS, "draw: descriptor sets") \
    _X(RECORD, "draw: recording Vulkan commands (begin_draw, end_draw)") \
    _X(FINISH, "vk: finish (submit, waits for the host GPU)") \
    _X(SURFACE, "vk: surface update (downloads, uploads, binds)") \
    _X(CLEAR, "vk: surface clear")

enum {
#define _X(n, d) NV2A_STAGE_##n,
    NV2A_STAGES_XMAC
#undef _X
    NV2A_STAGE__COUNT
};

/* set by the core while the profiler runs with Profiler: PFIFO/PGRAPH */
extern bool nv2a_stages_on;
/* the GPU thread marks itself once */
extern __thread bool nv2a_stages_thread;

void nv2a_stage_push_slow(int stage);
void nv2a_stage_pop_slow(void);
void nv2a_stage_method_slow(uint32_t subchannel_class, uint32_t method,
                            int64_t ticks);
int64_t nv2a_stage_ticks(void);

static inline bool nv2a_stages_active(void)
{
    return nv2a_stages_thread &&
           __atomic_load_n(&nv2a_stages_on, __ATOMIC_RELAXED);
}

/* A stage on the GPU thread: push at its start, pop at every way out.
 * Returns whether it was pushed, for the matching pop. */
static inline bool nv2a_stage_push(int stage)
{
    if (!nv2a_stages_active()) {
        return false;
    }
    nv2a_stage_push_slow(stage);
    return true;
}

static inline void nv2a_stage_pop(bool pushed)
{
    if (pushed) {
        nv2a_stage_pop_slow();
    }
}

/* The profiler came on / went off; the dump appends to the profile file */
void nv2a_stages_reset(void);
void nv2a_stages_dump(FILE *f, double seconds, int64_t flips);

#endif
