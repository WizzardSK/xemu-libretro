/*
 * Profiler: Full-Screen Passes (NNshi): draws of a few vertices that read a
 * render target (ghosting, glow and other full-screen passes), each with the
 * game code that issued it, for patching a pass out of default.xbe.
 *
 * The game calls a D3D function, which writes the draw into the pushbuffer;
 * the GPU reads it later. While the profiler is on, the pushbuffer's pages
 * are watched now and then for a few frames (BP_XEMU_TRACE: reported, never
 * stopped): every CPU write into them records the writing instruction and
 * the return addresses on its stack. When the GPU then reaches a candidate
 * draw's END, the record of that pushbuffer word tells who wrote it.
 *
 * The pushbuffer is reached through the kernel's contiguous mapping,
 * 0x80000000 + its physical address (MmAllocateContiguousMemory).
 */

#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/atomic.h"
#include "hw/core/cpu.h"
#include "exec/cpu-common.h"
#include "exec/watchpoint.h"
#include "cpu.h"
#include "nv2a_int.h"
#include "debug.h"

bool nv2a_prof_passes_on;   /* the option (ui/libretro.c) */
bool nv2a_dro_running;      /* the profiler is on (ui/libretro.c) */

#define CONTIG_BASE 0x80000000u
#define DRO_RET 8           /* return addresses kept per write */
#define DRO_STACK 96        /* dwords of stack scanned for them */
#define DRO_MAX_RANGE (16 * 1024 * 1024)
#define DRO_WARMUP 60       /* frames that learn the pushbuffer's range */
#define DRO_ARMED 4         /* frames watched */
#define DRO_PAUSE 300       /* frames between two watches */

typedef struct DroWrite {
    uint32_t gen;
    uint32_t pc, esp;
    uint32_t ret[DRO_RET];
    uint8_t nret;
} DroWrite;

/* the pushbuffer words' writers, one per dword of [tab_lo, tab_lo + 4 *
 * tab_n), valid when gen matches the watch's */
static DroWrite *tab;
static uint32_t tab_lo, tab_n, tab_gen;

/* the XBE's executable sections, read when a watch starts */
typedef struct DroSection {
    uint32_t va, vsize, raw, rsize;
    char name[12];
} DroSection;
static DroSection sec[32];
static int nsec;

/* the range of pushbuffer words the GPU read END from, learnt between watches */
static uint32_t seen_lo = UINT32_MAX, seen_hi;

static CPUWatchpoint *wp;          /* vCPU thread */
static bool armed;                 /* PFIFO thread */
static int frames;

/* one line of the profile file per distinct pass */
typedef struct DroPass {
    uint64_t count;
    DroWrite w;
    bool known;
    unsigned verts, prim;
    uint32_t tex_addr, tex_wh, target, target_wh;
    bool shown, blend, ztest, zwrite;
    unsigned sfactor, dfactor;
    uint32_t blendcolor;
    int alpha;                     /* vertex color alpha 0..255, -1 unknown */
    bool alpha_same;
    float x0, x1, y0, y1;          /* positions, x0 > x1 when unknown */
    float u0, u1, v0, v1;          /* texture 0 coordinates */
} DroPass;
static DroPass passes[64];
static int npass;
static uint64_t cand_unknown;      /* candidates whose word had no writer */
static QemuMutex lock;

static void lock_once(void)
{
    static gsize once;
    if (g_once_init_enter(&once)) {
        qemu_mutex_init(&lock);
        g_once_init_leave(&once, 1);
    }
}

static bool in_exec(uint32_t a)
{
    for (int i = 0; i < nsec; i++) {
        if (a - sec[i].va < sec[i].vsize) {
            return true;
        }
    }
    return false;
}

static const DroSection *section_of(uint32_t a)
{
    for (int i = 0; i < nsec; i++) {
        if (a - sec[i].va < sec[i].vsize) {
            return &sec[i];
        }
    }
    return NULL;
}

/* vCPU thread, from cpu_check_watchpoint: a write into the pushbuffer */
static void dro_write(CPUState *cs, vaddr addr, vaddr len, uintptr_t ra)
{
    static uint32_t last_pc, last_esp, last_ret[DRO_RET];
    static uint8_t last_nret;
    static uint32_t last_gen;

    CPUX86State *env = cpu_env(cs);
    DroWrite *t = qatomic_read(&tab);
    if (!t) {
        return;
    }

    /* the writing instruction: the vCPU state is put back as it was, the
     * translation block goes on with its own (eip is relative with PCREL) */
    target_ulong eip = env->eip;
    int cc_op = env->cc_op;
    cpu_restore_state(cs, ra);
    uint32_t pc = env->eip + env->segs[R_CS].base;
    env->eip = eip;
    env->cc_op = cc_op;
    uint32_t esp = env->regs[R_ESP];

    /* a function writes many words in a row: the stack is scanned once */
    if (pc != last_pc || esp != last_esp || tab_gen != last_gen) {
        uint32_t stack[DRO_STACK];
        last_nret = 0;
        if (cpu_memory_rw_debug(cs, esp, stack, sizeof(stack), false) == 0) {
            for (int i = 0; i < DRO_STACK && last_nret < DRO_RET; i++) {
                if (in_exec(stack[i])) {
                    last_ret[last_nret++] = stack[i];
                }
            }
        }
        last_pc = pc;
        last_esp = esp;
        last_gen = tab_gen;
    }

    for (vaddr a = addr & ~(vaddr)3; a < addr + len; a += 4) {
        uint32_t i = ((uint32_t)a - CONTIG_BASE - tab_lo) / 4;
        if ((uint32_t)a - CONTIG_BASE < tab_lo || i >= tab_n) {
            continue;
        }
        DroWrite *e = &t[i];
        e->pc = pc;
        e->esp = esp;
        e->nret = last_nret;
        memcpy(e->ret, last_ret, sizeof(e->ret));
        e->gen = tab_gen;
    }
}

static void read_sections(CPUState *cs)
{
    uint32_t hdr[0x178 / 4];
    nsec = 0;
    if (cpu_memory_rw_debug(cs, 0x10000, hdr, sizeof(hdr), false) ||
        hdr[0] != 0x48454258) { /* XBEH */
        return;
    }
    uint32_t n = hdr[0x11c / 4], at = hdr[0x120 / 4];
    for (uint32_t i = 0; i < n && nsec < (int)ARRAY_SIZE(sec); i++) {
        uint32_t s[14];
        if (cpu_memory_rw_debug(cs, at + i * 56, s, sizeof(s), false)) {
            break;
        }
        if (!(s[0] & 4)) { /* not executable */
            continue;
        }
        DroSection *d = &sec[nsec++];
        d->va = s[1];
        d->vsize = s[2];
        d->raw = s[3];
        d->rsize = s[4];
        memset(d->name, 0, sizeof(d->name));
        cpu_memory_rw_debug(cs, s[5], d->name, sizeof(d->name) - 1, false);
        for (int k = 0; k < (int)sizeof(d->name); k++) {
            if (d->name[k] && (d->name[k] < 32 || d->name[k] > 126)) {
                d->name[k] = '?';
            }
        }
    }
}

static void arm_on_cpu(CPUState *cs, run_on_cpu_data data)
{
    if (wp) {
        return;
    }
    read_sections(cs);
    cpu_watchpoint_trace_hook = dro_write;
    cpu_watchpoint_insert(cs, CONTIG_BASE + tab_lo, tab_n * 4,
                          BP_MEM_WRITE | BP_XEMU_TRACE, &wp);
}

static void disarm_on_cpu(CPUState *cs, run_on_cpu_data data)
{
    if (wp) {
        cpu_watchpoint_remove_by_ref(cs, wp);
        wp = NULL;
    }
}

/* PFIFO thread, at each flip */
void nv2a_dro_flip(void)
{
    CPUState *cs = qemu_get_cpu(0);
    const bool on = qatomic_read(&nv2a_prof_passes_on) &&
                    qatomic_read(&nv2a_dro_running);
    if (!cs) {
        return;
    }
    if (!on) {
        if (armed) {
            armed = false;
            async_run_on_cpu(cs, disarm_on_cpu, RUN_ON_CPU_NULL);
        }
        frames = 0;
        seen_lo = UINT32_MAX;
        seen_hi = 0;
        return;
    }
    frames++;
    if (!armed && frames >= DRO_WARMUP && seen_hi > seen_lo) {
        uint32_t lo = seen_lo & ~0xfffu;
        uint32_t hi = MIN((seen_hi | 0xfffu) + 1, lo + DRO_MAX_RANGE);
        uint32_t n = (hi - lo) / 4;
        if (!tab || n > tab_n) {
            /* only between watches: the vCPU thread no longer writes it */
            DroWrite *old = qatomic_xchg(&tab, NULL);
            g_free(old);
            qatomic_set(&tab, g_new0(DroWrite, n));
        }
        tab_lo = lo;
        tab_n = n;
        tab_gen++;
        armed = true;
        frames = 0;
        async_run_on_cpu(cs, arm_on_cpu, RUN_ON_CPU_NULL);
    } else if (armed && frames >= DRO_ARMED) {
        armed = false;
        frames = DRO_WARMUP - DRO_PAUSE;
        async_run_on_cpu(cs, disarm_on_cpu, RUN_ON_CPU_NULL);
    }
}

static unsigned vertex_count(PGRAPHState *pg)
{
    if (pg->draw_arrays_length) {
        unsigned n = 0;
        for (unsigned i = 0; i < pg->draw_arrays_length; i++) {
            n += pg->draw_arrays_count[i];
        }
        return n;
    }
    if (pg->inline_elements_length) {
        return pg->inline_elements_length;
    }
    if (pg->inline_buffer_length) {
        return pg->inline_buffer_length;
    }
    if (pg->inline_array_length) {
        unsigned size = 0;
        for (int i = 0; i < NV2A_VERTEXSHADER_ATTRIBUTES; i++) {
            if (pg->vertex_attributes[i].count) {
                size += pgraph_inline_attr_size(&pg->vertex_attributes[i]);
            }
        }
        return size ? pg->inline_array_length * 4 / size : 0;
    }
    return 0;
}

/* an inline array's attribute (position 0, color 3, texture 0 is 9) */
static bool inline_attr(PGRAPHState *pg, int which, unsigned v, float out[4])
{
    unsigned off = 0, size = 0, at = 0;
    for (int i = 0; i < NV2A_VERTEXSHADER_ATTRIBUTES; i++) {
        VertexAttribute *a = &pg->vertex_attributes[i];
        if (!a->count) {
            continue;
        }
        if (i == which) {
            at = off;
        }
        off += pgraph_inline_attr_size(a);
    }
    size = off;
    VertexAttribute *a = &pg->vertex_attributes[which];
    if (!pg->inline_array_length || !a->count || !size ||
        (v + 1) * size > pg->inline_array_length * 4) {
        return false;
    }
    const uint8_t *p = (const uint8_t *)pg->inline_array + v * size + at;
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    switch (a->format) {
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_F:
        for (unsigned c = 0; c < a->count && c < 4; c++) {
            memcpy(&out[c], p + 4 * c, 4);
        }
        return true;
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_D3D: /* B G R A */
        out[0] = p[2];
        out[1] = p[1];
        out[2] = p[0];
        out[3] = p[3];
        return true;
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_OGL:
        for (unsigned c = 0; c < 4; c++) {
            out[c] = p[c];
        }
        return true;
    default:
        return false;
    }
}

/* PFIFO thread: a draw ended, its END word at `word` in the pushbuffer.
 * Called after the renderer drew it, before the inline buffers reset. */
void nv2a_dro_draw(NV2AState *d, const uint32_t *word)
{
    if (!qatomic_read(&nv2a_prof_passes_on) ||
        !qatomic_read(&nv2a_dro_running) || !word) {
        return;
    }
    PGRAPHState *pg = &d->pgraph;
    const uintptr_t off = (const uint8_t *)word - d->vram_ptr;
    if ((const uint8_t *)word < d->vram_ptr || off >= memory_region_size(d->vram)) {
        return;
    }
    const uint32_t phys = off;
    if (!armed) {
        seen_lo = MIN(seen_lo, phys);
        seen_hi = MAX(seen_hi, phys);
        return;
    }

    const unsigned verts = vertex_count(pg);
    int unit = -1;
    for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
        if (pg->dro_s2t[i] && pgraph_is_texture_enabled(pg, i)) {
            unit = i;
            break;
        }
    }
    if (!verts || verts > 6 || unit < 0) {
        return;
    }

    DroPass p = { 0 };
    p.verts = verts;
    p.prim = pg->primitive_mode;
    p.tex_addr = pg->dro_s2t_addr[unit];
    p.tex_wh = pg->dro_s2t_wh[unit];
    p.target = pg->dro_target_addr;
    p.target_wh = pg->dro_target_wh;
    p.shown = p.target && p.target == pg->display_fb_addr;
    const uint32_t blend = pgraph_reg_r(pg, NV_PGRAPH_BLEND);
    const uint32_t c0 = pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0);
    p.blend = blend & NV_PGRAPH_BLEND_EN;
    p.sfactor = GET_MASK(blend, NV_PGRAPH_BLEND_SFACTOR);
    p.dfactor = GET_MASK(blend, NV_PGRAPH_BLEND_DFACTOR);
    p.blendcolor = pgraph_reg_r(pg, NV_PGRAPH_BLENDCOLOR);
    p.ztest = c0 & NV_PGRAPH_CONTROL_0_ZENABLE;
    p.zwrite = c0 & NV_PGRAPH_CONTROL_0_ZWRITEENABLE;
    p.alpha = -1;
    p.x0 = p.u0 = 1;
    p.x1 = p.u1 = 0;
    float v[4];
    for (unsigned i = 0; i < verts; i++) {
        if (inline_attr(pg, NV2A_VERTEX_ATTR_POSITION, i, v)) {
            if (p.x0 > p.x1) {
                p.x0 = p.x1 = v[0];
                p.y0 = p.y1 = v[1];
            }
            p.x0 = MIN(p.x0, v[0]);
            p.x1 = MAX(p.x1, v[0]);
            p.y0 = MIN(p.y0, v[1]);
            p.y1 = MAX(p.y1, v[1]);
        }
        if (inline_attr(pg, NV2A_VERTEX_ATTR_TEXTURE0, i, v)) {
            if (p.u0 > p.u1) {
                p.u0 = p.u1 = v[0];
                p.v0 = p.v1 = v[1];
            }
            p.u0 = MIN(p.u0, v[0]);
            p.u1 = MAX(p.u1, v[0]);
            p.v0 = MIN(p.v0, v[1]);
            p.v1 = MAX(p.v1, v[1]);
        }
        if (inline_attr(pg, NV2A_VERTEX_ATTR_DIFFUSE, i, v)) {
            const int a = pg->vertex_attributes[NV2A_VERTEX_ATTR_DIFFUSE]
                                  .format == NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_F
                              ? (int)(v[3] * 255 + 0.5f)
                              : (int)v[3];
            if (p.alpha < 0) {
                p.alpha = a;
                p.alpha_same = true;
            } else if (a != p.alpha) {
                p.alpha_same = false;
            }
        }
    }

    const uint32_t i = (phys - tab_lo) / 4;
    DroWrite *t = qatomic_read(&tab);
    if (t && phys >= tab_lo && i < tab_n && t[i].gen == tab_gen) {
        p.w = t[i];
        p.known = true;
    }

    lock_once();
    qemu_mutex_lock(&lock);
    if (!p.known) {
        cand_unknown++;
        qemu_mutex_unlock(&lock);
        return;
    }
    for (int k = 0; k < npass; k++) {
        DroPass *e = &passes[k];
        if (e->w.pc == p.w.pc && e->w.nret == p.w.nret &&
            !memcmp(e->w.ret, p.w.ret, sizeof(p.w.ret)) &&
            e->verts == p.verts && e->tex_wh == p.tex_wh &&
            e->target_wh == p.target_wh) {
            e->count++;
            qemu_mutex_unlock(&lock);
            return;
        }
    }
    if (npass < (int)ARRAY_SIZE(passes)) {
        p.count = 1;
        passes[npass++] = p;
    }
    qemu_mutex_unlock(&lock);
}

void nv2a_dro_reset(void)
{
    lock_once();
    qemu_mutex_lock(&lock);
    npass = 0;
    cand_unknown = 0;
    qemu_mutex_unlock(&lock);
}

/* A return address is the instruction after a call: which call, if the
 * bytes before it are one (E8 rel32, FF /2 in its common forms) */
static const char *call_kind(CPUState *cs, uint32_t r, uint32_t *target)
{
    uint8_t b[7];
    *target = 0;
    if (cpu_memory_rw_debug(cs, r - 7, b, sizeof(b), false)) {
        return NULL;
    }
    if (b[2] == 0xe8) {
        int32_t rel;
        memcpy(&rel, &b[3], 4);
        *target = r + rel;
        return "call";
    }
    if (b[1] == 0xff && (b[2] == 0x15 || (b[2] & 0xf8) == 0x90)) {
        return "call indirect";
    }
    if (b[4] == 0xff && (b[5] & 0xf8) == 0x50) {
        return "call indirect";
    }
    if (b[5] == 0xff && ((b[6] & 0xf8) == 0xd0 || (b[6] & 0xf8) == 0x10)) {
        return "call indirect";
    }
    return NULL;
}

static void put_addr(FILE *f, const char *what, uint32_t a)
{
    const DroSection *s = section_of(a);
    fprintf(f, "  %s %08x", what, a);
    if (s) {
        fprintf(f, " in %s", s->name);
        if (a - s->va < s->rsize) {
            fprintf(f, ", default.xbe offset %08x", s->raw + (a - s->va));
        }
    }
}

void nv2a_dro_dump(FILE *f)
{
    static const char *const prims[] = {
        "end", "points", "lines", "line loop", "line strip", "triangles",
        "triangle strip", "triangle fan", "quads", "quad strip", "polygon",
    };
    if (!qatomic_read(&nv2a_prof_passes_on)) {
        return;
    }
    CPUState *cs = qemu_get_cpu(0);
    lock_once();
    qemu_mutex_lock(&lock);
    fprintf(f, "# full-screen passes: draws of at most 6 vertices that read a "
               "render target, one block per call site (count = draws seen "
               "while watched), with the instruction that wrote the draw into "
               "the pushbuffer and the calls on its stack, innermost first; "
               "only call sites in the game's own section (.text and the "
               "like, not D3D/D3DX/XGRPH) are the game's code%s\n",
            npass ? "" : ": none");
    for (int k = 0; k < npass; k++) {
        DroPass *p = &passes[k];
        fprintf(f, "pass %" PRIu64 "x: %u vertices, %s | texture %08x %ux%u "
                   "(a render target) | target %08x %ux%u%s | blend %s",
                p->count, p->verts,
                p->prim < ARRAY_SIZE(prims) ? prims[p->prim] : "?",
                p->tex_addr, p->tex_wh >> 16, p->tex_wh & 0xffff, p->target,
                p->target_wh >> 16, p->target_wh & 0xffff,
                p->shown ? " (the shown frame)" : "",
                p->blend ? "on" : "off");
        if (p->blend) {
            fprintf(f, " (src %u, dst %u, color %08x)", p->sfactor,
                    p->dfactor, p->blendcolor);
        }
        fprintf(f, " | depth test %s, write %s", p->ztest ? "on" : "off",
                p->zwrite ? "on" : "off");
        if (p->alpha >= 0) {
            fprintf(f, " | vertex alpha %d%s", p->alpha,
                    p->alpha_same ? "" : " (differs)");
        }
        if (p->x0 <= p->x1) {
            fprintf(f, " | positions %.1f..%.1f x %.1f..%.1f", p->x0, p->x1,
                    p->y0, p->y1);
        }
        if (p->u0 <= p->u1) {
            fprintf(f, " | texcoords %.4g..%.4g x %.4g..%.4g", p->u0, p->u1,
                    p->v0, p->v1);
        }
        fprintf(f, "\n");
        put_addr(f, "written at", p->w.pc);
        fprintf(f, "\n");
        for (int r = 0; r < p->w.nret; r++) {
            uint32_t target;
            const char *kind = cs ? call_kind(cs, p->w.ret[r], &target) : NULL;
            if (!kind) {
                continue; /* a code address on the stack, not after a call */
            }
            put_addr(f, "returns to", p->w.ret[r]);
            if (target) {
                fprintf(f, " (%s %08x)", kind, target);
            } else {
                fprintf(f, " (%s)", kind);
            }
            fprintf(f, "\n");
        }
    }
    if (cand_unknown) {
        fprintf(f, "# passes whose pushbuffer word had no recorded writer "
                   "(written before a watch began, or not through "
                   "0x80000000 + its address): %" PRIu64 "\n", cand_unknown);
    }
    qemu_mutex_unlock(&lock);
}
