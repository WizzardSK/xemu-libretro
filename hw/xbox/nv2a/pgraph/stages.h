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
    _X(IDLE_FLIP, "pfifo: waiting for a flip's vblank") \
    _X(IDLE_REPORT, "pfifo: 1 ms waits while a report is pending") \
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

/* The switch first: on Windows a __thread variable is MinGW's emulated TLS,
 * a lock and pthread_getspecific per read, which every stage of every draw
 * paid with the stages off (2.3 % of the GPU thread's samples in PGR2) */
static inline bool nv2a_stages_active(void)
{
    return __atomic_load_n(&nv2a_stages_on, __ATOMIC_RELAXED) &&
           nv2a_stages_thread;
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

/* Counts per guest frame, beside the stages (only what a run must show to
 * explain a stage; an increment while the profiler is on) */
#define NV2A_COUNTS_XMAC \
    _X(VSH_APPLY, "vertex constants: draws") \
    _X(VSH_NO_SLOT, "vertex constants: module without a cache slot (all fields uploaded)") \
    _X(VSH_C_CLEAN, "vertex constants: c[] skipped, the module holds the current writes") \
    _X(VSH_C_WHOLE, "vertex constants: c[] compared whole") \
    _X(VSH_FIELD_CMP, "vertex constants: fields compared") \
    _X(VSH_FIELD_UP, "vertex constants: fields or rows uploaded") \
    _X(VSH_WRITES, "vertex constants: draws after constant writes") \
    _X(VSH_WRITTEN, "vertex constants: rows written between draws") \
    _X(VSH_LIVE_SKIP, "vertex constants: live fields skipped, nothing they read changed") \
    _X(VSH_ALL_SKIP, "vertex constants: draws with every section current (no field walked)") \
    _X(PSH_APPLY, "pixel constants: draws") \
    _X(PSH_GEN_SKIP, "pixel constants: skipped, no register they read was written") \
    _X(PSH_NO_SLOT, "pixel constants: module without a cache slot") \
    _X(PSH_FIELD_CMP, "pixel constants: fields compared") \
    _X(PSH_FIELD_UP, "pixel constants: fields uploaded") \
    _X(DRAW_SAME, "batching: draws with the previous draw's state (pipeline, shaders, textures, constants)") \
    _X(DRAW_NEW_PIPE, "batching: draws that bind another pipeline (or start a render pass)") \
    _X(DRAW_NEW_SHADER, "batching: draws with other shaders") \
    _X(DRAW_NEW_TEX, "batching: draws with other textures or samplers") \
    _X(DRAW_NEW_CONST, "batching: draws with other shader constants") \
    _X(RUN_1, "batching: draws in runs of 1 (a run: a draw and the ones after it with its state)") \
    _X(RUN_2_3, "batching: draws in runs of 2-3") \
    _X(RUN_4_15, "batching: draws in runs of 4-15") \
    _X(RUN_16, "batching: draws in runs of 16 or more")

enum {
#define _X(n, d) NV2A_COUNT_##n,
    NV2A_COUNTS_XMAC
#undef _X
    NV2A_COUNT__COUNT
};

extern uint64_t nv2a_counts[NV2A_COUNT__COUNT];

static inline void nv2a_count(int id, uint64_t n)
{
    if (nv2a_stages_active()) {
        nv2a_counts[id] += n;
    }
}

/* The profiler came on / went off; the dump appends to the profile file */
void nv2a_stages_reset(void);
void nv2a_stages_dump(FILE *f, double seconds, int64_t flips);

#endif
