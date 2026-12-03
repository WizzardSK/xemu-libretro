/*
 * Patch Debug (NNshi): skipping one full-screen pass at a time (ghosting,
 * glow and other passes over the whole frame) to find the one to patch out
 * of default.xbe, and the game code that issues it.
 *
 * A candidate is a draw of at most 6 vertices whose texture is a color
 * render target (or the copy the renderer takes of one) at least as large as
 * the target the draw goes to. Candidates are numbered in the order the frame
 * draws them; the one the core option names is not drawn.
 *
 * Where it comes from: the game calls a D3D function, which writes the draw
 * into the pushbuffer, and the GPU reads it later. While a pass is chosen,
 * the pushbuffer's pages are watched for a few frames every 2 seconds
 * (BP_XEMU_TRACE: reported, never stopped): every CPU write into them
 * records the writing instruction and the code addresses on its stack. When
 * the GPU reaches the skipped draw's END, the record of that pushbuffer word
 * tells who wrote it. The pushbuffer is written through the kernel's
 * contiguous mapping, 0x80000000 + its physical address
 * (MmAllocateContiguousMemory).
 */

#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/atomic.h"
#include "qemu/cutils.h"
#include "hw/core/cpu.h"
#include "exec/cpu-common.h"
#include "exec/watchpoint.h"
#include "cpu.h"
#include "nv2a_int.h"
#include "debug.h"

int nv2a_dro_skip; /* the core option (ui/libretro.c) */

#define CONTIG_BASE 0x80000000u
#define DRO_RET 12          /* code addresses kept per write */
#define DRO_STACK 128       /* dwords of stack scanned for them */
#define DRO_MAX_RANGE (16 * 1024 * 1024)
#define DRO_WARMUP 30       /* frames that learn the pushbuffer's range */
#define DRO_ARMED 3         /* frames watched */
#define DRO_PAUSE 120       /* frames between two watches */

typedef struct DroWrite {
    uint32_t gen;
    uint32_t pc;
    uint32_t ret[DRO_RET];
    uint8_t nret;
} DroWrite;

/* the pushbuffer words' writers, one per dword of [tab_lo, tab_lo + 4 *
 * tab_n), valid when gen matches the watch's */
static DroWrite *tab;
static uint32_t tab_lo, tab_n, tab_gen;

/* the XBE's executable sections and its certificate, read when a watch
 * starts (vCPU thread), used by the PFIFO thread after the watch */
typedef struct DroSection {
    uint32_t va, vsize, raw, rsize;
    char name[12];
} DroSection;
static DroSection sec[32];
static int nsec;
static uint32_t title_id, title_version;

/* the range of pushbuffer words the GPU read END from */
static uint32_t seen_lo = UINT32_MAX, seen_hi;

static CPUWatchpoint *wp;          /* vCPU thread */
static bool armed;                 /* PFIFO thread from here on */
static int frames;
static unsigned cand, last_cand;   /* candidates this frame, last frame */
static int skip_now;               /* the option as this frame took it */
static bool found;                 /* found_w is the chosen pass's */
static uint32_t found_gen;         /* the watch that found it */
static DroWrite found_w;
static unsigned found_verts;
static uint32_t found_tex, found_tw, found_th, found_cw, found_ch;

/* the status, for the main thread */
static QemuMutex lock;
static char status_line[200], status_detail[1500];
static bool status_changed;

static void lock_once(void)
{
    static gsize once;
    if (g_once_init_enter(&once)) {
        qemu_mutex_init(&lock);
        g_once_init_leave(&once, 1);
    }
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

/* the XDK's library sections; anything else executable is the game's */
static bool library_section(const DroSection *s)
{
    static const char *const libs[] = {
        "D3D", "D3DX", "XGRPH", "DSOUND", "XACTENG", "XPP", "XONLINE",
        "XNET", "WMADEC", "XMV", "XID", "XVOICE",
    };
    for (int i = 0; i < (int)ARRAY_SIZE(libs); i++) {
        if (!strncmp(s->name, libs[i], strlen(libs[i]))) {
            return true;
        }
    }
    return false;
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
                if (section_of(stack[i])) {
                    last_ret[last_nret++] = stack[i];
                }
            }
        }
        last_pc = pc;
        last_esp = esp;
        last_gen = tab_gen;
    }

    for (vaddr a = addr & ~(vaddr)3; a < addr + len; a += 4) {
        uint32_t off = (uint32_t)a - CONTIG_BASE;
        if (off < tab_lo || (off - tab_lo) / 4 >= tab_n) {
            continue;
        }
        DroWrite *e = &t[(off - tab_lo) / 4];
        e->pc = pc;
        e->nret = last_nret;
        memcpy(e->ret, last_ret, sizeof(e->ret));
        e->gen = tab_gen;
    }
}

static void read_xbe(CPUState *cs)
{
    uint32_t hdr[0x178 / 4];
    nsec = 0;
    title_id = title_version = 0;
    if (cpu_memory_rw_debug(cs, 0x10000, hdr, sizeof(hdr), false) ||
        hdr[0] != 0x48454258) { /* XBEH */
        return;
    }
    uint32_t cert = hdr[0x118 / 4];
    cpu_memory_rw_debug(cs, cert + 0x08, &title_id, 4, false);
    cpu_memory_rw_debug(cs, cert + 0xac, &title_version, 4, false);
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
    read_xbe(cs);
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

/* A code address on the stack is a return address if the bytes before it
 * are a call (E8 rel32, FF /2 in its common forms); its target for E8 */
static bool after_call(uint32_t r, uint32_t *target)
{
    CPUState *cs = qemu_get_cpu(0);
    uint8_t b[7];
    *target = 0;
    if (!cs || cpu_memory_rw_debug(cs, r - 7, b, sizeof(b), false)) {
        return false;
    }
    if (b[2] == 0xe8) {
        int32_t rel;
        memcpy(&rel, &b[3], 4);
        *target = r + rel;
        return true;
    }
    return (b[1] == 0xff && (b[2] == 0x15 || (b[2] & 0xf8) == 0x90)) ||
           (b[4] == 0xff && (b[5] & 0xf8) == 0x50) ||
           (b[5] == 0xff && ((b[6] & 0xf8) == 0xd0 || (b[6] & 0xf8) == 0x10));
}

static int put_addr(char *buf, size_t len, uint32_t a)
{
    const DroSection *s = section_of(a);
    if (s && a - s->va < s->rsize) {
        return snprintf(buf, len, "%08x (%s, default.xbe offset %08x)", a,
                        s->name, s->raw + (a - s->va));
    }
    return snprintf(buf, len, "%08x (%s)", a, s ? s->name : "?");
}

/* PFIFO thread, at a flip: the status from what the frame found */
static void make_status(void)
{
    char line[sizeof(status_line)], detail[sizeof(status_detail)];
    size_t n = 0;
    line[0] = detail[0] = 0;

    if (skip_now <= 0) {
        return;
    }
    if (!found) {
        snprintf(line, sizeof(line), "Patch Debug: pass %d of %u skipped%s",
                 skip_now, last_cand,
                 (int)last_cand < skip_now ? " (this frame has fewer)" :
                 armed || frames < DRO_WARMUP ? "" : ", looking for its code");
    } else {
        /* the game's call: the innermost return address after a call in a
         * section that is not an XDK library */
        int game = -1;
        uint32_t target;
        for (int i = 0; i < found_w.nret; i++) {
            const DroSection *s = section_of(found_w.ret[i]);
            if (s && !library_section(s) && after_call(found_w.ret[i], &target)) {
                game = i;
                break;
            }
        }
        char where[96] = "not found";
        if (game >= 0) {
            /* the call instruction itself: 5 bytes before for E8 */
            uint32_t r = found_w.ret[game];
            after_call(r, &target);
            put_addr(where, sizeof(where), target ? r - 5 : r);
        }
        snprintf(line, sizeof(line),
                 "Patch Debug: pass %d of %u skipped | title %08X version "
                 "%08X | game call %s",
                 skip_now, last_cand, title_id, title_version, where);

        n += snprintf(detail + n, sizeof(detail) - n,
                      "[xemu] Patch Debug: pass %d of %u: %u vertices, "
                      "texture %08x %ux%u (a render target), target %ux%u; "
                      "title %08X version %08X\n[xemu]   written at ",
                      skip_now, last_cand, found_verts, found_tex, found_tw,
                      found_th, found_cw, found_ch, title_id, title_version);
        n += put_addr(detail + n, sizeof(detail) - n, found_w.pc);
        for (int i = 0; i < found_w.nret && n < sizeof(detail) - 1; i++) {
            if (!after_call(found_w.ret[i], &target)) {
                continue; /* a code address, not after a call */
            }
            n += snprintf(detail + n, sizeof(detail) - n,
                          "\n[xemu]   returns to ");
            n += put_addr(detail + n, sizeof(detail) - n, found_w.ret[i]);
            if (target && n < sizeof(detail) - 1) {
                n += snprintf(detail + n, sizeof(detail) - n,
                              ", after a call of %08x", target);
            }
        }
        if (n < sizeof(detail) - 1) {
            snprintf(detail + n, sizeof(detail) - n, "\n");
        }
    }

    lock_once();
    qemu_mutex_lock(&lock);
    if (strcmp(line, status_line)) {
        pstrcpy(status_line, sizeof(status_line), line);
        status_changed = true;
    }
    if (detail[0] && strcmp(detail, status_detail)) {
        pstrcpy(status_detail, sizeof(status_detail), detail);
        status_changed = true;
    }
    qemu_mutex_unlock(&lock);
}

bool nv2a_dro_status(char *line, size_t line_len, char *detail,
                     size_t detail_len)
{
    lock_once();
    qemu_mutex_lock(&lock);
    bool changed = status_changed;
    status_changed = false;
    pstrcpy(line, line_len, status_line);
    pstrcpy(detail, detail_len, status_detail);
    qemu_mutex_unlock(&lock);
    return changed;
}

/* PFIFO thread, at each flip */
void nv2a_dro_flip(void)
{
    CPUState *cs = qemu_get_cpu(0);
    const int skip = qatomic_read(&nv2a_dro_skip);

    last_cand = cand;
    cand = 0;
    if (skip != skip_now) {
        /* another pass chosen: what was found was for the last one */
        found = false;
        skip_now = skip;
        lock_once();
        qemu_mutex_lock(&lock);
        status_line[0] = status_detail[0] = 0;
        status_changed = true;
        qemu_mutex_unlock(&lock);
    }
    if (!cs) {
        return;
    }
    if (skip <= 0) {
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
    /* watched again and again: a scene change can make another draw the
     * pass of that number */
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
    } else if (armed && (found_gen == tab_gen || frames >= DRO_ARMED)) {
        armed = false;
        frames = DRO_WARMUP - DRO_PAUSE;
        async_run_on_cpu(cs, disarm_on_cpu, RUN_ON_CPU_NULL);
    }
    make_status();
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

/* PFIFO thread: a draw's END, its word at `word` in the pushbuffer, before
 * the renderer draws it. True: the draw is the pass chosen, not drawn. */
bool nv2a_dro_draw(NV2AState *d, const uint32_t *word)
{
    if (qatomic_read(&nv2a_dro_skip) <= 0 ||
        d->pgraph.renderer->type != CONFIG_DISPLAY_RENDERER_VULKAN) {
        return false;
    }
    PGRAPHState *pg = &d->pgraph;

    bool in_ram = false;
    uint32_t phys = 0;
    if (word && (const uint8_t *)word >= d->vram_ptr &&
        (uint64_t)((const uint8_t *)word - d->vram_ptr) <
            memory_region_size(d->vram)) {
        in_ram = true;
        phys = (const uint8_t *)word - d->vram_ptr;
        if (!armed) {
            seen_lo = MIN(seen_lo, phys);
            seen_hi = MAX(seen_hi, phys);
        }
    }

    const unsigned verts = vertex_count(pg);
    if (!verts || verts > 6) {
        return false;
    }
    const unsigned cw = pg->surface_shape.clip_width;
    const unsigned ch = pg->surface_shape.clip_height;
    uint32_t tex = 0;
    unsigned tw = 0, th = 0;
    bool reads_target = false;
    for (int i = 0; i < NV2A_MAX_TEXTURES && !reads_target; i++) {
        reads_target = pgraph_is_texture_enabled(pg, i) &&
                       pgraph_vk_dro_texture_target(d, i, &tex, &tw, &th) &&
                       tw >= cw && th >= ch;
    }
    if (!reads_target) {
        return false;
    }

    if ((int)++cand != skip_now) {
        return false;
    }

    if (armed && in_ram && found_gen != tab_gen) {
        const uint32_t i = (phys - tab_lo) / 4;
        DroWrite *t = qatomic_read(&tab);
        if (t && phys >= tab_lo && i < tab_n && t[i].gen == tab_gen) {
            found = true;
            found_gen = tab_gen;
            found_w = t[i];
            found_verts = verts;
            found_tex = tex;
            found_tw = tw;
            found_th = th;
            found_cw = cw;
            found_ch = ch;
        }
    }
    return true;
}
