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
 *
 * The Vblank strategy finds where the game's present interval is read (a
 * game that flips every second vblank, 30 fps): D3D's vblank interrupt, or
 * its Swap, compares the vblanks gone by with the interval (2), which the
 * game gave in D3DPRESENT_PARAMETERS or D3DRS_PRESENTATIONINTERVAL. Nothing
 * of it goes through the pushbuffer, so the XBE's image is watched for reads
 * instead, once, for a few frames: an instruction of its code that reads a
 * dword holding 2 about once a vblank or once a flip is a candidate. D3D
 * keeps its copy in the device object, which is allocated apart from the
 * XBE; it is watched too (d3d_device). The
 * candidate chosen gets the read replaced by the constant 1 in memory right
 * away (mov reg,[mem] by mov reg,1; cmp reg,[mem] by cmp reg,1), so whether
 * the game now flips every vblank shows at once, and Alt+F10 writes the
 * same bytes as a patch.
 *
 * Some D3D versions never read the interval from memory at all: Swap packs
 * it into the flip command's data in the pushbuffer, and D3D's handler of
 * that command takes it out with and reg,7, adds it to the vblank of the
 * last flip, and with bit 3 of the same data ("or immediate") flips at once
 * when that vblank has passed (Blade II, Midtown Madness 3, Black, NNshi).
 * Vblank finds that handler in D3D's code by its instructions and offers it
 * as its first candidate: and reg,1 and the flag cleared make interval 2
 * "the next vblank".
 *
 * The Tick Rate strategy is for a game that runs twice as fast once it
 * presents every vblank: its world advances by a fixed step a frame, one
 * constant of the XBE, 1/30 of a second (float or double), 33.3 ms, 30
 * frames a second that it divides by, or a step of 1.0 a frame followed by
 * the vblank interval 2 (From Software's games). The image is watched for reads of
 * those values by the game's own code, and each constant read at least
 * every other frame is a candidate; the chosen one is halved in memory
 * right away (60 for 30), and Alt+F10 writes the same bytes as a patch:
 * a .jmp of default.xbe when the constant still holds the file's bytes,
 * else a .mem, which the core puts in memory while the game runs (the
 * game set it itself while it started, from code or a computation, and
 * would overwrite a patch of the file: Midnight Club 3, NNshi).
 *
 * The Wait strategy is for a game that holds itself at 30 fps by waiting in
 * its own code: a Sleep loop until a counter reaches 2 (LotR: The Two
 * Towers), a loop on the elapsed time (LotR: The Return of the King). For a
 * second it samples, about once a millisecond, where the game's threads
 * are: the instruction of the game's own code a running thread is in, or
 * the first three return addresses into it on the stack of a thread in the
 * kernel or waiting (its saved stack, from the kernel's KPCR, as Profiler >
 * vCPU reads it), leaving out a function that calls the kernel itself
 * (SleepEx: The Two Towers links it into .text). The thread that ran most is the game's main one; for its
 * places sampled most, the candidates are a backward conditional jump right
 * after the place whose loop holds it (the loop then runs once: NOPs), and
 * an immediate 2 near it (mov r32,2, push 2, cmp r32,2: 1). The chosen one
 * is put in memory right away, and Alt+F10 writes the same bytes.
 */

#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/atomic.h"
#include "qemu/cutils.h"
#include "qemu/bswap.h"
#include "hw/core/cpu.h"
#include "exec/cpu-common.h"
#include "exec/watchpoint.h"
#include "cpu.h"
#include "nv2a_int.h"
#include "debug.h"

int nv2a_dro_skip;     /* the core options (ui/libretro.c) */
int nv2a_dro_strategy; /* 0 post-processing passes, 1 vblank, 2 tick rate,
                        * 3 wait */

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
static DroSection dsec[32];        /* all sections, data too (Tick Rate) */
static int ndsec;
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
#define DRO_LINE 128
static char patch_rec[DRO_LINE];
static int patch_pass;
static bool patch_mem;             /* patch_rec is a .mem line */

/* default.xbe's own bytes at a file offset (ui/libretro.c) */
bool xemu_libretro_xbe_original(uint32_t off, void *buf, uint32_t len);

/* Vblank and Tick Rate: the reads by the XBE's code during the watch of a
 * dword holding 2 (Vblank, by instruction) or of a tick constant (Tick Rate,
 * by the constant's address) (vCPU thread), and the candidates made of them
 * (under lock) */
#define DRO_READS 256
#define DRO_VB_ARMED 3      /* flips watched */
#define DRO_D3D_SCAN (512 * 1024)
typedef struct DroRead {
    uint32_t pc;                   /* Tick Rate: the constant's address */
    uint8_t len;                   /* Tick Rate: 4 or 8 */
    unsigned hits;
} DroRead;
static DroRead rd[DRO_READS];
static int nrd;
static uint64_t vb_start;          /* vblanks raised when the watch began */
static unsigned vb_flips;          /* flips during it (PFIFO thread) */
#define DRO_CAND_BYTES 40
typedef struct DroCand {
    uint32_t pc;                   /* where the bytes go (code or data) */
    uint8_t len, orig[DRO_CAND_BYTES], rep[DRO_CAND_BYTES];
    bool mem;                      /* Tick Rate: not the file's bytes */
} DroCand;
static DroCand cand[DRO_PASSES];
static int ncand;
static int cand_applied;           /* in memory now (vCPU thread, lock) */
static int vb_want;                /* asked of the vCPU (PFIFO thread) */
static int vb_state;               /* 0 waiting, 1 watching, 2 done */
static int vb_frames;
static CPUWatchpoint *vb_wp;
static CPUWatchpoint *vb_dev_wp; /* the D3D device object, off the image */
static int vb_mode;                /* the strategy the candidates are for */
int nv2a_dro_every_vblank;         /* the game already flips every vblank */
int nv2a_dro_cands;                /* candidates found, for the screen */
extern uint64_t xemu_lr_vblanks_raised;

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

/* any section of the XBE, data too */
static const DroSection *dsection_of(uint32_t a)
{
    for (int i = 0; i < ndsec; i++) {
        if (a - dsec[i].va < dsec[i].vsize) {
            return &dsec[i];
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
    nsec = ndsec = 0;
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
        DroSection *d = &dsec[ndsec++];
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
        if (s[0] & 4) { /* executable */
            sec[nsec++] = *d;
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

/* Tick Rate: a value a fixed step a frame of a 30 fps game is made of,
 * and what it is at 60 (len 4 floats, len 8 doubles) */
static bool tick_value(uint64_t v, int len, uint64_t *half)
{
    if (len == 8) {
        if (v == 0x3fa1111111111111ull) {          /* 1/30 */
            *half = 0x3f91111111111111ull;
            return true;
        }
        return false;
    }
    switch ((uint32_t)v) {
    case 0x3d088889: case 0x3d088888:              /* 1/30 */
        *half = 0x3c888889;
        return true;
    case 0x42055555:                               /* 33.33 ms */
        *half = 0x41855555;
        return true;
    case 0x41f00000:                               /* 30 a second */
        *half = 0x42700000;
        return true;
    }
    return false;
}

/* Tick Rate: tick_value, or a step of 1.0 a frame with the vblank interval 2
 * in the dword after it, as From Software's games keep them (Otogi's 60 FPS
 * patch halves that 1.0: Murakumo, Metal Wolf Chaos, NNshi) */
static bool tick_at(CPUState *cs, uint32_t addr, uint64_t v, int len, uint64_t *half)
{
    uint32_t next;
    if (tick_value(v, len, half)) {
        return true;
    }
    if (len == 4 && (uint32_t)v == 0x3f800000 &&
        !cpu_memory_rw_debug(cs, addr + 4, &next, 4, false) && next == 2) {
        *half = 0x3f000000;
        return true;
    }
    return false;
}

/* vCPU thread, from cpu_check_watchpoint: the XBE's image read while the
 * Vblank or Tick Rate watch is on; kept when it holds 2 (Vblank) or a tick
 * constant (Tick Rate, the game's own code only) and its reader is code of
 * the XBE */
static void dro_read(CPUState *cs, vaddr addr, vaddr len, uintptr_t ra)
{
    uint32_t key = 0;
    uint8_t klen = 0;
    if (vb_mode == 2) {
        uint64_t v = 0, half;
        uint32_t lo;
        if ((len != 4 && len != 8) ||
            cpu_memory_rw_debug(cs, addr, &v, len, false)) {
            return;
        }
        if (tick_at(cs, addr, v, len, &half)) {
            key = addr;
            klen = len;
        } else if (len == 4 && v == 0x3fa11111 &&
                   !cpu_memory_rw_debug(cs, addr - 4, &lo, 4, false) &&
                   lo == 0x11111111) {
            key = addr - 4; /* the high half of a double 1/30 */
            klen = 8;
        } else {
            return;
        }
    } else {
        uint32_t v;
        if (len != 4 || cpu_memory_rw_debug(cs, addr, &v, 4, false) ||
            v != 2) {
            return;
        }
    }
    CPUX86State *env = cpu_env(cs);
    target_ulong eip = env->eip;
    int cc_op = env->cc_op;
    cpu_restore_state(cs, ra);
    uint32_t pc = env->eip + env->segs[R_CS].base;
    env->eip = eip;
    env->cc_op = cc_op;
    const DroSection *s = section_of(pc);
    if (!s || (vb_mode == 2 && library_section(s))) {
        return;
    }
    if (vb_mode != 2) {
        key = pc;
    }
    for (int i = 0; i < nrd; i++) {
        if (rd[i].pc == key) {
            rd[i].hits++;
            return;
        }
    }
    if (nrd < DRO_READS) {
        rd[nrd].pc = key;
        rd[nrd].len = klen;
        rd[nrd++].hits = 1;
    }
}

/* Vblank: D3D's handler of the flip command, which takes the interval out
 * of the command's data (and reg,7), adds it to the last flip's vblank
 * (mov reg,[dev+0x1c8] before it) and tests the "or immediate" flag (and
 * reg,8 after it); as a candidate, and reg,1 and and reg,0 (interval 2
 * becomes the next vblank). False when D3D has no such code. */
static bool d3d_flip_handler(CPUState *cs, DroCand *c)
{
    for (int i = 0; i < nsec; i++) {
        if (strcmp(sec[i].name, "D3D")) {
            continue;
        }
        const uint32_t n = MIN(sec[i].vsize, (uint32_t)DRO_D3D_SCAN);
        g_autofree uint8_t *b = g_malloc(n);
        if (n < 64 || cpu_memory_rw_debug(cs, sec[i].va, b, n, false)) {
            continue;
        }
        for (uint32_t j = 16; j + 48 <= n; j++) {
            /* and r,7; and eax,0xfffffff0; add r,r */
            if (b[j] != 0x83 || (b[j + 1] & 0xf8) != 0xe0 || b[j + 2] != 7 ||
                b[j + 3] != 0x83 || b[j + 4] != 0xe0 || b[j + 5] != 0xf0 ||
                b[j + 6] != 0x03) {
                continue;
            }
            bool last_flip = false;
            for (uint32_t k = j - 16; k < j && !last_flip; k++) {
                last_flip = b[k] == 0x8b && !memcmp(b + k + 2, "\xc8\x01\0\0", 4);
            }
            if (!last_flip) {
                continue;
            }
            for (uint32_t k = j + 7; k + 3 <= j + DRO_CAND_BYTES; k++) {
                if (b[k] == 0x83 && (b[k + 1] & 0xf8) == 0xe0 &&
                    b[k + 2] == 8) {
                    c->pc = sec[i].va + j;
                    c->len = k + 3 - j;
                    memcpy(c->orig, b + j, c->len);
                    memcpy(c->rep, b + j, c->len);
                    c->rep[2] = 1;
                    c->rep[k + 2 - j] = 0;
                    return true;
                }
            }
        }
    }
    return false;
}

/* The read at c (mov r32,[mem] or cmp r32,[mem]) with the constant 1 in
 * place of the memory, as many bytes as it has: its length, 0 if it is
 * neither or too short for the replacement */
static int const_read(const uint8_t *c, uint8_t *rep)
{
    if (c[0] == 0xa1) { /* mov eax,[abs] */
        static const uint8_t r[5] = { 0xb8, 1, 0, 0, 0 };
        memcpy(rep, r, 5);
        return 5;
    }
    if (c[0] != 0x8b && c[0] != 0x3b) {
        return 0;
    }
    const int mod = c[1] >> 6, reg = (c[1] >> 3) & 7, rm = c[1] & 7;
    int len = 2;
    if (mod == 3) {
        return 0;
    }
    if (rm == 4) {
        len++;
        if (mod == 0 && (c[2] & 7) == 5) {
            len += 4;
        }
    }
    if (mod == 0 && rm == 5) {
        len += 4;
    } else if (mod == 1) {
        len += 1;
    } else if (mod == 2) {
        len += 4;
    }
    memset(rep, 0x90, len);
    if (c[0] == 0x8b) { /* mov r32,1 */
        if (len < 5) {
            return 0;
        }
        rep[0] = 0xb8 + reg;
        rep[1] = 1;
        rep[2] = rep[3] = rep[4] = 0;
    } else { /* cmp r32,1 */
        if (len < 3) {
            return 0;
        }
        rep[0] = 0x83;
        rep[1] = 0xf8 + reg;
        rep[2] = 1;
    }
    return len;
}

/* The D3D device object: D3D's code reaches it through one global pointer,
 * D3D__pDevice, so the absolute address its mov reg,[abs] read most often
 * outside its code is taken for that pointer, and what it holds for the
 * device. 0 when it does not point into the RAM. The device is allocated
 * apart from the XBE (Blade II, Midtown Madness 3: the main thread waits on
 * an event inside it while the GPU holds the flip for the second vblank,
 * NNshi), so the read of its present interval is not in the image's watch. */
#define DRO_DEVICE_SIZE 0x4000
static uint32_t d3d_device(CPUState *cs, uint32_t img, uint32_t img_size)
{
    g_autoptr(GHashTable) refs = g_hash_table_new(NULL, NULL);
    uint32_t best = 0, best_n = 0;
    for (int i = 0; i < nsec; i++) {
        if (strcmp(sec[i].name, "D3D")) {
            continue;
        }
        const uint32_t n = MIN(sec[i].vsize, (uint32_t)DRO_D3D_SCAN);
        g_autofree uint8_t *c = g_malloc(n);
        if (n < 6 || cpu_memory_rw_debug(cs, sec[i].va, c, n, false)) {
            continue;
        }
        for (uint32_t j = 0; j + 6 <= n; j++) {
            uint32_t abs;
            if (c[j] == 0xa1) {                        /* mov eax,[abs] */
                abs = ldl_le_p(c + j + 1);
            } else if (c[j] == 0x8b && (c[j + 1] & 0xc7) == 0x05) {
                abs = ldl_le_p(c + j + 2);             /* mov r32,[abs] */
            } else {
                continue;
            }
            if (abs - img >= img_size || section_of(abs) || (abs & 3)) {
                continue; /* not data of the image */
            }
            gpointer k = GSIZE_TO_POINTER((gsize)abs);
            const uint32_t cnt =
                GPOINTER_TO_SIZE(g_hash_table_lookup(refs, k)) + 1;
            g_hash_table_insert(refs, k, GSIZE_TO_POINTER((gsize)cnt));
            if (cnt > best_n) {
                best_n = cnt;
                best = abs;
            }
        }
    }
    uint32_t dev = 0;
    if (!best || cpu_memory_rw_debug(cs, best, &dev, 4, false)) {
        return 0;
    }
    /* the kernel's mapping of the RAM, or the RAM's own addresses outside
     * the image (there the image's watch has it already) */
    const bool ram = (dev >= CONTIG_BASE && dev < CONTIG_BASE + 0x08000000) ||
                     (dev < 0x08000000 && dev - img >= img_size);
    return ram && !(dev & 3) ? dev : 0;
}

/* Wait: the places sampled, per thread (vCPU thread) */
#define DRO_WAIT_FLIPS 30    /* flips sampled, about a second */
#define DRO_WAIT_THREADS 32
#define DRO_WAIT_SITES 128
#define DRO_WAIT_STACK 512   /* dwords of a stack scanned */
#define DRO_WAIT_TOP 9       /* places of the main thread made candidates */
typedef struct DroWaitThread {
    uint32_t kthread;
    unsigned run;
    int nsite;
    uint32_t site[DRO_WAIT_SITES];
    unsigned hits[DRO_WAIT_SITES];
    uint8_t depth[DRO_WAIT_SITES];   /* the innermost level it was seen at */
} DroWaitThread;
static DroWaitThread wth[DRO_WAIT_THREADS];
static int nwth;
static bool wait_on;                 /* sampling (atomic) */
static int wait_queued;              /* a sample asked of the vCPU (atomic) */
static QemuThread wait_thread;
static bool wait_thread_up;          /* vCPU thread */
static GHashTable *wait_calls;       /* return address -> 1 call, 2 not */
static bool after_call(uint32_t r, uint32_t *target);

/* the game's own code: not the XDK's libraries, XAPI (Sleep) included */
static bool game_code(uint32_t a)
{
    const DroSection *s = section_of(a);
    return s && !library_section(s) && strncmp(s->name, "XAPI", 4);
}

static bool wait_ret(uint32_t r)
{
    gpointer k = GSIZE_TO_POINTER((gsize)r);
    gsize v = GPOINTER_TO_SIZE(g_hash_table_lookup(wait_calls, k));
    if (!v) {
        uint32_t t;
        v = after_call(r, &t) ? 1 : 2;
        g_hash_table_insert(wait_calls, k, GSIZE_TO_POINTER(v));
    }
    return v == 1;
}

/* the call before return address r is call [import] of a kernel export:
 * r is in a wrapper of the kernel (SleepEx, linked into .text by some
 * games, LotR: The Two Towers), not where the game waits */
static bool kernel_wrapper(CPUState *cs, uint32_t r)
{
    uint8_t b[6];
    uint32_t imp;
    if (cpu_memory_rw_debug(cs, r - 6, b, sizeof(b), false) || b[0] != 0xff ||
        b[1] != 0x15) {
        return false;
    }
    memcpy(&imp, b + 2, 4);
    return !cpu_memory_rw_debug(cs, imp, &imp, 4, false) &&
           imp >= 0x80000000u;
}

#define DRO_WAIT_LEVELS 3
/* the first DRO_WAIT_LEVELS return addresses into the game's own code from
 * sp up to top, wrappers of the kernel left out */
static int wait_rets(CPUState *cs, uint32_t sp, uint32_t top, uint32_t *ret)
{
    uint32_t st[DRO_WAIT_STACK];
    const uint32_t n = MIN((uint32_t)DRO_WAIT_STACK, (top - sp) / 4);
    int nret = 0;
    if (!n || cpu_memory_rw_debug(cs, sp, st, n * 4, false)) {
        return 0;
    }
    for (uint32_t i = 0; i < n && nret < DRO_WAIT_LEVELS; i++) {
        if (game_code(st[i]) && wait_ret(st[i]) &&
            !kernel_wrapper(cs, st[i])) {
            ret[nret++] = st[i];
        }
    }
    return nret;
}

static DroWaitThread *wait_thread_of(uint32_t kthread)
{
    for (int i = 0; i < nwth; i++) {
        if (wth[i].kthread == kthread) {
            return &wth[i];
        }
    }
    if (nwth == DRO_WAIT_THREADS) {
        return NULL;
    }
    DroWaitThread *t = &wth[nwth++];
    memset(t, 0, sizeof(*t));
    t->kthread = kthread;
    return t;
}

static void wait_count(DroWaitThread *t, uint32_t a, int depth)
{
    if (!t || !a) {
        return;
    }
    for (int i = 0; i < t->nsite; i++) {
        if (t->site[i] == a) {
            t->hits[i]++;
            t->depth[i] = MIN(t->depth[i], (uint8_t)depth);
            return;
        }
    }
    if (t->nsite < DRO_WAIT_SITES) {
        t->site[t->nsite] = a;
        t->depth[t->nsite] = depth;
        t->hits[t->nsite++] = 1;
    }
}

static void wait_count_rets(DroWaitThread *t, const uint32_t *ret, int n,
                            int depth)
{
    for (int i = 0; i < n; i++) {
        bool dup = false;
        for (int k = 0; k < i && !dup; k++) {
            dup = ret[k] == ret[i];
        }
        if (!dup) {
            wait_count(t, ret[i], depth + i);
        }
    }
}

/* vCPU thread: one sample. KPCR at the FS base: SelfPcr 0x1c, Prcb 0x20
 * (its PrcbData at 0x28), CurrentThread 0x28, IdleThread 0x30; KTHREAD:
 * StackBase 0x1c, StackLimit 0x20, KernelStack 0x24 */
static void wait_sample_on_cpu(CPUState *cs, run_on_cpu_data data)
{
    uint32_t pcr[0x34 / 4], k[3], ret[DRO_WAIT_LEVELS];
    qatomic_set(&wait_queued, 0);
    if (!qatomic_read(&wait_on)) {
        return;
    }
    CPUX86State *env = cpu_env(cs);
    const uint32_t fs = env->segs[R_FS].base;
    const uint32_t eip = env->eip + env->segs[R_CS].base;
    const uint32_t esp = env->regs[R_ESP] & ~3u;
    if (cpu_memory_rw_debug(cs, fs, pcr, sizeof(pcr), false) ||
        pcr[0x1c / 4] != fs || pcr[0x20 / 4] != fs + 0x28) {
        return;
    }
    const uint32_t cur = pcr[0x28 / 4], idle = pcr[0x30 / 4];
    if (cur != idle) {
        DroWaitThread *t = wait_thread_of(cur);
        if (t) {
            t->run++;
        }
        if (game_code(eip)) {
            wait_count(t, eip, 0);
        } else if (!cpu_memory_rw_debug(cs, cur + 0x1c, k, 8, false) &&
                   esp >= k[1] && esp < k[0]) {
            wait_count_rets(t, ret, wait_rets(cs, esp, k[0], ret), 0);
        }
        return;
    }
    for (int i = 0; i < nwth; i++) {
        DroWaitThread *t = &wth[i];
        if (t->kthread == idle ||
            cpu_memory_rw_debug(cs, t->kthread + 0x1c, k, sizeof(k), false) ||
            k[2] < k[1] || k[2] >= k[0] || k[0] - k[1] > 0x100000) {
            continue;
        }
        wait_count_rets(t, ret, wait_rets(cs, k[2], k[0], ret), 0);
    }
}

/* asks the vCPU for a sample about once a millisecond while sampling */
static void *wait_sampler(void *opaque)
{
    CPUState *cs = opaque;
    while (qatomic_read(&wait_on)) {
        g_usleep(1000);
        if (qatomic_read(&wait_on) && !qatomic_xchg(&wait_queued, 1)) {
            async_run_on_cpu(cs, wait_sample_on_cpu, RUN_ON_CPU_NULL);
        }
    }
    return NULL;
}

/* vCPU thread */
static void wait_stop(void)
{
    qatomic_set(&wait_on, false);
    if (wait_thread_up) {
        qemu_thread_join(&wait_thread);
        wait_thread_up = false;
    }
}

static void wait_start(CPUState *cs)
{
    wait_stop();
    read_xbe(cs);
    if (!nsec) {
        return;
    }
    nwth = 0;
    if (!wait_calls) {
        wait_calls = g_hash_table_new(NULL, NULL);
    }
    g_hash_table_remove_all(wait_calls);
    qatomic_set(&wait_queued, 0);
    qatomic_set(&wait_on, true);
    qemu_thread_create(&wait_thread, "dro-wait", wait_sampler, cs,
                       QEMU_THREAD_JOINABLE);
    wait_thread_up = true;
}

/* a candidate unless one is at that address already (under lock) */
static void wait_add(uint32_t pc, const uint8_t *orig, const uint8_t *rep,
                     int len)
{
    for (int k = 0; k < ncand; k++) {
        if (cand[k].pc == pc) {
            return;
        }
    }
    if (ncand >= DRO_PASSES || len > DRO_CAND_BYTES) {
        return;
    }
    DroCand *c = &cand[ncand++];
    c->pc = pc;
    c->len = len;
    memcpy(c->orig, orig, len);
    memcpy(c->rep, rep, len);
}

#define DRO_WAIT_BACK 192    /* bytes before a place looked at */
#define DRO_WAIT_AHEAD 128   /* and after it */

/* the candidates at place a (under lock): the backward conditional jumps
 * just after it whose loop holds it, innermost first, made NOPs; then the
 * immediates 2 nearest it, made 1 */
static void wait_cands(CPUState *cs, uint32_t a)
{
    uint8_t b[DRO_WAIT_BACK + DRO_WAIT_AHEAD];
    const uint32_t base = a - DRO_WAIT_BACK;
    uint8_t nop[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
    if (cpu_memory_rw_debug(cs, base, b, sizeof(b), false)) {
        return;
    }
    int jp[2] = { 0 }, jl[2] = { 0 }, nj = 0;
    uint32_t span[2] = { 0 };
    for (int i = DRO_WAIT_BACK - 6; i + 6 <= (int)sizeof(b); i++) {
        int len = 0;
        int32_t rel = 0;
        if (b[i] >= 0x70 && b[i] <= 0x7f) {
            len = 2;
            rel = (int8_t)b[i + 1];
        } else if (b[i] == 0x0f && b[i + 1] >= 0x80 && b[i + 1] <= 0x8f) {
            len = 6;
            memcpy(&rel, b + i + 2, 4);
        }
        const uint32_t end = base + i + len;
        const uint32_t target = end + rel;
        if (!len || rel >= 0 || end <= a || a < target ||
            a - target > DRO_WAIT_BACK || !game_code(target)) {
            continue;
        }
        const uint32_t sp = end - target;
        int slot = nj < 2 ? nj++ : (span[1] > sp ? 1 : -1);
        if (slot < 0) {
            continue;
        }
        jp[slot] = i;
        jl[slot] = len;
        span[slot] = sp;
        if (nj == 2 && span[1] < span[0]) {
            int t = jp[0]; jp[0] = jp[1]; jp[1] = t;
            t = jl[0]; jl[0] = jl[1]; jl[1] = t;
            uint32_t u = span[0]; span[0] = span[1]; span[1] = u;
        }
    }
    for (int j = 0; j < nj; j++) {
        wait_add(base + jp[j], b + jp[j], nop, jl[j]);
    }
    /* immediates 2, nearest first */
    for (int d = 0, nimm = 0; d < DRO_WAIT_BACK && nimm < 3; d++) {
        for (int sgn = 0; sgn < 2 && nimm < 3; sgn++) {
            const int i = DRO_WAIT_BACK + (sgn ? d : -d - 1);
            if (i < 0 || i + 5 > (int)sizeof(b)) {
                continue;
            }
            uint8_t r[5];
            int len = 0, at = 0;
            if (b[i] >= 0xb8 && b[i] <= 0xbf && b[i + 1] == 2 &&
                !b[i + 2] && !b[i + 3] && !b[i + 4]) {
                len = 5; at = 1;            /* mov r32,2 */
            } else if (b[i] == 0x6a && b[i + 1] == 2) {
                len = 2; at = 1;            /* push 2 */
            } else if (b[i] == 0x83 && (b[i + 1] & 0xf8) == 0xf8 &&
                       b[i + 2] == 2) {
                len = 3; at = 2;            /* cmp r32,2 */
            }
            if (!len) {
                continue;
            }
            memcpy(r, b + i, len);
            r[at] = 1;
            wait_add(base + i, b + i, r, len);
            nimm++;
        }
    }
}

/* the second over: the main thread's places, the candidates made of them */
static void wait_disarm(CPUState *cs)
{
    wait_stop();
    DroWaitThread *m = NULL;
    for (int i = 0; i < nwth; i++) {
        if (wth[i].nsite && (!m || wth[i].run > m->run)) {
            m = &wth[i];
        }
    }
    lock_once();
    qemu_mutex_lock(&lock);
    if (m) {
        bool used[DRO_WAIT_SITES] = { false };
        unsigned top = 0;
        for (int n = 0; n < DRO_WAIT_TOP; n++) {
            int best = -1;
            /* most sampled first; of the same count (the levels of one
             * call chain), the innermost */
            for (int i = 0; i < m->nsite; i++) {
                if (!used[i] &&
                    (best < 0 || m->hits[i] > m->hits[best] ||
                     (m->hits[i] == m->hits[best] &&
                      m->depth[i] < m->depth[best]))) {
                    best = i;
                }
            }
            /* a place sampled far less than the first: not the wait */
            if (best < 0 || (top && m->hits[best] * 8 < top)) {
                break;
            }
            used[best] = true;
            top = MAX(top, m->hits[best]);
            wait_cands(cs, m->site[best]);
        }
    }
    qatomic_set(&nv2a_dro_cands, ncand);
    qemu_mutex_unlock(&lock);
}

static void vb_arm_on_cpu(CPUState *cs, run_on_cpu_data data)
{
    if (vb_mode == 3) {
        wait_start(cs);
        return;
    }
    if (vb_wp) {
        return;
    }
    read_xbe(cs);
    uint32_t base = 0, size = 0;
    cpu_memory_rw_debug(cs, 0x10000 + 0x104, &base, 4, false);
    cpu_memory_rw_debug(cs, 0x10000 + 0x10c, &size, 4, false);
    if (!nsec || base != 0x10000 || !size || size > 0x4000000) {
        return;
    }
    nrd = 0;
    vb_start = qatomic_read(&xemu_lr_vblanks_raised);
    cpu_watchpoint_trace_hook = dro_read;
    cpu_watchpoint_insert(cs, base, size, BP_MEM_READ | BP_XEMU_TRACE,
                          &vb_wp);
    const uint32_t dev = vb_mode == 1 ? d3d_device(cs, base, size) : 0;
    if (dev) {
        cpu_watchpoint_insert(cs, dev, DRO_DEVICE_SIZE,
                              BP_MEM_READ | BP_XEMU_TRACE, &vb_dev_wp);
    }
}

/* the watch over: its reads ranked by how close their count comes to the
 * vblanks or the flips it lasted, the new ones added as candidates */
static void vb_disarm_on_cpu(CPUState *cs, run_on_cpu_data data)
{
    if (vb_mode == 3) {
        wait_disarm(cs);
        return;
    }
    if (!vb_wp) {
        return;
    }
    cpu_watchpoint_remove_by_ref(cs, vb_wp);
    vb_wp = NULL;
    if (vb_dev_wp) {
        cpu_watchpoint_remove_by_ref(cs, vb_dev_wp);
        vb_dev_wp = NULL;
    }
    const unsigned v = qatomic_read(&xemu_lr_vblanks_raised) - vb_start;
    const unsigned f = qatomic_read(&vb_flips);
    qatomic_set(&nv2a_dro_every_vblank, v && f * 4 > v * 3);
    unsigned score[DRO_READS];
    for (int i = 0; i < nrd; i++) {
        const unsigned df = rd[i].hits > f ? rd[i].hits - f : f - rd[i].hits;
        if (vb_mode == 2) {
            /* a tick constant is read at least every other frame, often
             * many times a frame (once per object): the closest to once a
             * frame first */
            score[i] = rd[i].hits * 2 >= MAX(f, 1u) ? df : UINT_MAX;
            continue;
        }
        const unsigned dv = rd[i].hits > v ? rd[i].hits - v : v - rd[i].hits;
        score[i] = MIN(dv, df);
        /* far from both: read for something else */
        if (score[i] * 2 > MAX(f, 1u)) {
            score[i] = UINT_MAX;
        }
    }
    lock_once();
    qemu_mutex_lock(&lock);
    if (vb_mode == 1 && !ncand && d3d_flip_handler(cs, &cand[0])) {
        ncand = 1;
    }
    for (;;) {
        int best = -1;
        for (int i = 0; i < nrd; i++) {
            if (score[i] != UINT_MAX && (best < 0 || score[i] < score[best])) {
                best = i;
            }
        }
        if (best < 0 || ncand >= DRO_PASSES) {
            break;
        }
        score[best] = UINT_MAX;
        bool known = false;
        for (int k = 0; k < ncand && !known; k++) {
            known = cand[k].pc == rd[best].pc;
        }
        DroCand *c = &cand[ncand];
        if (known) {
            continue;
        }
        if (vb_mode == 2) {
            /* a constant of the XBE's sections; a patch of the file when
             * it still holds the file's bytes, else one of memory */
            const DroSection *s = dsection_of(rd[best].pc);
            uint64_t val = 0, half, file = 0;
            if (!s ||
                cpu_memory_rw_debug(cs, rd[best].pc, &val, rd[best].len,
                                    false) ||
                !tick_at(cs, rd[best].pc, val, rd[best].len, &half)) {
                continue;
            }
            c->pc = rd[best].pc;
            c->len = rd[best].len;
            c->mem = rd[best].pc - s->va + rd[best].len > s->rsize ||
                     !xemu_libretro_xbe_original(s->raw + (rd[best].pc - s->va),
                                                 &file, c->len) ||
                     memcmp(&file, &val, c->len);
            memcpy(c->orig, &val, c->len);
            memcpy(c->rep, &half, c->len);
            ncand++;
            continue;
        }
        uint8_t code[16];
        if (cpu_memory_rw_debug(cs, rd[best].pc, code, sizeof(code), false)) {
            continue;
        }
        const int len = const_read(code, c->rep);
        if (!len) {
            continue;
        }
        c->pc = rd[best].pc;
        c->len = len;
        memcpy(c->orig, code, len);
        ncand++;
    }
    qatomic_set(&nv2a_dro_cands, ncand);
    qemu_mutex_unlock(&lock);
}

/* another strategy chosen: the candidate in memory put back, the watch
 * dropped, the candidates forgotten (data.host_int: the new strategy) */
static void vb_reset_on_cpu(CPUState *cs, run_on_cpu_data data)
{
    wait_stop();
    if (vb_wp) {
        cpu_watchpoint_remove_by_ref(cs, vb_wp);
        vb_wp = NULL;
    }
    if (vb_dev_wp) {
        cpu_watchpoint_remove_by_ref(cs, vb_dev_wp);
        vb_dev_wp = NULL;
    }
    lock_once();
    qemu_mutex_lock(&lock);
    if (cand_applied) {
        const DroCand *c = &cand[cand_applied - 1];
        cpu_memory_rw_debug(cs, c->pc, (void *)c->orig, c->len, true);
        cand_applied = 0;
    }
    ncand = 0;
    nrd = 0;
    vb_mode = data.host_int;
    qatomic_set(&nv2a_dro_cands, 0);
    qatomic_set(&nv2a_dro_every_vblank, 0);
    qemu_mutex_unlock(&lock);
}

/* the candidate asked for (0 none) in memory, the last one put back */
static void vb_apply_on_cpu(CPUState *cs, run_on_cpu_data data)
{
    const int want = data.host_int;
    lock_once();
    qemu_mutex_lock(&lock);
    if (cand_applied) {
        const DroCand *c = &cand[cand_applied - 1];
        cpu_memory_rw_debug(cs, c->pc, (void *)c->orig, c->len, true);
        cand_applied = 0;
    }
    if (want > 0 && want <= ncand) {
        const DroCand *c = &cand[want - 1];
        if (!cpu_memory_rw_debug(cs, c->pc, (void *)c->rep, c->len, true)) {
            cand_applied = want;
        }
    }
    qemu_mutex_unlock(&lock);
}

/* PFIFO thread, at each flip with the Vblank or Tick Rate strategy (want:
 * the candidate chosen, 0 for none): one watch once the game runs, again
 * while it found nothing (Vblank: in a game that does not flip every vblank
 * already) */
static void vb_flip(CPUState *cs, int want, int mode)
{
    static int mode_now;
    if (mode != mode_now) {
        mode_now = mode;
        vb_want = 0;
        vb_state = 0;
        vb_frames = 0;
        async_safe_run_on_cpu(cs, vb_reset_on_cpu, RUN_ON_CPU_HOST_INT(mode));
    }
    if (want != vb_want) {
        vb_want = want;
        async_safe_run_on_cpu(cs, vb_apply_on_cpu, RUN_ON_CPU_HOST_INT(want));
    }
    if (vb_state == 1) {
        qatomic_inc(&vb_flips);
        if (++vb_frames >= (mode == 3 ? DRO_WAIT_FLIPS : DRO_VB_ARMED)) {
            vb_state = 2;
            vb_frames = 0;
            async_run_on_cpu(cs, vb_disarm_on_cpu, RUN_ON_CPU_NULL);
        }
    } else if (vb_state == 0 && ++vb_frames >= DRO_WARMUP) {
        vb_state = 1;
        vb_frames = 0;
        qatomic_set(&vb_flips, 0);
        async_run_on_cpu(cs, vb_arm_on_cpu, RUN_ON_CPU_NULL);
    } else if (vb_state == 2 && !qatomic_read(&nv2a_dro_cands) &&
               (mode >= 2 || !qatomic_read(&nv2a_dro_every_vblank)) &&
               ++vb_frames >= DRO_PAUSE) {
        vb_state = 0;
        vb_frames = DRO_WARMUP;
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
    bool mem = false;
    if (qatomic_read(&nv2a_dro_strategy) >= 1 && skip_now > 0) {
        lock_once();
        qemu_mutex_lock(&lock);
        if (skip_now <= ncand) {
            const DroCand *c = &cand[skip_now - 1];
            const DroSection *s = dsection_of(c->pc);
            if (c->mem) {
                /* .mem: the address in memory, the bytes it holds, the
                 * bytes to put there */
                int n = snprintf(line, sizeof(line), "0x%08X: ", c->pc);
                for (int i = 0; i < c->len; i++) {
                    n += snprintf(line + n, sizeof(line) - n, "%02X",
                                  c->orig[i]);
                }
                n += snprintf(line + n, sizeof(line) - n, " -> ");
                for (int i = 0; i < c->len; i++) {
                    n += snprintf(line + n, sizeof(line) - n, "%02X",
                                  c->rep[i]);
                }
                mem = true;
            } else if (s && c->pc - s->va < s->rsize) {
                int n = snprintf(line, sizeof(line), "0x%08X:",
                                 s->raw + (c->pc - s->va));
                for (int i = 0; i < c->len; i++) {
                    n += snprintf(line + n, sizeof(line) - n, "%02X",
                                  c->rep[i]);
                }
            }
        }
        qemu_mutex_unlock(&lock);
    } else if (skip_now > 0 && found) {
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
    patch_mem = mem;
    qemu_mutex_unlock(&lock);
}

bool nv2a_dro_patch(int *pass, char *line, size_t line_len, char *name,
                    size_t name_len, uint32_t *tid, uint32_t *version,
                    uint32_t *region, bool *mem)
{
    lock_once();
    qemu_mutex_lock(&lock);
    *pass = patch_pass;
    *mem = patch_mem;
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
    const int strategy = qatomic_read(&nv2a_dro_strategy);
    if (strategy >= 1) {
        /* the pass watch, if one was on, ends; the passes stay drawn */
        if (armed) {
            armed = false;
            async_run_on_cpu(cs, disarm_on_cpu, RUN_ON_CPU_NULL);
        }
        frames = 0;
        vb_flip(cs, MAX(skip, 0), strategy);
        make_patch();
        return;
    }
    if (vb_want) {
        vb_want = 0;
        async_safe_run_on_cpu(cs, vb_apply_on_cpu, RUN_ON_CPU_HOST_INT(0));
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
    if (qatomic_read(&nv2a_dro_skip) <= 0 ||
        qatomic_read(&nv2a_dro_strategy) != 0) {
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
    if (qatomic_read(&nv2a_dro_skip) <= 0 ||
        qatomic_read(&nv2a_dro_strategy) != 0) {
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
