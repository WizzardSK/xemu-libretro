/*
 * Patch Debug (NNshi): skipping one full-screen pass at a time (ghosting,
 * glow and other passes over the whole frame) to find the one to patch out
 * of default.xbe, the game code that issues it, and a patch for it.
 *
 * A pass is a draw of at most 6 vertices with a texture at least as large
 * as the target it draws into, or a 2D image blit of at least 256x192.
 * Passes are told apart by their state (vertex count, primitive, texture
 * size and format, blend, depth, combiner; a blit's size and place), not by
 * the addresses, which change from frame to frame with the game's buffers;
 * each state gets a number when it is first seen, and keeps it for the rest
 * of the run. The pass the core option names is not drawn.
 *
 * Where it comes from: the game calls a D3D function, which writes the draw
 * into the pushbuffer, and the GPU reads it later. While a pass is chosen,
 * the pushbuffer's pages are watched for a few frames every 2 seconds
 * (BP_XEMU_TRACE: reported, never stopped): every CPU write into them
 * records the writing instruction and the code addresses on its stack. When
 * the GPU reaches the skipped draw's END, the record of that pushbuffer word
 * tells who wrote it. The other draws of the watch tell, for each call on
 * that chain, how many draws a frame go through it: a call only the pass
 * goes through is the one to patch. The pushbuffer is written through the
 * kernel's contiguous mapping, 0x80000000 + its physical address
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
#define DRO_ARMED 4         /* frames watched */
#define DRO_PAUSE 120       /* frames between two watches */
#define DRO_PASSES 60       /* pass states numbered (the option's values) */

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

/* the XBE, read when a watch starts (vCPU thread) and used by the PFIFO
 * thread after it: executable sections, title ID, version, region, name */
typedef struct DroSection {
    uint32_t va, vsize, raw, rsize;
    char name[12];
} DroSection;
static DroSection sec[32];
static int nsec;
static uint32_t title_id, title_version, title_region;
static char title_name[41];

/* the range of pushbuffer words the GPU read END from */
static uint32_t seen_lo = UINT32_MAX, seen_hi;

static CPUWatchpoint *wp;          /* vCPU thread */
static bool armed;                 /* PFIFO thread from here on */
static int frames;

/* the pass states, numbered from 1 in the order first seen */
typedef struct DroPass {
    uint32_t key[12];
} DroPass;
static DroPass passes[DRO_PASSES];
static int npass;
static int skip_now;               /* the option as this frame took it */

/* the chosen pass's writer, from the last watch that found it */
static bool found;
static uint32_t found_gen;
int nv2a_dro_count;                /* passes numbered, for the screen */
static DroWrite found_w;
/* draws of that watch, after the frame that found it, through each of
 * found_w.ret, and the frames they were counted over */
static unsigned uses[DRO_RET], use_frames;
static bool counting;

/* the chosen pass's .jmp line, for the main thread (Alt+F10) */
static QemuMutex lock;
static char patch_rec[64];
static int patch_pass;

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
    title_id = title_version = title_region = 0;
    title_name[0] = 0;
    if (cpu_memory_rw_debug(cs, 0x10000, hdr, sizeof(hdr), false) ||
        hdr[0] != 0x48454258) { /* XBEH */
        return;
    }
    uint32_t cert = hdr[0x118 / 4];
    uint16_t name[40];
    cpu_memory_rw_debug(cs, cert + 0x08, &title_id, 4, false);
    cpu_memory_rw_debug(cs, cert + 0xa0, &title_region, 4, false);
    cpu_memory_rw_debug(cs, cert + 0xac, &title_version, 4, false);
    if (!cpu_memory_rw_debug(cs, cert + 0x0c, name, sizeof(name), false)) {
        int k = 0;
        for (; k < 40 && name[k]; k++) {
            title_name[k] = name[k] >= 32 && name[k] < 127 ? name[k] : '_';
        }
        title_name[k] = 0;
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

static bool read_code(uint32_t va, void *buf, size_t len)
{
    CPUState *cs = qemu_get_cpu(0);
    return cs && !cpu_memory_rw_debug(cs, va, buf, len, false);
}

/* A code address on the stack is a return address if the bytes before it
 * are a call: E8 rel32 (its target in *target), or FF /2 in its common
 * forms (*target 0) */
static bool after_call(uint32_t r, uint32_t *target)
{
    uint8_t b[7];
    *target = 0;
    if (!read_code(r - 7, b, sizeof(b))) {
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

/* How many bytes of arguments a function pops on return (stdcall: RET n),
 * 0 when it leaves them to the caller (RET), -1 when no return is found:
 * the first RET in its first 4 KiB that follows a POP or LEAVE. */
static int callee_pops(uint32_t f)
{
    uint8_t code[4096];
    if (!read_code(f, code, sizeof(code))) {
        return -1;
    }
    for (int i = 1; i + 2 < (int)sizeof(code); i++) {
        const uint8_t p = code[i - 1];
        const bool epilogue = p == 0xc9 || p == 0x5b || p == 0x5d ||
                              p == 0x5e || p == 0x5f || p == 0x59;
        if (!epilogue) {
            continue;
        }
        if (code[i] == 0xc3) {
            return 0;
        }
        if (code[i] == 0xc2 && code[i + 2] == 0 && !(code[i + 1] & 3) &&
            code[i + 1] <= 0x40) {
            return code[i + 1];
        }
    }
    return -1;
}

/* The .jmp line that takes out the call before return address r (E8 to
 * target): the 5 bytes become ADD ESP,n (what the callee would have popped)
 * and NOPs. 0 when it cannot be made. */
static int patch_line(char *buf, size_t len, uint32_t r, uint32_t target,
                      int *pops)
{
    const DroSection *s = section_of(r - 5);
    *pops = target ? callee_pops(target) : -1;
    if (!s || r - 5 - s->va >= s->rsize || *pops < 0) {
        return 0;
    }
    const uint32_t off = s->raw + (r - 5 - s->va);
    if (*pops) {
        return snprintf(buf, len, "0x%08X:83C4%02X9090", off, *pops);
    }
    return snprintf(buf, len, "0x%08X:9090909090", off);
}

/* PFIFO thread, at a flip: the patch for the chosen pass, from what the
 * last watch found: the .jmp line that takes out the innermost call in the
 * game's code that only this pass goes through (once a frame), else the
 * innermost one in the game's code */
static void make_patch(void)
{
    char line[sizeof(patch_rec)] = "";
    if (skip_now > 0 && found) {
        int best = -1, first = -1;
        uint32_t target;
        for (int i = 0; i < found_w.nret; i++) {
            const DroSection *s = section_of(found_w.ret[i]);
            if (!s || library_section(s) || !after_call(found_w.ret[i], &target) ||
                !target) {
                continue;
            }
            if (first < 0) {
                first = i;
            }
            if (best < 0 && use_frames &&
                (uses[i] + use_frames / 2) / use_frames <= 1) {
                best = i;
            }
        }
        if (best < 0) {
            best = first;
        }
        int pops;
        if (best >= 0) {
            after_call(found_w.ret[best], &target);
            patch_line(line, sizeof(line), found_w.ret[best], target, &pops);
        }
    }
    lock_once();
    qemu_mutex_lock(&lock);
    pstrcpy(patch_rec, sizeof(patch_rec), line);
    patch_pass = skip_now;
    qemu_mutex_unlock(&lock);
}

bool nv2a_dro_patch(int *pass, char *line, size_t line_len, char *name,
                    size_t name_len, uint32_t *tid, uint32_t *version,
                    uint32_t *region)
{
    lock_once();
    qemu_mutex_lock(&lock);
    *pass = patch_pass;
    pstrcpy(line, line_len, patch_rec);
    pstrcpy(name, name_len, title_name);
    *tid = title_id;
    *version = title_version;
    *region = title_region;
    qemu_mutex_unlock(&lock);
    return line[0] != 0;
}

/* PFIFO thread, at each flip */
void nv2a_dro_flip(void)
{
    CPUState *cs = qemu_get_cpu(0);
    const int skip = qatomic_read(&nv2a_dro_skip);

    if (counting) {
        use_frames++;
    }
    if (skip != skip_now) {
        /* another pass chosen: what was found was for the last one */
        found = false;
        counting = false;
        skip_now = skip;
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
    /* watched again and again: the pass's code is confirmed, and found
     * again after a scene where it was not drawn */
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
        counting = false;
        frames = 0;
        async_run_on_cpu(cs, arm_on_cpu, RUN_ON_CPU_NULL);
    } else if (armed && frames >= DRO_ARMED) {
        armed = false;
        counting = false;
        frames = DRO_WARMUP - DRO_PAUSE;
        async_run_on_cpu(cs, disarm_on_cpu, RUN_ON_CPU_NULL);
    } else if (armed && found_gen == tab_gen && !counting && !use_frames) {
        /* the frame that found it is over: count the next ones' draws */
        counting = true;
    }
    make_patch();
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

/* PFIFO thread: a draw's END or a blit's SIZE seen, its word at `word` in
 * the pushbuffer: the pushbuffer range learnt, the watch's draws counted
 * through each call of the chosen pass's chain; the record of the word */
static const DroWrite *dro_word(NV2AState *d, const uint32_t *word)
{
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

    const DroWrite *rec = NULL;
    if (armed && in_ram && phys >= tab_lo) {
        const uint32_t i = (phys - tab_lo) / 4;
        DroWrite *t = qatomic_read(&tab);
        if (t && i < tab_n && t[i].gen == tab_gen) {
            rec = &t[i];
        }
    }
    if (rec && counting) {
        for (int k = 0; k < found_w.nret; k++) {
            for (int j = 0; j < rec->nret; j++) {
                if (rec->ret[j] == found_w.ret[k]) {
                    uses[k]++;
                    break;
                }
            }
        }
    }
    return rec;
}

/* A pass by its state: its number (first seen, kept for the run); true when
 * it is the chosen one, whose writer is then taken from rec */
static bool dro_pass(const uint32_t key[12], const DroWrite *rec)
{
    int num = 0;
    for (int i = 0; i < npass && !num; i++) {
        if (!memcmp(passes[i].key, key, sizeof(passes[i].key))) {
            num = i + 1;
        }
    }
    if (!num && npass < DRO_PASSES) {
        memcpy(passes[npass].key, key, sizeof(passes[npass].key));
        num = ++npass;
        qatomic_set(&nv2a_dro_count, npass);
    }
    if (!num || num != skip_now) {
        return false;
    }
    if (rec && found_gen != tab_gen) {
        found = true;
        found_gen = tab_gen;
        found_w = *rec;
        memset(uses, 0, sizeof(uses));
        use_frames = 0;
        counting = false;
    }
    return true;
}

/* PFIFO thread: a draw's END, its word at `word` in the pushbuffer, before
 * the renderer draws it. True: the draw is the pass chosen, not drawn. A pass
 * is a draw of at most 6 vertices with a texture at least as large as the
 * target it draws into (its clip, in pixels before antialiasing). */
bool nv2a_dro_draw(NV2AState *d, const uint32_t *word)
{
    if (qatomic_read(&nv2a_dro_skip) <= 0) {
        return false;
    }
    PGRAPHState *pg = &d->pgraph;
    const DroWrite *rec = dro_word(d, word);

    const unsigned verts = vertex_count(pg);
    if (!verts || verts > 6) {
        return false;
    }
    unsigned ax = 1, ay = 1;
    pgraph_apply_anti_aliasing_factor(pg, &ax, &ay);
    const unsigned cw = pg->surface_shape.clip_width / ax;
    const unsigned ch = pg->surface_shape.clip_height / ay;
    TextureShape ts = { 0 };
    int unit = -1;
    for (int i = 0; i < NV2A_MAX_TEXTURES && unit < 0; i++) {
        if (pgraph_is_texture_enabled(pg, i)) {
            ts = pgraph_get_texture_shape(pg, i);
            if (!ts.cubemap && ts.width >= cw && ts.height >= ch) {
                unit = i;
            }
        }
    }
    if (unit < 0) {
        return false;
    }

    const uint32_t key[12] = {
        verts, pg->primitive_mode, unit, ts.width << 16 | ts.height,
        ts.color_format, cw << 16 | ch,
        pgraph_reg_r(pg, NV_PGRAPH_BLEND),
        pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0),
        pgraph_reg_r(pg, NV_PGRAPH_COMBINECTL),
        pgraph_reg_r(pg, NV_PGRAPH_COMBINECOLORI0),
        pgraph_reg_r(pg, NV_PGRAPH_COMBINEALPHAI0),
        pgraph_reg_r(pg, NV_PGRAPH_COMBINESPECFOG0),
    };
    return dro_pass(key, rec);
}

/* PFIFO thread: a 2D image blit's SIZE (NV09F), its word at `word`, before
 * the renderer blits. True: the blit is the pass chosen, not done. A blit of
 * at least 256x192 is a pass (NNshi: Breakdown, Onimusha and R: Racing
 * Evolution copy their frame through one and lose the resolution scale). */
bool nv2a_dro_blit(NV2AState *d, const uint32_t *word)
{
    if (qatomic_read(&nv2a_dro_skip) <= 0) {
        return false;
    }
    const ImageBlitState *ib = &d->pgraph.image_blit;
    const DroWrite *rec = dro_word(d, word);
    if (ib->width < 256 || ib->height < 192) {
        return false;
    }
    const uint32_t key[12] = {
        0xb1170000, ib->width << 16 | ib->height, ib->operation,
        ib->in_x << 16 | ib->in_y, ib->out_x << 16 | ib->out_y,
    };
    return dro_pass(key, rec);
}
