/*
 * x86 direct CPU core: the guest's memory in the host's address space
 * (xd-host.h).
 *
 * Linux and Android: the RAM is a memfd, a page of the mirror an mmap() of
 * it, a fault a SIGSEGV. Windows: a pagefile section, a view replacing a
 * placeholder (Windows 10 1803, found at run time), a vectored exception.
 * Other hosts have no mirror: xd_host_init() says so.
 *
 * Everything is sized when the mirror is set up; nothing is allocated
 * after that.
 *
 * Threads. The guest's CPU thread maps, unmaps and flushes. Any thread may
 * make pages read-only (xd_mirror_protect: a device took the dirty bits of
 * RAM it watches), while the CPU thread maps. No locks: the CPU thread
 * publishes a page it mapped writable and then looks at the count of
 * protections, a protection counts itself and then looks at what is
 * published, so one of the two sees the other and the page ends
 * read-only. A protection that reads a page's place just before the CPU
 * thread unmaps it protects nothing: an unmapped page is one no protection
 * makes accessible.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "xd-host.h"

#include <stdlib.h>
#include <string.h>

#define XD_PAGES      0x100000u            /* the guest's 4 GiB */
#define XD_GUARD      0x80000000u          /* each side: [reg + disp32] */
#define XD_MAX_BLOCKS 32
/* RAM pages the mirror can show: 1 GiB of RAM (a Chihiro's media board)
 * and the ROMs */
#define XD_MAX_RAM_PAGES 0x50000u

#define V_WRITE 0x80000000u
#define V_SPLIT 0x40000000u                /* Windows: its own placeholder */
#define V_PAGE  0x3FFFFFFFu                /* RAM page + 1; 0: nothing */

/* Guest pages that can show one page of RAM at a time; one more takes
 * the place of the first (the Xbox shows RAM at two or three addresses) */
#define XD_SHOWN 4

/* The words two threads use: read and written whole, in program order
 * (x86 hosts only; a store that a load of another word must not pass is
 * followed by XD_FENCE) */
#if defined(_MSC_VER)
#include <intrin.h>
#define XD_AND(p, v)   ((unsigned int)_InterlockedAnd((long volatile *)(p), (long)(v)))
#define XD_OR(p, v)    ((unsigned int)_InterlockedOr((long volatile *)(p), (long)(v)))
#define XD_INC(p)      ((void)_InterlockedIncrement((long volatile *)(p)))
#define XD_GET(p)      (*(p))
#define XD_SET(p, v)   ((void)(*(p) = (v)))
#define XD_FENCE()     _mm_mfence()
#else
#define XD_AND(p, v)   __sync_fetch_and_and((p), (v))
#define XD_OR(p, v)    __sync_fetch_and_or((p), (v))
#define XD_INC(p)      ((void)__sync_add_and_fetch((p), 1))
#define XD_GET(p)      __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define XD_SET(p, v)   __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define XD_FENCE()     __sync_synchronize()
#endif

typedef struct XDRam {
    unsigned char *host;
    size_t size;
    unsigned int first;                    /* its first page's number */
#if defined(_WIN32)
    void *section;
#else
    int fd;
#endif
} XDRam;

static struct {
    int state;                             /* 0 not tried, 1 up, -1 none */
    const char *why;
    /* for the log: pages the host refused to map, the times every page
     * was unmapped to make room, the host's last error */
    unsigned long map_failures, full_flushes, os_error;
    unsigned char *reserve, *base;
    volatile unsigned int *vstate;         /* per guest page */
    volatile unsigned int *shown;          /* per RAM page: XD_SHOWN guest
                                              pages showing it, + 1 */
    volatile unsigned int epoch;           /* protections so far */
    unsigned int *mlist;                   /* guest pages mapped since the
                                              last flush (some unmapped) */
    unsigned int mcount;
    unsigned int ram_pages;
    XDRam ram[XD_MAX_BLOCKS];
    int nram;
    /* faults */
    const unsigned char *code_lo, *code_hi, *stub;
    XDFault *save;
} xd;

static int xd_os_setup(void);
static void xd_os_teardown(void);
static void *xd_os_ram_alloc(XDRam *r, size_t size);
static void xd_os_ram_free(XDRam *r);
static int xd_os_map(unsigned char *at, const XDRam *r, size_t off, int w);
static void xd_os_unmap(unsigned char *at);
static void xd_os_flush(void);
static void xd_os_readonly(unsigned char *at);

int xd_host_init(const char **why)
{
    if (xd.state == 0) {
        xd.state = -1;
        xd.vstate = (unsigned int *)calloc(XD_PAGES, sizeof(unsigned int));
        xd.mlist = (unsigned int *)calloc(XD_PAGES, sizeof(unsigned int));
        xd.shown = (unsigned int *)calloc((size_t)XD_MAX_RAM_PAGES * XD_SHOWN,
                                          sizeof(unsigned int));
        if (!xd.vstate || !xd.mlist || !xd.shown) {
            xd.why = "out of memory";
        } else if (xd_os_setup()) {
            xd.state = 1;
        }
    }
    if (why) {
        *why = xd.state > 0 ? NULL : xd.why;
    }
    return xd.state > 0;
}

void xd_host_exit(void)
{
    int i;

    if (xd.state <= 0) {
        return;
    }
    xd_mirror_flush();
    for (i = 0; i < xd.nram; i++) {
        if (xd.ram[i].size) {
            xd_os_ram_free(&xd.ram[i]);
        }
    }
    xd_os_teardown();
    free((void *)xd.vstate);
    free(xd.mlist);
    free((void *)xd.shown);
    memset(&xd, 0, sizeof(xd));
}

unsigned char *xd_mirror_base(void)
{
    return xd.base;
}

void *xd_ram_alloc(size_t size)
{
    XDRam *r;
    size_t pages = (size + 0xFFF) >> 12;
    void *p;

    if (xd.state <= 0 || xd.nram == XD_MAX_BLOCKS ||
        pages > XD_MAX_RAM_PAGES - xd.ram_pages) {
        return NULL;
    }
    r = &xd.ram[xd.nram];
    p = xd_os_ram_alloc(r, pages << 12);
    if (!p) {
        return NULL;
    }
    r->host = (unsigned char *)p;
    r->size = pages << 12;
    r->first = xd.ram_pages;
    xd.ram_pages += (unsigned int)pages;
    xd.nram++;
    return p;
}

int xd_ram_free(void *p, size_t size)
{
    int i;

    (void)size;
    for (i = 0; i < xd.nram; i++) {
        if (xd.ram[i].host == (unsigned char *)p) {
            /* its pages' numbers are not handed out again: blocks are
             * freed when the machine goes, the mirror with them */
            xd_mirror_flush();
            xd_os_ram_free(&xd.ram[i]);
            xd.ram[i].host = NULL;
            xd.ram[i].size = 0;
            return 1;
        }
    }
    return 0;
}

static const XDRam *xd_ram_of(const void *host)
{
    const unsigned char *h = (const unsigned char *)host;
    int i;

    for (i = 0; i < xd.nram; i++) {
        if (xd.ram[i].size && h >= xd.ram[i].host &&
            (size_t)(h - xd.ram[i].host) < xd.ram[i].size) {
            return &xd.ram[i];
        }
    }
    return NULL;
}

unsigned int xd_mirror_epoch(void)
{
    return XD_GET(&xd.epoch);
}

int xd_mirror_map(unsigned int vpage, const void *host, int writable,
                  unsigned int epoch)
{
    const XDRam *r = xd_ram_of(host);
    volatile unsigned int *shown;
    unsigned int rpage, vs, i;
    unsigned char *at;
    size_t off;
    int got;

    if (!r || vpage >= XD_PAGES) {
        return 0;
    }
    off = (size_t)((const unsigned char *)host - r->host) & ~(size_t)0xFFF;
    rpage = r->first + (unsigned int)(off >> 12);
    at = xd.base + ((size_t)vpage << 12);
    vs = XD_GET(&xd.vstate[vpage]);
    if ((vs & V_PAGE) && (vs & V_PAGE) != rpage + 1) {
        xd_mirror_unmap(vpage);
        vs = XD_GET(&xd.vstate[vpage]);
    }
    if (!(vs & V_PAGE) && xd.mcount == XD_PAGES) {
        /* the list of mapped pages is full of pages unmapped since */
        xd_mirror_flush();
        vs = XD_GET(&xd.vstate[vpage]);
    }
    got = xd_os_map(at, r, off, writable);
    if (got < 0) {
        /* the host is out of mappings: with none, there is room */
        xd.full_flushes++;
        xd_mirror_flush();
        vs = XD_GET(&xd.vstate[vpage]);
        got = xd_os_map(at, r, off, writable);
    }
    if (got <= 0) {
        /* (this page is run another way; the others stay) */
        xd.map_failures++;
        return 0;
    }
    if (!(vs & V_PAGE)) {
        shown = &xd.shown[(size_t)rpage * XD_SHOWN];
        for (i = 0; i < XD_SHOWN && XD_GET(&shown[i]); i++) {
        }
        if (i == XD_SHOWN) {
            unsigned int old = XD_GET(&shown[0]) - 1;

            XD_SET(&shown[0], 0);
            xd_os_unmap(xd.base + ((size_t)old << 12));
            XD_AND(&xd.vstate[old], V_SPLIT);
            i = 0;
        }
        XD_SET(&xd.vstate[vpage],
               (XD_GET(&xd.vstate[vpage]) & V_SPLIT) | (rpage + 1));
        XD_SET(&shown[i], vpage + 1);
        xd.mlist[xd.mcount++] = vpage;
    }
    if (writable) {
        XD_OR(&xd.vstate[vpage], V_WRITE);
        XD_FENCE();
        if (XD_GET(&xd.epoch) != epoch) {
            /* a protection since the caller looked: it may have missed
             * this page */
            XD_AND(&xd.vstate[vpage], ~V_WRITE);
            xd_os_readonly(at);
        }
    }
    return 1;
}

void xd_mirror_counts(unsigned long *map_failures,
                      unsigned long *full_flushes, unsigned long *os_error)
{
    *map_failures = xd.map_failures;
    *full_flushes = xd.full_flushes;
    *os_error = xd.os_error;
}

void xd_mirror_unmap(unsigned int vpage)
{
    unsigned int vs, i;

    if (xd.state <= 0 || vpage >= XD_PAGES) {
        return;
    }
    vs = XD_GET(&xd.vstate[vpage]);
    if (vs & V_PAGE) {
        volatile unsigned int *shown =
            &xd.shown[(size_t)((vs & V_PAGE) - 1) * XD_SHOWN];

        for (i = 0; i < XD_SHOWN; i++) {
            if (XD_GET(&shown[i]) == vpage + 1) {
                XD_SET(&shown[i], 0);
            }
        }
        xd_os_unmap(xd.base + ((size_t)vpage << 12));
        XD_AND(&xd.vstate[vpage], V_SPLIT);
    }
}

void xd_mirror_unmap_ram(const void *host, size_t len)
{
    const unsigned char *h = (const unsigned char *)host;
    int i;
    unsigned int k;

    if (xd.state <= 0 || !xd.mcount || !len) {
        return;
    }
    for (i = 0; i < xd.nram; i++) {
        const XDRam *r = &xd.ram[i];
        size_t lo, hi, p;

        if (!r->size || h + len <= r->host || h >= r->host + r->size) {
            continue;
        }
        lo = h > r->host ? (size_t)(h - r->host) : 0;
        hi = (size_t)(h + len - r->host);
        if (hi > r->size) {
            hi = r->size;
        }
        for (p = lo >> 12; p < (hi + 0xFFF) >> 12; p++) {
            volatile unsigned int *shown =
                &xd.shown[(size_t)(r->first + p) * XD_SHOWN];

            for (k = 0; k < XD_SHOWN; k++) {
                unsigned int v = XD_GET(&shown[k]);

                if (v) {
                    xd_mirror_unmap(v - 1);
                }
            }
        }
    }
}

void xd_mirror_flush(void)
{
    unsigned int i, k;

    if (xd.state <= 0 || !xd.mcount) {
        return;
    }
    xd_os_flush();
    for (i = 0; i < xd.mcount; i++) {
        unsigned int vpage = xd.mlist[i];
        unsigned int vs = XD_GET(&xd.vstate[vpage]);

        if (vs & V_PAGE) {
            volatile unsigned int *shown =
                &xd.shown[(size_t)((vs & V_PAGE) - 1) * XD_SHOWN];

            for (k = 0; k < XD_SHOWN; k++) {
                XD_SET(&shown[k], 0);
            }
            XD_AND(&xd.vstate[vpage], V_SPLIT);
        }
    }
    xd.mcount = 0;
}

void xd_mirror_protect(const void *host, size_t len)
{
    const unsigned char *h = (const unsigned char *)host;
    int i;
    unsigned int k;

    if (xd.state <= 0 || !len) {
        return;
    }
    XD_INC(&xd.epoch);
    for (i = 0; i < xd.nram; i++) {
        const XDRam *r = &xd.ram[i];
        size_t lo, hi, p;

        if (!r->size || h + len <= r->host || h >= r->host + r->size) {
            continue;
        }
        lo = h > r->host ? (size_t)(h - r->host) : 0;
        hi = (size_t)(h + len - r->host);
        if (hi > r->size) {
            hi = r->size;
        }
        for (p = lo >> 12; p < (hi + 0xFFF) >> 12; p++) {
            volatile unsigned int *shown =
                &xd.shown[(size_t)(r->first + p) * XD_SHOWN];

            for (k = 0; k < XD_SHOWN; k++) {
                unsigned int v = XD_GET(&shown[k]);

                if (v && (XD_AND(&xd.vstate[v - 1], ~V_WRITE) & V_WRITE)) {
                    xd_os_readonly(xd.base + ((size_t)(v - 1) << 12));
                }
            }
        }
    }
}

int xd_mirror_busy(void)
{
    return xd.mcount != 0;
}

void xd_fault_arm(const void *code_lo, const void *code_hi, const void *stub,
                  XDFault *save)
{
    xd.code_lo = (const unsigned char *)code_lo;
    xd.code_hi = (const unsigned char *)code_hi;
    xd.stub = (const unsigned char *)stub;
    xd.save = save;
}

#if (defined(__linux__) && defined(__x86_64__)) || \
    (defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__)))
/* Whether a fault at addr from code at pc is the mirror's */
static int xd_fault_ours(const unsigned char *addr, const unsigned char *pc)
{
    return xd.save && addr >= xd.reserve &&
           (xd_u64)(addr - xd.reserve) < (xd_u64)XD_PAGES * 4096u +
                                         2 * (xd_u64)XD_GUARD &&
           pc >= xd.code_lo && pc < xd.code_hi;
}

/* Whether a fault that is not the mirror's is still a block's: the
 * blocks' code keeps the mirror's base in R13, and nothing else in the
 * code buffer does. */
static int xd_fault_block(const unsigned char *pc, xd_u64 r13)
{
    return xd.save && pc >= xd.code_lo && pc < xd.code_hi &&
           r13 == (xd_u64)(size_t)xd.base;
}
#endif

static void s8(unsigned char **p, unsigned int v)
{
    *(*p)++ = (unsigned char)v;
}

static void s64(unsigned char **p, xd_u64 v)
{
    int i;

    for (i = 0; i < 8; i++) {
        s8(p, (unsigned int)(v >> (8 * i)) & 0xFF);
    }
}

static void s32(unsigned char **p, unsigned int v)
{
    int i;

    for (i = 0; i < 4; i++) {
        s8(p, (v >> (8 * i)) & 0xFF);
    }
}

/* cmp byte [r14 + off], 0; je over (its displacement's place returned) */
static unsigned char *s_fp_live(unsigned char **p, int off)
{
    s8(p, 0x41);
    s8(p, 0x80);
    s8(p, 0xBE);
    s32(p, (unsigned int)off);
    s8(p, 0);
    s8(p, 0x74);
    s8(p, 0);
    return *p - 1;
}

unsigned int xd_fault_stub_emit(unsigned char *out, const XDFault *save,
                                const void *fn, int win64,
                                const void *fp_area, int fp_live_off,
                                unsigned int host_fcw_off,
                                unsigned int host_mxcsr_off, int avx)
{
    unsigned char *p = out;
    unsigned char *over;
    unsigned int r;
    int off;

    if (fp_area) {
        /* mov r11, area; fxsave [r11]; fninit; fldcw [r11 + fcw];
         * ldmxcsr [r11 + mxcsr] */
        over = s_fp_live(&p, fp_live_off);
        s8(&p, 0x49);
        s8(&p, 0xBB);
        s64(&p, (xd_u64)(size_t)fp_area);
        s8(&p, 0x41);
        s8(&p, 0x0F);
        s8(&p, 0xAE);
        s8(&p, 0x03);
        s8(&p, 0xDB);
        s8(&p, 0xE3);
        s8(&p, 0x41);
        s8(&p, 0xD9);
        s8(&p, 0xAB);
        s32(&p, host_fcw_off);
        s8(&p, 0x41);
        s8(&p, 0x0F);
        s8(&p, 0xAE);
        s8(&p, 0x93);
        s32(&p, host_mxcsr_off);
        *over = (unsigned char)(p - over - 1);
    }
    /* mov rdi / rcx, r14; mov rax, fn; call rax */
    s8(&p, 0x4C);
    s8(&p, 0x89);
    s8(&p, win64 ? 0xF1 : 0xF7);
    s8(&p, 0x48);
    s8(&p, 0xB8);
    s64(&p, (xd_u64)(size_t)fn);
    s8(&p, 0xFF);
    s8(&p, 0xD0);
    if (fp_area) {
        /* back into the block: mov r11, area; vzeroupper; fxrstor [r11] */
        over = s_fp_live(&p, fp_live_off);
        if (avx) {
            s8(&p, 0xC5);
            s8(&p, 0xF8);
            s8(&p, 0x77);
        }
        s8(&p, 0x49);
        s8(&p, 0xBB);
        s64(&p, (xd_u64)(size_t)fp_area);
        s8(&p, 0x41);
        s8(&p, 0x0F);
        s8(&p, 0xAE);
        s8(&p, 0x0B);
        *over = (unsigned char)(p - over - 1);
    }
    /* mov r11, save; push [r11 + rip]; push [r11 + rflags]; popfq */
    s8(&p, 0x49);
    s8(&p, 0xBB);
    s64(&p, (xd_u64)(size_t)save);
    off = (int)offsetof(XDFault, rip);
    s8(&p, 0x41);
    s8(&p, 0xFF);
    s8(&p, 0xB3);
    s8(&p, (unsigned int)off);
    s8(&p, (unsigned int)off >> 8);
    s8(&p, 0);
    s8(&p, 0);
    off = (int)offsetof(XDFault, rflags);
    s8(&p, 0x41);
    s8(&p, 0xFF);
    s8(&p, 0xB3);
    s8(&p, (unsigned int)off);
    s8(&p, (unsigned int)off >> 8);
    s8(&p, 0);
    s8(&p, 0);
    s8(&p, 0x9D);
    /* every register but rsp, r11 last: mov r, [r11 + 8 * r] */
    for (r = 0; r < 16; r++) {
        if (r == 4 || r == 11) {
            continue;
        }
        s8(&p, 0x49 | ((r >> 3) << 2));
        s8(&p, 0x8B);
        s8(&p, 0x43 | ((r & 7) << 3));
        s8(&p, 8 * r);
    }
    s8(&p, 0x4D);
    s8(&p, 0x8B);
    s8(&p, 0x5B);
    s8(&p, 8 * 11);
    /* ret: to the pushed rip */
    s8(&p, 0xC3);
    return (unsigned int)(p - out);
}

/* ------------------------------------------------------------------ */
#if defined(__linux__) && defined(__x86_64__)

#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>

static struct sigaction xd_old_segv, xd_old_bus, xd_old_fpe;
static int xd_void_fd = -1;   /* an empty file: no page of it can be read */

static void xd_segv(int sig, siginfo_t *info, void *ctx)
{
    ucontext_t *uc = (ucontext_t *)ctx;
    greg_t *g = uc->uc_mcontext.gregs;

    int mirror = sig != SIGFPE &&
                 xd_fault_ours((const unsigned char *)info->si_addr,
                               (const unsigned char *)(size_t)g[REG_RIP]);

    if (mirror || xd_fault_block((const unsigned char *)(size_t)g[REG_RIP],
                                 (xd_u64)g[REG_R13])) {
        XDFault *f = xd.save;

        f->gpr[0] = (xd_u64)g[REG_RAX];
        f->gpr[1] = (xd_u64)g[REG_RCX];
        f->gpr[2] = (xd_u64)g[REG_RDX];
        f->gpr[3] = (xd_u64)g[REG_RBX];
        f->gpr[4] = (xd_u64)g[REG_RSP];
        f->gpr[5] = (xd_u64)g[REG_RBP];
        f->gpr[6] = (xd_u64)g[REG_RSI];
        f->gpr[7] = (xd_u64)g[REG_RDI];
        f->gpr[8] = (xd_u64)g[REG_R8];
        f->gpr[9] = (xd_u64)g[REG_R9];
        f->gpr[10] = (xd_u64)g[REG_R10];
        f->gpr[11] = (xd_u64)g[REG_R11];
        f->gpr[12] = (xd_u64)g[REG_R12];
        f->gpr[13] = (xd_u64)g[REG_R13];
        f->gpr[14] = (xd_u64)g[REG_R14];
        f->gpr[15] = (xd_u64)g[REG_R15];
        f->rip = (xd_u64)g[REG_RIP];
        f->rflags = (xd_u64)g[REG_EFL];
        f->addr = (xd_u64)(size_t)info->si_addr;
        f->write = (g[REG_ERR] & 2) != 0;
        f->other = !mirror;
        g[REG_RIP] = (greg_t)(size_t)xd.stub;
        return;
    }
    /* someone else's: theirs to handle, or the default's */
    {
        const struct sigaction *old = sig == SIGBUS ? &xd_old_bus :
                                      sig == SIGFPE ? &xd_old_fpe :
                                                      &xd_old_segv;

        if (old->sa_flags & SA_SIGINFO) {
            old->sa_sigaction(sig, info, ctx);
        } else if (old->sa_handler == SIG_IGN) {
            return;
        } else if (old->sa_handler != SIG_DFL) {
            old->sa_handler(sig);
        } else {
            signal(sig, SIG_DFL);
        }
    }
}

static int xd_memfd(const char *name)
{
#ifdef SYS_memfd_create
    return (int)syscall(SYS_memfd_create, name, 1u /* MFD_CLOEXEC */);
#else
    (void)name;
    return -1;
#endif
}

static int xd_os_setup(void)
{
    size_t len = (size_t)XD_PAGES * 4096u + 2 * (size_t)XD_GUARD;
    struct sigaction sa;
    void *p;

    /* The mirror with nothing mapped is a view of an empty file: whatever
     * its protection, an access faults (SIGBUS) */
    xd_void_fd = xd_memfd("parallel-xbox-void");
    if (xd_void_fd < 0) {
        xd.why = "no memfd_create";
        return 0;
    }
    p = mmap(NULL, len, PROT_NONE, MAP_SHARED | MAP_NORESERVE, xd_void_fd, 0);
    if (p == MAP_FAILED) {
        close(xd_void_fd);
        xd.why = "no address space for the guest's 4 GiB";
        return 0;
    }
    xd.reserve = (unsigned char *)p;
    xd.base = xd.reserve + XD_GUARD;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = xd_segv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, &xd_old_segv) ||
        sigaction(SIGBUS, &sa, &xd_old_bus) ||
        sigaction(SIGFPE, &sa, &xd_old_fpe)) {
        munmap(p, len);
        xd.why = "no signal handler";
        return 0;
    }
    return 1;
}

/* The handlers that were there, unless someone has replaced these since */
static void xd_sig_restore(int sig, const struct sigaction *old)
{
    struct sigaction now;

    if (!sigaction(sig, NULL, &now) && (now.sa_flags & SA_SIGINFO) &&
        now.sa_sigaction == xd_segv) {
        sigaction(sig, old, NULL);
    }
}

static void xd_os_teardown(void)
{
    xd_sig_restore(SIGSEGV, &xd_old_segv);
    xd_sig_restore(SIGBUS, &xd_old_bus);
    xd_sig_restore(SIGFPE, &xd_old_fpe);
    munmap(xd.reserve, (size_t)XD_PAGES * 4096u + 2 * (size_t)XD_GUARD);
    close(xd_void_fd);
    xd_void_fd = -1;
}

static void *xd_os_ram_alloc(XDRam *r, size_t size)
{
    void *p;
    int fd = xd_memfd("parallel-xbox-ram");

    if (fd < 0) {
        return NULL;
    }
    if (ftruncate(fd, (off_t)size)) {
        close(fd);
        return NULL;
    }
    p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        close(fd);
        return NULL;
    }
    r->fd = fd;
    return p;
}

static void xd_os_ram_free(XDRam *r)
{
    munmap(r->host, r->size);
    close(r->fd);
}

static int xd_os_map(unsigned char *at, const XDRam *r, size_t off, int w)
{
    if (mmap(at, 4096, PROT_READ | (w ? PROT_WRITE : 0),
             MAP_SHARED | MAP_FIXED, r->fd, (off_t)off) != MAP_FAILED) {
        return 1;
    }
    xd.os_error = (unsigned long)errno;
    /* (vm.max_map_count: unmapping everything makes room) */
    return errno == ENOMEM ? -1 : 0;
}

static void xd_os_unmap(unsigned char *at)
{
    mmap(at, 4096, PROT_NONE, MAP_SHARED | MAP_NORESERVE | MAP_FIXED,
         xd_void_fd, (off_t)(at - xd.reserve));
}

static void xd_os_flush(void)
{
    mmap(xd.base, (size_t)XD_PAGES * 4096u, PROT_NONE,
         MAP_SHARED | MAP_NORESERVE | MAP_FIXED, xd_void_fd,
         (off_t)(xd.base - xd.reserve));
}

static void xd_os_readonly(unsigned char *at)
{
    mprotect(at, 4096, PROT_READ);
}

/* ------------------------------------------------------------------ */
#elif defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))

#include <windows.h>

/* Windows 10 1803's, by their values: older SDKs do not have them */
#define XD_MEM_REPLACE_PLACEHOLDER  0x00004000u
#define XD_MEM_RESERVE_PLACEHOLDER  0x00040000u
#define XD_MEM_PRESERVE_PLACEHOLDER 0x00000002u

typedef void *(WINAPI *XDVirtualAlloc2)(HANDLE, void *, SIZE_T, ULONG, ULONG,
                                        void *, ULONG);
typedef void *(WINAPI *XDMapViewOfFile3)(HANDLE, HANDLE, void *, ULONG64,
                                         SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL (WINAPI *XDUnmapViewOfFile2)(HANDLE, void *, ULONG);

static XDVirtualAlloc2 xd_valloc2;
static XDMapViewOfFile3 xd_mapview3;
static XDUnmapViewOfFile2 xd_unmapview2;

static LONG CALLBACK xd_veh(EXCEPTION_POINTERS *ep)
{
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    CONTEXT *c = ep->ContextRecord;

    int mirror = er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
                 er->NumberParameters >= 2 &&
                 xd_fault_ours(
                     (const unsigned char *)er->ExceptionInformation[1],
                     (const unsigned char *)c->Rip);

    /* (a general protection fault is an access violation of no address
     * the mirror has) */
    if (mirror ||
        ((er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
          er->ExceptionCode == EXCEPTION_INT_DIVIDE_BY_ZERO ||
          er->ExceptionCode == EXCEPTION_INT_OVERFLOW) &&
         xd_fault_block((const unsigned char *)c->Rip, c->R13))) {
        XDFault *f = xd.save;

        f->gpr[0] = c->Rax;
        f->gpr[1] = c->Rcx;
        f->gpr[2] = c->Rdx;
        f->gpr[3] = c->Rbx;
        f->gpr[4] = c->Rsp;
        f->gpr[5] = c->Rbp;
        f->gpr[6] = c->Rsi;
        f->gpr[7] = c->Rdi;
        f->gpr[8] = c->R8;
        f->gpr[9] = c->R9;
        f->gpr[10] = c->R10;
        f->gpr[11] = c->R11;
        f->gpr[12] = c->R12;
        f->gpr[13] = c->R13;
        f->gpr[14] = c->R14;
        f->gpr[15] = c->R15;
        f->rip = c->Rip;
        f->rflags = c->EFlags;
        f->addr = mirror ? er->ExceptionInformation[1] : 0;
        f->write = mirror && er->ExceptionInformation[0] == 1;
        f->other = !mirror;
        c->Rip = (DWORD64)(size_t)xd.stub;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static PVOID xd_veh_handle;

static int xd_os_setup(void)
{
    HMODULE k = GetModuleHandleA("kernelbase.dll");
    size_t len = (size_t)XD_PAGES * 4096u + 2 * (size_t)XD_GUARD;

    if (k) {
        xd_valloc2 = (XDVirtualAlloc2)GetProcAddress(k, "VirtualAlloc2");
        xd_mapview3 = (XDMapViewOfFile3)GetProcAddress(k, "MapViewOfFile3");
        xd_unmapview2 = (XDUnmapViewOfFile2)GetProcAddress(
                            k, "UnmapViewOfFile2");
    }
    if (!xd_valloc2 || !xd_mapview3 || !xd_unmapview2) {
        xd.why = "Windows 10 1803 or newer is needed";
        return 0;
    }
    xd.reserve = (unsigned char *)xd_valloc2(
                     NULL, NULL, len, MEM_RESERVE | XD_MEM_RESERVE_PLACEHOLDER,
                     PAGE_NOACCESS, NULL, 0);
    if (!xd.reserve) {
        xd.why = "no address space for the guest's 4 GiB";
        return 0;
    }
    xd.base = xd.reserve + XD_GUARD;
    xd_veh_handle = AddVectoredExceptionHandler(1, xd_veh);
    if (!xd_veh_handle) {
        xd.why = "no exception handler";
        return 0;
    }
    return 1;
}

/* The views are gone; the reservation is in as many placeholders as pages
 * have been shown, each with an allocation of its own */
static void xd_os_teardown(void)
{
    size_t len = (size_t)XD_PAGES * 4096u + 2 * (size_t)XD_GUARD;
    unsigned char *at = xd.reserve, *end = xd.reserve + len;
    MEMORY_BASIC_INFORMATION mi;

    RemoveVectoredExceptionHandler(xd_veh_handle);
    while (at < end && VirtualQuery(at, &mi, sizeof(mi)) && mi.RegionSize) {
        unsigned char *next = (unsigned char *)mi.BaseAddress + mi.RegionSize;

        if (mi.State == MEM_RESERVE) {
            VirtualFree(mi.AllocationBase, 0, MEM_RELEASE);
        }
        at = next;
    }
}

static void *xd_os_ram_alloc(XDRam *r, size_t size)
{
    void *p;
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                  (DWORD)((xd_u64)size >> 32), (DWORD)size,
                                  NULL);

    if (!h) {
        return NULL;
    }
    p = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, size);
    if (!p) {
        CloseHandle(h);
        return NULL;
    }
    r->section = h;
    return p;
}

static void xd_os_ram_free(XDRam *r)
{
    UnmapViewOfFile(r->host);
    CloseHandle((HANDLE)r->section);
}

static int xd_os_map(unsigned char *at, const XDRam *r, size_t off, int w)
{
    volatile unsigned int *vs = &xd.vstate[(size_t)(at - xd.base) >> 12];
    DWORD old;

    if (!(*vs & V_PAGE)) {
        if (!(*vs & V_SPLIT)) {
            /* A placeholder of its own, from the one it is part of. When
             * the pages on both sides have theirs it has one already, and
             * this fails: the view says whether it had. */
            VirtualFree(at, 4096, MEM_RELEASE | XD_MEM_PRESERVE_PLACEHOLDER);
        }
        /* (A page of the section at a page of the mirror: the 64 KiB
         * granularity does not apply to a view that replaces a
         * placeholder.) The view is one to read and write whatever the
         * page is shown for: a view's protection can be lowered and
         * raised again, but never above the one it was mapped with. */
        if (!xd_mapview3((HANDLE)r->section, GetCurrentProcess(), at,
                         (ULONG64)off, 4096, XD_MEM_REPLACE_PLACEHOLDER,
                         PAGE_READWRITE, NULL, 0)) {
            xd.os_error = GetLastError();
            return 0;
        }
        XD_OR(vs, V_SPLIT);
        if (w) {
            return 1;
        }
        if (!VirtualProtect(at, 4096, PAGE_READONLY, &old)) {
            xd.os_error = GetLastError();
            xd_unmapview2(GetCurrentProcess(), at,
                          XD_MEM_PRESERVE_PLACEHOLDER);
            return 0;
        }
        return 1;
    }
    /* the same page of RAM, shown already */
    if (!VirtualProtect(at, 4096, w ? PAGE_READWRITE : PAGE_READONLY,
                        &old)) {
        xd.os_error = GetLastError();
        return 0;
    }
    return 1;
}

static void xd_os_unmap(unsigned char *at)
{
    xd_unmapview2(GetCurrentProcess(), at, XD_MEM_PRESERVE_PLACEHOLDER);
}

static void xd_os_flush(void)
{
    unsigned int i;

    for (i = 0; i < xd.mcount; i++) {
        unsigned int vpage = xd.mlist[i];

        if (XD_GET(&xd.vstate[vpage]) & V_PAGE) {
            xd_unmapview2(GetCurrentProcess(),
                          xd.base + ((size_t)vpage << 12),
                          XD_MEM_PRESERVE_PLACEHOLDER);
        }
    }
}

static void xd_os_readonly(unsigned char *at)
{
    DWORD old;

    VirtualProtect(at, 4096, PAGE_READONLY, &old);
}

/* ------------------------------------------------------------------ */
#else

static int xd_os_setup(void)
{
    xd.why = "not on this host";
    return 0;
}

static void xd_os_teardown(void)
{
}

static void *xd_os_ram_alloc(XDRam *r, size_t size)
{
    (void)r;
    (void)size;
    return NULL;
}

static void xd_os_ram_free(XDRam *r)
{
    (void)r;
}

static int xd_os_map(unsigned char *at, const XDRam *r, size_t off, int w)
{
    (void)at;
    (void)r;
    (void)off;
    (void)w;
    return 0;
}

static void xd_os_unmap(unsigned char *at)
{
    (void)at;
}

static void xd_os_flush(void)
{
}

static void xd_os_readonly(unsigned char *at)
{
    (void)at;
}

#endif
