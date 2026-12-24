/*
 * Host CPU time of the GPU thread by stage (stages.h), for Profiler (F10).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "stages.h"

#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif

bool nv2a_stages_on;
__thread bool nv2a_stages_thread;

/* A cheap clock: the TSC, the ARM virtual counter, else the monotonic
 * clock; converted with the ratio measured over the run. */
int64_t nv2a_stage_ticks(void)
{
#if defined(__x86_64__) || defined(__i386__)
    return (int64_t)__rdtsc();
#elif defined(__aarch64__)
    uint64_t v;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
    return (int64_t)v;
#else
    return get_clock();
#endif
}

#define STACK_MAX 32

static const char *const stage_names[NV2A_STAGE__COUNT] = {
#define _X(n, d) d,
    NV2A_STAGES_XMAC
#undef _X
};

static int64_t stage_self[NV2A_STAGE__COUNT];
static int64_t stage_incl[NV2A_STAGE__COUNT];
static uint64_t stage_calls[NV2A_STAGE__COUNT];
uint64_t nv2a_counts[NV2A_COUNT__COUNT];
static int64_t stage_max[NV2A_STAGE__COUNT];

static int stack_stage[STACK_MAX];
static int64_t stack_start[STACK_MAX];
static int depth, lost;
static int64_t mark;

/* Methods, whole (their stages included): Kelvin (0x97) apart, every other
 * class together, by method offset / 4 */
#define METHODS 0x800
typedef struct MethodStat {
    int64_t ticks;
    uint64_t calls;
    uint32_t cls;
} MethodStat;
static MethodStat kelvin[METHODS], other[METHODS];

static int64_t run_ticks0, run_ns0;

void nv2a_stage_push_slow(int stage)
{
    const int64_t now = nv2a_stage_ticks();

    if (depth >= STACK_MAX) {
        lost++;
        return;
    }
    if (depth > 0) {
        stage_self[stack_stage[depth - 1]] += now - mark;
    }
    stack_stage[depth] = stage;
    stack_start[depth] = now;
    depth++;
    mark = now;
    stage_calls[stage]++;
}

void nv2a_stage_pop_slow(void)
{
    const int64_t now = nv2a_stage_ticks();

    if (lost) {
        lost--;
        return;
    }
    if (depth <= 0) {
        return;
    }
    depth--;
    const int s = stack_stage[depth];
    const int64_t whole = now - stack_start[depth];
    stage_self[s] += now - mark;
    stage_incl[s] += whole;
    if (whole > stage_max[s]) {
        stage_max[s] = whole;
    }
    mark = now;
}

void nv2a_stage_method_slow(uint32_t cls, uint32_t method, int64_t ticks)
{
    MethodStat *m = (cls == 0x97 ? kelvin : other) + ((method >> 2) % METHODS);
    m->ticks += ticks;
    m->calls++;
    m->cls = cls;
}

void nv2a_stages_reset(void)
{
    memset(nv2a_counts, 0, sizeof(nv2a_counts));
    memset(stage_self, 0, sizeof(stage_self));
    memset(stage_incl, 0, sizeof(stage_incl));
    memset(stage_calls, 0, sizeof(stage_calls));
    memset(stage_max, 0, sizeof(stage_max));
    memset(kelvin, 0, sizeof(kelvin));
    memset(other, 0, sizeof(other));
    run_ticks0 = nv2a_stage_ticks();
    run_ns0 = get_clock();
}

typedef struct MethodRow {
    const MethodStat *m;
    uint32_t method;
} MethodRow;

static int method_cmp(const void *a, const void *b)
{
    const int64_t x = ((const MethodRow *)a)->m->ticks;
    const int64_t y = ((const MethodRow *)b)->m->ticks;
    return x < y ? 1 : x > y ? -1 : 0;
}

void nv2a_stages_dump(FILE *f, double seconds, int64_t flips)
{
    const int64_t ticks = nv2a_stage_ticks() - run_ticks0;
    const int64_t ns = get_clock() - run_ns0;
    if (!f || ticks <= 0 || ns <= 0) {
        return;
    }
    /* ms per tick, and per frame */
    const double ms = (double)ns / ticks / 1e6;
    const double per = flips > 0 ? 1.0 / flips : 0.0;
    int64_t all = 0;
    for (int i = 0; i < NV2A_STAGE__COUNT; i++) {
        all += stage_self[i];
    }

    fprintf(f, "# pgraph stages: GPU thread host CPU time over %.1f s, "
            "%" PRId64 " guest frames (ms/frame self, %% of the run, "
            "ms/frame with nested stages, calls/frame, longest ms)\n",
            seconds, flips);
    for (int i = 0; i < NV2A_STAGE__COUNT; i++) {
        if (!stage_calls[i]) {
            continue;
        }
        fprintf(f, "stage %-12s %8.3f %5.1f%% %8.3f %9.1f %8.3f  %s\n",
                (const char *[]){
#define _X(n, d) #n,
                    NV2A_STAGES_XMAC
#undef _X
                }[i],
                stage_self[i] * ms * per, 100.0 * stage_self[i] / ticks,
                stage_incl[i] * ms * per, stage_calls[i] * per,
                stage_max[i] * ms, stage_names[i]);
    }
    fprintf(f, "stage %-12s %8.3f %5.1f%%  (the thread outside any stage)\n",
            "UNTRACKED", (ticks - all) * ms * per,
            100.0 * (ticks - all) / ticks);
    fprintf(f, "# pgraph counts per guest frame\n");
    for (int i = 0; i < NV2A_COUNT__COUNT; i++) {
        fprintf(f, "count %-14s %10.1f  %s\n",
                (const char *[]){
#define _X(n, d) #n,
                    NV2A_COUNTS_XMAC
#undef _X
                }[i],
                nv2a_counts[i] * per,
                (const char *[]){
#define _X(n, d) d,
                    NV2A_COUNTS_XMAC
#undef _X
                }[i]);
    }

    MethodRow rows[2 * METHODS];
    int n = 0;
    for (int i = 0; i < METHODS; i++) {
        if (kelvin[i].calls) {
            rows[n++] = (MethodRow){ &kelvin[i], (uint32_t)i << 2 };
        }
        if (other[i].calls) {
            rows[n++] = (MethodRow){ &other[i], (uint32_t)i << 2 };
        }
    }
    qsort(rows, n, sizeof(rows[0]), method_cmp);
    fprintf(f, "# pgraph draw method, whole (class method "
            "ms/frame calls/frame us/call)\n");
    for (int i = 0; i < n && i < 60; i++) {
        const MethodStat *m = rows[i].m;
        fprintf(f, "method 0x%02x 0x%04x %8.3f %9.1f %7.3f\n", m->cls,
                rows[i].method, m->ticks * ms * per, m->calls * per,
                m->ticks * ms * 1000.0 / m->calls);
    }
}
