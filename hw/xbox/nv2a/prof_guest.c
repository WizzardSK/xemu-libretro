/*
 * Profiler > vCPU: where the game's threads wait (NNshi: Blade II and
 * Midtown Madness 3 sit in the kernel's idle loop at 30 fps, LotR: The Two
 * Towers in Sleep, and a sample there does not say which call of the game
 * waits).
 *
 * Every vCPU sample also reads the Xbox kernel's processor block (KPCR, at
 * the FS base): which thread runs and which one is the idle thread. A
 * thread seen running is remembered. When the idle thread runs, every other
 * thread is waiting: for each one, its saved stack (KTHREAD.KernelStack,
 * where the kernel left it when it switched away) is scanned for the first
 * eight return addresses into the XBE's code, the call that waits and the
 * seven above it (deep enough to reach a game's movie player from the wait
 * of its main loop, NNshi: The Two Towers' FMVs), and that chain is counted for the thread. A sample in the
 * kernel while a game thread runs (a wait or Sleep being entered, a system
 * call) counts the chain on its own stack the same way.
 *
 * A return address is a value on the stack inside one of the XBE's
 * executable sections right after a call instruction (E8 rel32, or FF /2);
 * a stale value can still pass. The kernel structures are checked before
 * use (KPCR.SelfPcr and Prcb point back at it, a thread's KernelStack lies
 * between its StackLimit and StackBase), and nothing outside the RAM is
 * read, so a wrong guess counts nothing instead of touching a device.
 *
 * The report also lists the game's calls into Bink (calls from .text into
 * a BINK section), with the code around them: where a movie advances a
 * frame.
 *
 * The report also lists the floats 1.0 of the XBE's data that could be a
 * game's step a frame, and the code that has their addresses.
 *
 * The report also dumps what reading D3D's flip offline needs: the D3D
 * section's code, the dwords its code reads by absolute address with their
 * values, and 16 KB around the object the threads wait on most.
 *
 * Sampler thread only (ui/libretro-prof.c), between begin and report.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/cpu.h"
#include "exec/cpu-common.h"
#include "cpu.h"
#include "qemu/bswap.h"
#include "ui/libretro-prof.h"

#define PG_RAM_LIMIT 0x08000000u /* 128 MB: Chihiro and debug kits */
#define PG_STACK 512             /* dwords of a stack scanned */
#define PG_CHAIN 8               /* return addresses per chain */
#define PG_THREADS 64
#define PG_REPORT 60             /* chains in the file */

typedef struct PgSection {
    uint32_t va, vsize;
    char name[9];
} PgSection;
static PgSection gsec[32];
static int ngsec;

typedef struct PgThread {
    uint32_t kthread;
    unsigned run, kernel, waiting, unreadable;
} PgThread;
static PgThread threads[PG_THREADS];
static int nthreads;

static GHashTable *chains;  /* "kind thread ret>ret>ret" -> count */
static GHashTable *objs;    /* first argument of a waiting call -> count */
static GHashTable *callchk; /* return address -> 1 call before it, 2 not */
static uint64_t g_samples, g_kpcr_bad, g_idle, g_kernel;

/* va..va+len, only where it is RAM */
static bool pg_read(uint32_t va, void *buf, uint32_t len)
{
    CPUState *cs = first_cpu;
    if (!cs || !len) {
        return false;
    }
    for (uint32_t p = va & ~0xfffu; p - (va & ~0xfffu) < (va & 0xfff) + len;
         p += 0x1000) {
        hwaddr pa = cpu_get_phys_page_debug(cs, p);
        if (pa == (hwaddr)-1 || pa >= PG_RAM_LIMIT) {
            return false;
        }
    }
    return cpu_memory_rw_debug(cs, va, buf, len, false) == 0;
}

static const PgSection *pg_section(uint32_t a)
{
    for (int i = 0; i < ngsec; i++) {
        if (a - gsec[i].va < gsec[i].vsize) {
            return &gsec[i];
        }
    }
    return NULL;
}

/* a call instruction ends right before r: E8 rel32, FF /2 with any operand */
static bool pg_after_call(uint32_t r)
{
    gpointer k = GSIZE_TO_POINTER((gsize)r);
    gsize v = GPOINTER_TO_SIZE(g_hash_table_lookup(callchk, k));
    if (v) {
        return v == 1;
    }
    uint8_t c[7];
    bool yes = false;
    if (pg_read(r - 7, c, 7)) {
        yes = c[2] == 0xe8 ||                                   /* rel32 */
              (c[5] == 0xff && (c[6] & 0xf8) == 0xd0) ||        /* reg */
              (c[5] == 0xff && (c[6] & 0x38) == 0x10 &&
               (c[6] >> 6) == 0 && (c[6] & 7) != 4 && (c[6] & 7) != 5) ||
              (c[4] == 0xff && (c[5] & 0x38) == 0x10 &&
               (c[5] >> 6) == 1 && (c[5] & 7) != 4) ||          /* disp8 */
              (c[1] == 0xff && (c[2] & 0x38) == 0x10 &&
               (((c[2] >> 6) == 0 && (c[2] & 7) == 5) ||        /* [abs] */
                ((c[2] >> 6) == 2 && (c[2] & 7) != 4)));        /* disp32 */
    }
    g_hash_table_insert(callchk, k, GSIZE_TO_POINTER(yes ? 1 : 2));
    return yes;
}

/* the first PG_CHAIN return addresses into the XBE from sp up to top, and
 * the dword after the first one: the call's first argument (for a wait, the
 * object waited on) */
static int pg_chain(uint32_t sp, uint32_t top, uint32_t *ret, uint32_t *arg)
{
    uint32_t stack[PG_STACK];
    uint32_t n = MIN((uint32_t)PG_STACK, (top - sp) / 4);
    int nret = 0;
    if (!n || !pg_read(sp, stack, n * 4)) {
        return -1;
    }
    for (uint32_t i = 0; i < n && nret < PG_CHAIN; i++) {
        if (pg_section(stack[i]) && pg_after_call(stack[i])) {
            if (!nret && arg) {
                *arg = i + 1 < n ? stack[i + 1] : 0;
            }
            ret[nret++] = stack[i];
        }
    }
    return nret;
}

static void pg_count(const char *kind, uint32_t thread, const uint32_t *ret,
                     int nret)
{
    GString *s = g_string_new(NULL);
    g_string_append_printf(s, "%s 0x%08x ", kind, thread);
    for (int i = 0; i < nret; i++) {
        g_string_append_printf(s, "%s0x%08x", i ? ">" : "", ret[i]);
    }
    if (!nret) {
        g_string_append(s, "-");
    }
    char *k = g_string_free(s, FALSE);
    gpointer v = g_hash_table_lookup(chains, k);
    g_hash_table_replace(chains, k, GSIZE_TO_POINTER(GPOINTER_TO_SIZE(v) + 1));
}

static PgThread *pg_thread(uint32_t kthread)
{
    for (int i = 0; i < nthreads; i++) {
        if (threads[i].kthread == kthread) {
            return &threads[i];
        }
    }
    if (nthreads == PG_THREADS) {
        return NULL;
    }
    PgThread *t = &threads[nthreads++];
    memset(t, 0, sizeof(*t));
    t->kthread = kthread;
    return t;
}

void xemu_lr_prof_guest_begin(void)
{
    uint32_t hdr[0x178 / 4];

    ngsec = nthreads = 0;
    g_samples = g_kpcr_bad = g_idle = g_kernel = 0;
    chains = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    callchk = g_hash_table_new(NULL, NULL);
    objs = g_hash_table_new(NULL, NULL);
    if (!pg_read(0x10000, hdr, sizeof(hdr)) || hdr[0] != 0x48454258) {
        return; /* no XBE (XBEH) */
    }
    uint32_t n = hdr[0x11c / 4], at = hdr[0x120 / 4];
    for (uint32_t i = 0; i < n && ngsec < (int)ARRAY_SIZE(gsec); i++) {
        uint32_t s[14];
        if (!pg_read(at + i * 56, s, sizeof(s))) {
            break;
        }
        if (!(s[0] & 4)) { /* not executable */
            continue;
        }
        PgSection *d = &gsec[ngsec++];
        d->va = s[1];
        d->vsize = s[2];
        memset(d->name, 0, sizeof(d->name));
        pg_read(s[5], d->name, sizeof(d->name) - 1);
        for (int k = 0; k < (int)sizeof(d->name) - 1; k++) {
            if (d->name[k] && (d->name[k] < 33 || d->name[k] > 126)) {
                d->name[k] = '?';
            }
        }
    }
}

/* The vCPU is stopped: its registers only, nothing that could wait */
void xemu_lr_prof_guest_regs(XemuLrGuestRegs *r)
{
    CPUState *cs = first_cpu;
    r->ok = false;
    if (!cs) {
        return;
    }
    CPUX86State *env = cpu_env(cs);
    r->esp = env->regs[R_ESP];
    r->fs = env->segs[R_FS].base;
    r->eip = env->eip + env->segs[R_CS].base;
    r->ok = true;
}

/* After the vCPU went on: what its registers said, counted */
void xemu_lr_prof_guest_sample(const XemuLrGuestRegs *r)
{
    uint32_t pcr[0x34 / 4], ret[PG_CHAIN];

    if (!chains || !r->ok || !ngsec) {
        return;
    }
    g_samples++;
    /* KPCR: NT_TIB, SelfPcr 0x1c, Prcb 0x20 (= its PrcbData at 0x28),
     * Irql 0x24, PrcbData: CurrentThread 0x28, NextThread 0x2c,
     * IdleThread 0x30 */
    if (!pg_read(r->fs, pcr, sizeof(pcr)) || pcr[0x1c / 4] != r->fs ||
        pcr[0x20 / 4] != r->fs + 0x28) {
        g_kpcr_bad++;
        return;
    }
    const uint32_t cur = pcr[0x28 / 4], idle = pcr[0x30 / 4];
    if (cur != idle) {
        PgThread *t = pg_thread(cur);
        if (t) {
            t->run++;
        }
        if (r->eip >= 0x80000000u) {
            g_kernel++;
            if (t) {
                t->kernel++;
            }
            uint32_t k[2]; /* KTHREAD: StackBase 0x1c, StackLimit 0x20 */
            const uint32_t sp = r->esp & ~3u;
            int n = -1;
            if (pg_read(cur + 0x1c, k, sizeof(k)) && sp >= k[1] &&
                sp < k[0]) {
                n = pg_chain(sp, k[0], ret, NULL);
            }
            if (n >= 0) {
                pg_count("kernel", cur, ret, n);
            }
        }
        return;
    }
    g_idle++;
    for (int i = 0; i < nthreads; i++) {
        PgThread *t = &threads[i];
        uint32_t k[3]; /* KTHREAD: StackBase 0x1c, StackLimit 0x20,
                        * KernelStack 0x24 */
        if (t->kthread == idle) {
            continue;
        }
        if (!pg_read(t->kthread + 0x1c, k, sizeof(k)) || k[2] < k[1] ||
            k[2] >= k[0] || k[0] - k[1] > 0x100000) {
            t->unreadable++;
            continue;
        }
        uint32_t obj = 0;
        int n = pg_chain(k[2], k[0], ret, &obj);
        if (n < 0) {
            t->unreadable++;
            continue;
        }
        t->waiting++;
        pg_count("wait", t->kthread, ret, n);
        if (n > 0 && obj) {
            gpointer ko = GSIZE_TO_POINTER((gsize)obj);
            g_hash_table_insert(objs, ko, GSIZE_TO_POINTER(
                GPOINTER_TO_SIZE(g_hash_table_lookup(objs, ko)) + 1));
        }
    }
}

typedef struct PgEntry {
    const char *key;
    uint64_t count;
} PgEntry;

static gint pg_cmp(gconstpointer a, gconstpointer b)
{
    const PgEntry *x = a, *y = b;
    return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
}

static gint pg_thread_cmp(gconstpointer a, gconstpointer b)
{
    const PgThread *x = a, *y = b;
    return x->run < y->run ? 1 : x->run > y->run ? -1 : 0;
}

static void pg_hex(FILE *f, const char *kind, uint32_t va, uint32_t len)
{
    uint8_t b[64];
    for (uint32_t o = 0; o < len; o += sizeof(b)) {
        const uint32_t n = MIN((uint32_t)sizeof(b), len - o);
        if (!pg_read(va + o, b, n)) {
            continue;
        }
        fprintf(f, "%s 0x%08x ", kind, va + o);
        for (uint32_t j = 0; j < n; j++) {
            fprintf(f, "%02x", b[j]);
        }
        fprintf(f, "\n");
    }
}

/* For reading D3D's flip and vblank code offline (NNshi: Blade II and
 * Midtown Madness 3 keep 30 fps with no present interval of 2 found): the
 * D3D section's code; the value of every dword of the image its code reads
 * or compares by absolute address; and 16 KB around the object waited on
 * most (the D3D device's event, the device around it) */
static void pg_dump_d3d(FILE *f)
{
    g_autoptr(GHashTable) globals = g_hash_table_new(NULL, NULL);
    for (int i = 0; i < ngsec; i++) {
        if (strcmp(gsec[i].name, "D3D")) {
            continue;
        }
        const uint32_t n = MIN(gsec[i].vsize, 512u * 1024);
        g_autofree uint8_t *c = g_malloc(n);
        if (!pg_read(gsec[i].va, c, n)) {
            continue;
        }
        fprintf(f, "# D3D code, 64 bytes a line\n");
        pg_hex(f, "d3d", gsec[i].va, n);
        for (uint32_t j = 0; j + 6 <= n; j++) {
            uint32_t abs = 0;
            if (c[j] == 0xa1 || c[j] == 0xa3) {        /* mov eax,[abs] / mov [abs],eax */
                abs = ldl_le_p(c + j + 1);
            } else if ((c[j] == 0x8b || c[j] == 0x89 || c[j] == 0x3b ||
                        c[j] == 0x39 || c[j] == 0x83 || c[j] == 0xff ||
                        c[j] == 0xc7 || c[j] == 0x81) &&
                       (c[j + 1] & 0xc7) == 0x05) {
                abs = ldl_le_p(c + j + 2);
            }
            if (abs && !(abs & 3) && !pg_section(abs) && abs >= 0x10000 &&
                abs < 0x04000000) {
                g_hash_table_add(globals, GSIZE_TO_POINTER((gsize)abs));
            }
        }
    }
    GHashTableIter it;
    gpointer k, v;
    fprintf(f, "# dwords D3D's code reads by absolute address, their values\n");
    g_hash_table_iter_init(&it, globals);
    while (g_hash_table_iter_next(&it, &k, NULL)) {
        uint32_t a = GPOINTER_TO_SIZE(k), val;
        if (pg_read(a, &val, 4)) {
            fprintf(f, "global 0x%08x 0x%08x\n", a, val);
        }
    }
    uint32_t best = 0, best_n = 0;
    g_hash_table_iter_init(&it, objs);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        fprintf(f, "waitobj 0x%08x %u\n", (uint32_t)GPOINTER_TO_SIZE(k),
                (unsigned)GPOINTER_TO_SIZE(v));
        if (GPOINTER_TO_SIZE(v) > best_n) {
            best_n = GPOINTER_TO_SIZE(v);
            best = GPOINTER_TO_SIZE(k);
        }
    }
    if (best) {
        const uint32_t lo = (best & ~0xfffu) - 0x3000;
        fprintf(f, "# 16 KB around wait object 0x%08x\n", best);
        pg_hex(f, "mem", lo, 0x4000);
    }
}

/* Every E8 call from a non-Bink section into a BINK* section, with 48
 * bytes before and 16 after it, and the function it calls (NNshi: The Two
 * Towers' FMVs advance once per game frame, so the 60 fps patch speeds them
 * up; the movie's frame step is one of these calls) */
static void pg_dump_bink_calls(FILE *f)
{
    bool any = false;
    for (int i = 0; i < ngsec; i++) {
        if (!strncmp(gsec[i].name, "BINK", 4)) {
            any = true;
        }
    }
    if (!any) {
        return;
    }
    fprintf(f, "# calls into Bink: call site, section, target, its section, "
            "48 bytes before|the call and 16 after\n");
    for (int i = 0; i < ngsec; i++) {
        if (!strncmp(gsec[i].name, "BINK", 4)) {
            continue;
        }
        const uint32_t n = MIN(gsec[i].vsize, 8u * 1024 * 1024);
        g_autofree uint8_t *c = g_malloc(n);
        if (!pg_read(gsec[i].va, c, n)) {
            continue;
        }
        for (uint32_t j = 48; j + 5 + 16 <= n; j++) {
            if (c[j] != 0xe8) {
                continue;
            }
            const uint32_t at = gsec[i].va + j;
            const uint32_t to = at + 5 + ldl_le_p(c + j + 1);
            const PgSection *t = pg_section(to);
            if (!t || strncmp(t->name, "BINK", 4)) {
                continue;
            }
            fprintf(f, "binkcall 0x%08x %s 0x%08x %s ", at, gsec[i].name, to,
                    t->name);
            for (uint32_t k = j - 48; k < j; k++) {
                fprintf(f, "%02x", c[k]);
            }
            fprintf(f, "|");
            for (uint32_t k = j; k < j + 5 + 16; k++) {
                fprintf(f, "%02x", c[k]);
            }
            fprintf(f, "\n");
        }
    }
}

/* Every float 1.0 in the XBE's data sections (.rdata, .data*) with a small count (1 to 8)
 * in the dword after it or a pointer into the code before it, with the
 * bytes around it, and every place in the code that has its address, or
 * the address of one of the three dwords before it (a table's start), as
 * a 4-byte operand, with the code around that (NNshi: From Software's games
 * step their world by 1.0 a frame, Otogi's 60 FPS patch halves it in a
 * table where 2 follows; Murakumo and Metal Wolf Chaos keep theirs where
 * Tick Rate does not find it) */
#define PG_STEPS 400
#define PG_STEP_REFS 3000
static void pg_dump_steps(FILE *f)
{
    uint32_t hdr[0x178 / 4];
    if (!pg_read(0x10000, hdr, sizeof(hdr)) || hdr[0] != 0x48454258) {
        return;
    }
    g_autoptr(GHashTable) want = g_hash_table_new(NULL, NULL);
    int nsteps = 0;
    const uint32_t n = hdr[0x11c / 4], at = hdr[0x120 / 4];
    fprintf(f, "# float 1.0 in data: address, section, 32 bytes before|16 "
            "from it\n");
    for (uint32_t i = 0; i < n && i < 64 && nsteps < PG_STEPS; i++) {
        uint32_t sh[14];
        char name[9] = { 0 };
        if (!pg_read(at + i * 56, sh, sizeof(sh))) {
            continue;
        }
        pg_read(sh[5], name, sizeof(name) - 1);
        /* the game's data: .rdata, .data, .data1 (they can be marked
         * executable as well, so the flags do not tell them apart) */
        if (name[0] != '.' || !strcmp(name, ".text")) {
            continue;
        }
        for (int k = 0; k < 8; k++) {
            if (name[k] && (name[k] < 33 || name[k] > 126)) {
                name[k] = '?';
            }
        }
        const uint32_t va = sh[1] & ~3u, len = MIN(sh[2], 16u * 1024 * 1024);
        for (uint32_t o = 0; o + 4096 <= len + 4095 && nsteps < PG_STEPS;
             o += 4096) {
            uint8_t b[4096 + 48];
            const uint32_t chunk = MIN(4096u, len - o);
            /* 32 before and 16 after the page, where readable */
            memset(b, 0, sizeof(b));
            if (!pg_read(va + o, b + 32, chunk)) {
                continue;
            }
            pg_read(va + o - 32, b, 32);
            pg_read(va + o + chunk, b + 32 + chunk, 16);
            for (uint32_t j = 0; j + 4 <= chunk && nsteps < PG_STEPS; j += 4) {
                const uint8_t *d = b + 32 + j;
                if (ldl_le_p(d) != 0x3f800000) {
                    continue;
                }
                const uint32_t next = ldl_le_p(d + 4), prev = ldl_le_p(d - 4);
                if (!(next >= 1 && next <= 8) && !pg_section(prev)) {
                    continue;
                }
                const uint32_t a = va + o + j;
                nsteps++;
                for (int k = 0; k < 4; k++) {
                    g_hash_table_insert(want, GSIZE_TO_POINTER((gsize)(a - 4 * k)),
                                        GSIZE_TO_POINTER((gsize)a));
                }
                fprintf(f, "step 0x%08x %s ", a, name);
                for (int k = -32; k < 0; k++) {
                    fprintf(f, "%02x", d[k]);
                }
                fprintf(f, "|");
                for (int k = 0; k < 16; k++) {
                    fprintf(f, "%02x", d[k]);
                }
                fprintf(f, "\n");
            }
        }
    }
    if (!nsteps) {
        return;
    }
    fprintf(f, "# code with a step's address (or one up to 12 bytes before "
            "it) as an operand: step, where, offset, 24 bytes before|24 from "
            "the operand\n");
    int refs = 0;
    for (int i = 0; i < ngsec && refs < PG_STEP_REFS; i++) {
        if (!strncmp(gsec[i].name, ".data", 5) || !strcmp(gsec[i].name, ".rdata")) {
            continue; /* code only */
        }
        const uint32_t len = MIN(gsec[i].vsize, 8u * 1024 * 1024);
        g_autofree uint8_t *c = g_malloc(len);
        if (!pg_read(gsec[i].va, c, len)) {
            continue;
        }
        for (uint32_t j = 24; j + 24 <= len && refs < PG_STEP_REFS; j++) {
            const uint32_t v = ldl_le_p(c + j);
            gpointer step;
            if (!g_hash_table_lookup_extended(want, GSIZE_TO_POINTER((gsize)v),
                                              NULL, &step)) {
                continue;
            }
            const uint32_t sa = GPOINTER_TO_SIZE(step);
            fprintf(f, "stepref 0x%08x 0x%08x -%u ", sa, gsec[i].va + j,
                    sa - v);
            for (uint32_t k = j - 24; k < j; k++) {
                fprintf(f, "%02x", c[k]);
            }
            fprintf(f, "|");
            for (uint32_t k = j; k < j + 24; k++) {
                fprintf(f, "%02x", c[k]);
            }
            fprintf(f, "\n");
            refs++;
        }
    }
}

/* Every place in .text that puts the number 30 into a register or memory as
 * an immediate (push 30, mov r32,30, mov [mem],30, cmp r/m,30), with the code
 * around it (NNshi: Black's PS2 60 fps patch turns li 30 into li 60 for its
 * tick; an immediate is never read as data, so Tick Rate cannot see it) */
#define PG_IMM30 1500
static void pg_dump_imm30(FILE *f)
{
    int n = 0;
    fprintf(f, "# immediates 30 in .text: where, kind, 24 bytes before|24 from the instruction\n");
    for (int i = 0; i < ngsec && n < PG_IMM30; i++) {
        if (strcmp(gsec[i].name, ".text")) {
            continue;
        }
        const uint32_t len = MIN(gsec[i].vsize, 8u * 1024 * 1024);
        g_autofree uint8_t *c = g_malloc(len);
        if (!pg_read(gsec[i].va, c, len)) {
            continue;
        }
        for (uint32_t j = 24; j + 24 <= len && n < PG_IMM30; j++) {
            const char *kind = NULL;
            if (c[j] == 0x6a && c[j + 1] == 0x1e) {
                kind = "push";
            } else if (c[j] >= 0xb8 && c[j] <= 0xbf && ldl_le_p(c + j + 1) == 30) {
                kind = "mov-r32";
            } else if (c[j] == 0xc7 && (c[j + 1] & 0xc0) == 0x40 && (c[j + 1] & 7) != 4 && ldl_le_p(c + j + 3) == 30) {
                kind = "mov-[r+d8]";
            } else if (c[j] == 0xc7 && c[j + 1] == 0x05 && ldl_le_p(c + j + 6) == 30) {
                kind = "mov-[abs]";
            } else if (c[j] == 0x83 && (c[j + 1] & 0x38) == 0x38 && (c[j + 1] & 0xc0) == 0xc0 && c[j + 2] == 0x1e) {
                kind = "cmp-r32";
            }
            if (!kind) {
                continue;
            }
            fprintf(f, "imm30 0x%08x %s ", gsec[i].va + j, kind);
            for (uint32_t k = j - 24; k < j; k++) {
                fprintf(f, "%02x", c[k]);
            }
            fprintf(f, "|");
            for (uint32_t k = j; k < j + 24; k++) {
                fprintf(f, "%02x", c[k]);
            }
            fprintf(f, "\n");
            n++;
        }
    }
}

/* The section to the file (f may be NULL), the summary to the log; then
 * everything freed */
void xemu_lr_prof_guest_report(XemuLrProfLog log, FILE *f)
{
    if (!chains) {
        return;
    }
    log("vCPU profile: guest waits: %" PRIu64 " samples read, idle thread "
        "%" PRIu64 ", kernel %" PRIu64 ", KPCR not readable %" PRIu64 ", %d "
        "threads\n", g_samples, g_idle, g_kernel, g_kpcr_bad, nthreads);
    if (f) {
        GArray *a = g_array_new(FALSE, FALSE, sizeof(PgEntry));
        GHashTableIter it;
        gpointer k, v;
        GHashTable *rets = g_hash_table_new(NULL, NULL);

        fprintf(f, "# xemu guest waits: %" PRIu64 " vCPU samples read, idle "
                "thread %" PRIu64 ", kernel %" PRIu64 ", KPCR not readable %"
                PRIu64 "\n", g_samples, g_idle, g_kernel, g_kpcr_bad);
        fprintf(f, "# thread: samples it ran, in the kernel, waiting (idle "
                "thread ran), stack unreadable\n");
        qsort(threads, nthreads, sizeof(threads[0]), pg_thread_cmp);
        for (int i = 0; i < nthreads; i++) {
            fprintf(f, "thread 0x%08x run %u kernel %u waiting %u "
                    "unreadable %u\n", threads[i].kthread, threads[i].run,
                    threads[i].kernel, threads[i].waiting,
                    threads[i].unreadable);
        }
        for (int i = 0; i < ngsec; i++) {
            fprintf(f, "section %s 0x%08x 0x%x\n", gsec[i].name, gsec[i].va,
                    gsec[i].vsize);
        }
        fprintf(f, "# wait/kernel thread count: the XBE's return addresses, "
                "innermost call first\n");
        g_hash_table_iter_init(&it, chains);
        while (g_hash_table_iter_next(&it, &k, &v)) {
            PgEntry e = { k, GPOINTER_TO_SIZE(v) };
            g_array_append_val(a, e);
        }
        g_array_sort(a, pg_cmp);
        for (unsigned i = 0; i < a->len; i++) {
            PgEntry *e = &g_array_index(a, PgEntry, i);
            /* "kind 0xthread chain" -> "kind 0xthread count chain" */
            const char *sp = strchr(e->key, ' ');
            const char *sp2 = sp ? strchr(sp + 1, ' ') : NULL;
            if (!sp2) {
                continue;
            }
            fprintf(f, "%.*s %" PRIu64 "%s\n", (int)(sp2 - e->key), e->key,
                    e->count, sp2);
            for (const char *p = sp2 + 1; i < PG_REPORT && *p == '0';) {
                uint32_t r = strtoul(p, NULL, 16);
                g_hash_table_add(rets, GSIZE_TO_POINTER((gsize)r));
                p = strchr(p, '>');
                if (!p) {
                    break;
                }
                p++;
            }
        }
        /* the bytes around each return address: the call is before it */
        g_hash_table_iter_init(&it, rets);
        while (g_hash_table_iter_next(&it, &k, NULL)) {
            uint32_t r = GPOINTER_TO_SIZE(k);
            /* 256 bytes before: the whole wait of a short function and the
             * padding before it (room for a patch, NNshi: The Two Towers'
             * FMVs) */
            uint8_t c[256 + 64];
            const PgSection *s = pg_section(r);
            if (!pg_read(r - 256, c, sizeof(c))) {
                continue;
            }
            fprintf(f, "retcode 0x%08x %s ", r, s ? s->name : "?");
            for (int j = 0; j < 256; j++) {
                fprintf(f, "%02x", c[j]);
            }
            fprintf(f, "|");
            for (int j = 256; j < (int)sizeof(c); j++) {
                fprintf(f, "%02x", c[j]);
            }
            fprintf(f, "\n");
        }
        g_hash_table_destroy(rets);
        g_array_free(a, TRUE);
        pg_dump_bink_calls(f);
        pg_dump_steps(f);
        pg_dump_imm30(f);
        pg_dump_d3d(f);
    }
    g_hash_table_destroy(chains);
    g_hash_table_destroy(callchk);
    g_hash_table_destroy(objs);
    chains = callchk = objs = NULL;
}
