/*
 * x86 direct CPU core: its place in the emulator (target/i386/direct).
 *
 * A direct block is a TranslationBlock like TCG's: found, chained,
 * invalidated and counted the same way. What differs is inside: its
 * instructions are the guest's own (xd-translate.c), and they reach guest
 * memory through the mirror (xd-host.c) instead of the soft TLB. And
 * between two of them the guest's registers and flags stay in the host's:
 * a direct block's jump to another direct block is patched a second time,
 * past the code that loads them (xd_chain), and a computed jump finds a
 * direct block's code in a table of its own (xd_ret_cache).
 *
 * The mirror shows what the soft TLB would allow without a slow path: a
 * page is mapped when an access faults on it and the soft TLB, asked
 * without side effects on the guest, says the page is plain RAM for that
 * access; it goes when the soft TLB drops its entries, and turns
 * read-only when the soft TLB traps writes again. Every other access -
 * devices, clean pages, watched RAM, the guest's own page faults - is
 * given to TCG: the block is left at the instruction, which a TCG block
 * of that one instruction runs. An instruction that keeps doing that
 * ends its blocks, and TCG translates from there.
 *
 * x87, MMX and SSE instructions run on the host's own floating-point
 * state. It is the guest's only while direct blocks run that have such
 * instructions: the first of them loads it from the CPU state (xd_fp_fill
 * and FXRSTOR), and whatever leaves direct code for anything else - TCG's
 * blocks, the lookup, a fault that TCG is to run - stores it back (FXSAVE
 * and xd_fp_spill) and gives the host its own control words again. Blocks
 * of integer instructions neither load nor store it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "cpu.h"
#include "exec/cpu-common.h"
#include "exec/translation-block.h"
#include "accel/tcg/cpu-ops.h"
#include "tcg/tcg.h"
#include "system/ram_addr.h"
#include "system/memory.h"
#include "internal-common.h"
#include "tb-internal.h"
#include "exec/tlb-flags.h"
#include "exec/helper-proto-common.h"
#include "exec/helper-proto.h"
#include "ui/xemu-settings.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "tcg/tcg-internal.h"
/* The fork this comes from has libretro-common's retro_atomic; here
 * QEMU's own atomics do the same */
typedef int64_t retro_atomic_64_t;
typedef int retro_atomic_int_t;
#define retro_atomic_load_acquire_64(p) qatomic_load_acquire(p)
#define retro_atomic_store_relaxed_64(p, v) qatomic_set((p), (v))
#define retro_atomic_store_release_64(p, v) qatomic_store_release((p), (v))
#define retro_atomic_fetch_add_64(p, v) qatomic_fetch_add((p), (v))
#define retro_atomic_thread_fence_seq_cst() smp_mb()
#define retro_atomic_store_relaxed_u16(p, v) qatomic_set((p), (v))
#define retro_atomic_store_relaxed_int(p, v) qatomic_set((p), (v))
#include "qemu/cpu-boost.h"
/* The fork's CPU Boost has one translation for every class of CC_OP
 * (XEMU_TB_CF_ANY, with lookups falling back to it); this core keys blocks
 * by their class, so a direct block is made per class like TCG's */
/* The fork learns which instructions reach a device and ends blocks
 * before them (tb_io_insn_known); this core does not */
static inline bool tb_io_insn_known(vaddr pc)
{
    return false;
}

#ifndef XEMU_TB_CF_ANY
#define XEMU_TB_CF_ANY 0u
#endif
#include "host/cpuinfo.h"
#include "target/i386/direct/xd.h"

#if XD_AVAILABLE

#include "target/i386/direct/xd-translate.h"
#include "target/i386/direct/xd-host.h"
#include "xd-glue.h"
#include "target/i386/tcg/tcg-cpu.h"

int xd_active;
static int xd_requested;
static int xd_mmu_idx = -1;
static XDConfig xd_cfg;
static XDFault xd_fault;
static XDFpArea xd_fp QEMU_ALIGNED(64);
static bool xd_fp_on;
static uint32_t xd_mxcsr_mask;

/* The direct blocks entered by a computed jump (XDConfig.ret_cache), for
 * blocks of one kind: the TB flags of the first direct block made. The
 * word before the table is the generation its keys carry: a new one
 * forgets every entry, from any thread. */
#define XD_RET_BITS 16
#define XD_RET_IDS 64
/* Two ways: an address's entry is at its index or at the index's pair
 * (index ^ 1), which the generated code finds by flipping bit 4 of the
 * entry's address - so the table is aligned to a pair. */
static retro_atomic_64_t xd_ret_cache[XD_RET_IDS + (4 << XD_RET_BITS)]
    QEMU_ALIGNED(64);
/* The guest pages a block of the table was ever at, a bit each: a page
 * the guest flushes from its TLB (it does that to pages of data, a few
 * times a frame) takes the table's blocks with it only when it has some.
 * Never cleared; the CPU thread's. */
static uint8_t xd_ret_pages[1 << 17];
static uint32_t xd_ret_flags[XD_RET_IDS];
static int xd_ret_ids;

bool xd_stats_on;
uint64_t xd_stores_beside, xd_pages_precise, xd_pages_dear;

/* What the core did, for the tests (xd_stats_report): counted where a
 * block is made or a fault is taken, never where a block runs. */
static struct {
    uint64_t blocks, insns, refused, maps, dirtied, steps, sites, left, retaken;
    uint64_t flushes, kept;
    uint64_t lookups, lookups_tcg, purges, nocache;
    uint64_t fp_blocks, fp_fills, fp_refused, fp_calls, bails, others;
    uint64_t forgets, forgets_tcg;
    /* Why a computed jump asked the lookup (xd_ret_miss): its block's
     * entry empty, there from an earlier generation, another block's, or
     * the block's after all; no form of flags for it. And what forgot
     * the whole table: a TLB page flush (the rest are full flushes of the
     * jump cache); and blocks of TCG's in it that were invalidated. */
    uint64_t miss_empty, miss_old, miss_other, miss_match, miss_noform;
    uint64_t purge_page, purge_tcg;
    /* Full flushes of the jump cache that left the table, the mapping of
     * every page it has blocks at being what it was; and stores into a
     * page of code (stepped by TCG), for xd_code_writers */
    uint64_t flush_kept, code_writes;
    /* Blocks asked for that may have no floating-point instructions, by
     * why (xd_block_prepare), and the control words of the last one */
    uint64_t nofp_flags, nofp_x87, nofp_pending, nofp_sse, nofp_other, fp_ok;
    uint32_t nofp_fpuc, nofp_fpus, nofp_mxcsr;
    /* States loaded with the division by zero unmasked, and stored after
     * one had happened */
    uint64_t fp_zm, fp_ze;
    /* Blocks invalidated, by what (xd_inval_note), direct ones of them;
     * 4-8 split the CPU's stores by where they came from (xd_code_store) */
    uint64_t inval[9], inval_direct[9];
    /* Calls of xd_code_store, by where the store came from */
    uint64_t store_from[5];
    /* x87 stack: loads with the register a push takes in use (the
     * recompiler does not check it, the host's x87 does), and stack faults
     * the host's x87 noted in blocks (overflows of them) */
    uint64_t fp_full, fp_sf, fp_overflow;
} xd_stats;

/* Instructions that left their block for TCG: by address, how often.
 * Direct-mapped; a collision only forgets a count. */
#define XD_SITES     65536
#define XD_SITE_TCG  0xFF   /* promoted; LEFT-only advice may recover */
#define XD_SITE_MAX  3      /* faults a block's instruction may give TCG */
enum XDSiteReason {
    XD_SITE_LEFT = 1,
    XD_SITE_BAIL = 2,
    XD_SITE_FAULT = 4,
    XD_SITE_IO = 8,
};
static struct {
    uint32_t pc;
    uint8_t n;
    uint8_t reasons;
    uint8_t fp_affinity;
    uint8_t retakes;    /* times taken back from TCG (xd_retake) */
    uint32_t since;     /* when it went to TCG for XD_SITE_LEFT, ms */
} xd_sites[XD_SITES];

/* A block that went to TCG only as it kept leaving for TCG's blocks is
 * taken back when another direct block is about to follow it there: what it
 * left for may be a direct block again, or was used in another part of the
 * game. So often, and the first time this long (ms) after it went, then
 * twice as long each time (25.6 s the last). */
#define XD_RETAKES     8
#define XD_RETAKE_WAIT 200

static uint32_t xd_ms(void)
{
    return (uint32_t)(get_clock() / 1000000);
}

/* Why the block at a place in the machine's RAM is the recompiler's, for
 * the vCPU profile (xd_why): noted where a block is made or given back,
 * and kept from the start, as most of that is before a profile runs. */
#define XD_WHY_REFUSED 16   /* its first instruction is not translated */
#define XD_WHY_STATE   32   /* the CPU state's flags */
static struct {
    uint32_t at;
    uint32_t reasons;
} xd_whys[65536];

static void xd_why_note(uint32_t at, uint32_t reason)
{
    unsigned i = (at ^ (at >> 16)) & (ARRAY_SIZE(xd_whys) - 1);

    if (xd_whys[i].at != at) {
        xd_whys[i].reasons = 0;
        xd_whys[i].at = at;
    }
    xd_whys[i].reasons |= reason;
}

/* the instruction at eip of the (direct) block tb */
static void xd_why_insn(const TranslationBlock *tb, uint32_t eip,
                        uint32_t reason)
{
    if (tb_page_addr0(tb) != -1) {
        xd_why_note((uint32_t)(tb_page_addr0(tb) & TARGET_PAGE_MASK) |
                    (eip & ~TARGET_PAGE_MASK), reason);
    }
}

const char *xd_why(uint32_t at)
{
    unsigned i = (at ^ (at >> 16)) & (ARRAY_SIZE(xd_whys) - 1);
    uint32_t r = xd_whys[i].at == at ? xd_whys[i].reasons : 0;

    return r & XD_SITE_IO ? "device access" :
           r & XD_SITE_FAULT ? "faults" :
           r & XD_SITE_BAIL ? "left to run an instruction" :
           r & XD_SITE_LEFT ? "kept jumping to recompiler blocks" :
           r & XD_WHY_REFUSED ? "instruction not translated" :
           r & XD_WHY_STATE ? "CPU state" : "not known";
}

static unsigned xd_site_slot(uint32_t pc)
{
    return (pc ^ (pc >> 16)) & (XD_SITES - 1);
}

static int xd_site_stop(void *opaque, unsigned int pc)
{
    unsigned i = xd_site_slot(pc);

    (void)opaque;
    return (xd_sites[i].pc == pc && xd_sites[i].n == XD_SITE_TCG) ||
           tb_io_insn_known(pc);
}

/* Returns whether the instruction at pc is currently promoted to TCG. */
static bool xd_site_hit(uint32_t pc, enum XDSiteReason reason)
{
    unsigned i = xd_site_slot(pc);

    if (xd_sites[i].pc != pc) {
        xd_sites[i].pc = pc;
        xd_sites[i].n = 0;
        xd_sites[i].reasons = 0;
        xd_sites[i].fp_affinity = 0;
        xd_sites[i].retakes = 0;
    }
    /* A later real fault must remain authoritative even when an advisory
     * handoff already promoted the PC. Never lose it at the saturated count. */
    xd_sites[i].reasons |= reason;
    if (xd_sites[i].n == XD_SITE_TCG) {
        return true;
    }
    if (reason == XD_SITE_LEFT || reason == XD_SITE_IO ||
        ++xd_sites[i].n >= XD_SITE_MAX) {
        xd_sites[i].n = XD_SITE_TCG;
        xd_sites[i].since = xd_ms();
        xd_stats.sites++;
        return true;
    }
    return false;
}

static bool xd_site_fp_affinity(uint32_t pc)
{
    unsigned i = xd_site_slot(pc);

    return xd_sites[i].pc == pc && xd_sites[i].fp_affinity;
}

static bool xd_site_context(CPUState *cpu, vaddr pc, uint32_t flags,
                             uint64_t cs_base, uint32_t cflags)
{
    const uint32_t need = HF_PE_MASK | HF_CS32_MASK | HF_SS32_MASK;
    const uint32_t deny = HF_ADDSEG_MASK | HF_CPL_MASK | HF_INHIBIT_IRQ_MASK |
                          HF_SMM_MASK | HF_LMA_MASK | HF_CS64_MASK |
                          HF_IOBPT_MASK | TF_MASK | RF_MASK | VM_MASK |
                          AC_MASK;
    const uint32_t cdeny = CF_XD_OFF | CF_NO_GOTO_TB | CF_NO_GOTO_PTR |
                           CF_SINGLE_STEP | CF_MEMI_ONLY | CF_NOIRQ |
                           CF_BP_PAGE;

    return xd_active && pc <= UINT32_MAX && cs_base == 0 &&
           cflags == cpu->tcg_cflags && cpu->cflags_next_tb == (uint32_t)-1 &&
           QTAILQ_EMPTY(&cpu->breakpoints) && (flags & need) == need &&
           !(flags & deny) && !(cflags & cdeny) &&
           cpu_mmu_index(cpu, false) == xd_mmu_idx;
}

bool xd_recover_fp_site(CPUArchState *env, const TranslationBlock *from,
                        TranslationBlock *target, vaddr pc, uint32_t flags,
                        uint64_t cs_base, uint32_t cflags)
{
    CPUState *cpu = env_cpu(env);
    unsigned i;

    /* Only a Direct exit's freshly spilled context is evidence: either the
     * computed lookup or its explicit fixed-slot callback. Main-loop fp_left
     * can describe an older, unrelated predecessor. */
    if (!xd_site_context(cpu, pc, flags, cs_base, cflags) ||
        !from || !from->xd_entry || (tb_cflags(from) & CF_INVALID) ||
        !target || target->xd_entry || (tb_cflags(target) & CF_INVALID) ||
        !cpu->neg.xd_fp_left || cpu->neg.xd_fp_live || pc > UINT32_MAX) {
        return false;
    }
    i = xd_site_slot(pc);
    if (xd_sites[i].pc != pc || xd_sites[i].n != XD_SITE_TCG ||
        xd_sites[i].reasons != XD_SITE_LEFT || tb_io_insn_known(pc)) {
        return false;
    }
    xd_sites[i].n = 0;
    xd_sites[i].reasons = 0;
    xd_sites[i].fp_affinity = 1;
    /* Not reusable: its byte hash does not encode the changed learner policy.
     * The caller must take the ordinary lookup-miss exit, never this pointer. */
    tb_phys_invalidate_recompile(target);
    return true;
}

bool xd_reuse_allowed(CPUState *cpu, const TranslationBlock *tb, vaddr pc,
                       uint32_t flags, uint64_t cs_base, uint32_t cflags)
{
    unsigned i;

    if (tb->xd_entry || !xd_site_context(cpu, pc, flags, cs_base, cflags)) {
        return true;
    }
    i = xd_site_slot(pc);
    if (xd_sites[i].pc != pc) {
        return true;
    }
    /* An older kept TCG owner can predate the recovered policy. Regenerate
     * it rather than resurrecting it by unchanged guest bytes alone. */
    return !(xd_sites[i].fp_affinity &&
             !(xd_sites[i].reasons & ~XD_SITE_LEFT)) &&
           !(xd_sites[i].retakes && xd_sites[i].n != XD_SITE_TCG);
}

/* The option is taken as it is when the machine is first made: its RAM
 * and the blocks' code are one or the other from then on. */
static int xd_latched;

void xd_request(int on)
{
    if (!xd_latched) {
        xd_requested = on;
    }
}

void *xd_ram_block_alloc(size_t size)
{
    const char *why;

    xd_latched = 1;
    if (!xd_requested) {
        return NULL;
    }
    if (!xd_host_init(&why)) {
        return NULL;
    }
    return xd_ram_alloc(size);
}

int xd_ram_block_free(void *host, size_t size)
{
    return xd_ram_free(host, size);
}

static void xd_flags_sync(CPUX86State *env)
{
    env->cc_src = cpu_cc_compute_all(env);
    env->cc_op = CC_OP_EFLAGS;
}

/* The guest's page tables as they were when the pages shown were mapped:
 * the page directory, and each page table one of those pages was mapped
 * by. A flush the guest asks for (it reloads CR3 to drop a few pages it
 * unmapped; the softmmu TLB's large-page rule turns its INVLPGs into
 * flushes) then costs a comparison, and takes away the pages whose
 * entries changed, instead of every page there is - which the guest
 * would fault back in one by one.
 *
 * What holds for every page shown while xd_pt.on: the directory's and
 * the table's copies of its entries are the ones a walk mapped it by
 * (the softmmu's entry is dropped before the probe, so the probe is a
 * walk). Accessed and dirty bits may be set since; nothing else. */
#define XD_PT_AD 0x60u
typedef struct XDPt {
    const uint32_t *host;
    uint32_t snap[1024];
} XDPt;
static struct {
    bool on;        /* false: a flush takes every page */
    bool keyed;
    bool pending;   /* the guest flushed; xd_tlb_revalidate() to come */
    uint32_t cr3, cr0, cr4, a20;
    const uint32_t *pd;
    uint32_t pd_snap[1024];
    uint8_t has[1024];
    uint16_t list[1024];
    unsigned n;
    XDPt *pt;       /* 1024, by directory entry */
} xd_pt;

#define XD_PT_CR0 (CR0_PG_MASK | CR0_WP_MASK | CR0_PE_MASK)
#define XD_PT_CR4 (CR4_PAE_MASK | CR4_PSE_MASK | CR4_SMEP_MASK | \
                   CR4_SMAP_MASK)

static void xd_pt_reset(void)
{
    unsigned k;

    for (k = 0; k < xd_pt.n; k++) {
        xd_pt.has[xd_pt.list[k]] = 0;
    }
    xd_pt.n = 0;
    xd_pt.pd = NULL;
    xd_pt.keyed = false;
    xd_pt.on = xd_pt.pt != NULL;
}

/* The RAM behind a page of guest-physical memory, if it is RAM. */
static const uint32_t *xd_pt_ram(CPUState *cs, hwaddr phys)
{
    hwaddr xlat, len = TARGET_PAGE_SIZE;
    MemoryRegion *mr;

    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(cs->as, phys, &xlat, &len, false,
                                 MEMTXATTRS_UNSPECIFIED);
    if (!memory_region_is_ram(mr) || len < TARGET_PAGE_SIZE) {
        return NULL;
    }
    return qemu_map_ram_ptr(mr->ram_block, xlat);
}

/* Whether entry now is another entry than was, to a page mapped by was */
static bool xd_pt_changed(uint32_t was, uint32_t now)
{
    return ((was ^ now) & ~XD_PT_AD) || (was & ~now & XD_PT_AD);
}

static void xd_pt_drop_table(unsigned i)
{
    unsigned j;

    for (j = 0; j < 1024; j++) {
        xd_mirror_unmap((i << 10) | j);
    }
    if (xd_pt.has[i]) {
        unsigned k;

        xd_pt.has[i] = 0;
        for (k = 0; k < xd_pt.n; k++) {
            if (xd_pt.list[k] == i) {
                xd_pt.list[k] = xd_pt.list[--xd_pt.n];
                break;
            }
        }
    }
}

static bool xd_pt_key_now(CPUX86State *env)
{
    return xd_pt.cr3 == (uint32_t)env->cr[3] &&
           xd_pt.cr0 == ((uint32_t)env->cr[0] & XD_PT_CR0) &&
           xd_pt.cr4 == ((uint32_t)env->cr[4] & XD_PT_CR4) &&
           xd_pt.a20 == (uint32_t)env->a20_mask;
}

/* The page at guest address guest is about to be shown as host (the
 * softmmu's probe, a walk of the page tables as they are): the entries
 * it was mapped by. False: nobody knows them, and the next flush takes
 * every page. */
static bool xd_pt_note(CPUX86State *env, uint32_t guest, const void *host)
{
    CPUState *cs = env_cpu(env);
    unsigned i = guest >> 22, j = (guest >> 12) & 1023;
    uint32_t pde, frame;

    if (!xd_pt.on) {
        return false;
    }
    if (!xd_pt.keyed) {
        if ((env->cr[4] & CR4_PAE_MASK) || (env->hflags & HF_SMM_MASK)) {
            return false;
        }
        xd_pt.cr3 = (uint32_t)env->cr[3];
        xd_pt.cr0 = (uint32_t)env->cr[0] & XD_PT_CR0;
        xd_pt.cr4 = (uint32_t)env->cr[4] & XD_PT_CR4;
        xd_pt.a20 = (uint32_t)env->a20_mask;
        xd_pt.keyed = true;
        if (xd_pt.cr0 & CR0_PG_MASK) {
            xd_pt.pd = xd_pt_ram(cs, xd_pt.cr3 & xd_pt.a20 &
                                     ~(uint32_t)0xFFF);
            if (!xd_pt.pd) {
                return false;
            }
            memcpy(xd_pt.pd_snap, xd_pt.pd, sizeof(xd_pt.pd_snap));
        }
    } else if (!xd_pt_key_now(env) || (env->hflags & HF_SMM_MASK)) {
        return false;
    }
    if (!(xd_pt.cr0 & CR0_PG_MASK)) {
        return true;
    }
    pde = ldl_le_p(&xd_pt.pd[i]);
    if (xd_pt_changed(xd_pt.pd_snap[i], pde)) {
        /* (the pages its old entry mapped could stay until the guest's
         * next flush; leaving now, they need no second copy of it) */
        xd_pt_drop_table(i);
    }
    xd_pt.pd_snap[i] = pde;
    if (!(pde & PG_PRESENT_MASK)) {
        return false;
    }
    if ((pde & PG_PSE_MASK) && (xd_pt.cr4 & CR4_PSE_MASK)) {
        if (pde & 0x003FE000u) {
            return false; /* above 4 GiB, or reserved bits */
        }
        frame = (pde & 0xFFC00000u) | (j << 12);
    } else {
        XDPt *pt = &xd_pt.pt[i];
        uint32_t pte;

        if (!xd_pt.has[i]) {
            pt->host = xd_pt_ram(cs, pde & xd_pt.a20 & ~(uint32_t)0xFFF);
            if (!pt->host) {
                return false;
            }
            memcpy(pt->snap, pt->host, sizeof(pt->snap));
            xd_pt.has[i] = 1;
            xd_pt.list[xd_pt.n++] = (uint16_t)i;
        }
        pte = ldl_le_p(&pt->host[j]);
        pt->snap[j] = pte;
        if (!(pte & PG_PRESENT_MASK)) {
            return false;
        }
        frame = pte & ~(uint32_t)0xFFF;
    }
    return (const void *)xd_pt_ram(cs, frame & xd_pt.a20) ==
           (const void *)((uintptr_t)host & ~(uintptr_t)0xFFF);
}

/* A block entered at another address than the one it was made for (its
 * page is mapped twice): that address's is TCG's. */
static void xd_moved(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);

    cs->cflags_next_tb = curr_cflags(cs) | CF_XD_OFF;
    cpu_loop_exit(cs);
}

/* The address a direct block was made for. A block belongs to a page of
 * RAM, not to an address: its first way in checks the address it is
 * entered at, its second one is only for jumps that know. */
static uint32_t xd_block_pc(const TranslationBlock *tb)
{
    return ldl_le_p((const uint8_t *)tb->tc.ptr + tb->tc.size - 4);
}

/* The guest's instructions so far, as the blocks' budget counts them
 * (within a time slice; the end of one is not seen, and counts for
 * nothing). Only ever read between blocks. */
static uint64_t xd_clock(CPUState *cs)
{
    static uint64_t clock, last;
    uint64_t run = (uint64_t)(cs->icount_budget -
                              (cs->neg.icount_decr.u16.low +
                               cs->icount_extra));

    clock += run >= last ? run - last : run;
    last = run;
    return clock;
}

/* A direct block that keeps leaving for a block that is not one (every
 * time, the guest's state is stored and loaded back): advisory TCG promotion,
 * if that is XD_LEAVES times within as many times XD_LEAVE_EVERY of the
 * guest's instructions (less often, what it costs is lost in what the
 * block saves). The blocks before it follow if they in turn keep leaving
 * for it, until what runs together is of one kind. Later proven FP arrivals
 * may recover LEFT-only promotions; fault and I/O reasons remain authoritative. */
#define XD_LEAVE_EVERY 2000
/* The recompiler's block that way out slot of from is linked to, if it is
 * the one for the CPU's state now (*s), or NULL */
static TranslationBlock *xd_left_link(CPUX86State *env, TranslationBlock *from,
                                      unsigned slot, TCGTBCPUState *s)
{
    CPUState *cpu = env_cpu(env);
    TranslationBlock *target;
    uintptr_t link;

    if (slot >= 2 || !from || !from->xd_entry ||
        (tb_cflags(from) & CF_INVALID)) {
        return NULL;
    }
    link = (uintptr_t)retro_atomic_load_acquire_64(&from->jmp_dest[slot]);
    /* Bit0 closes insertion while its origin is invalidated. Never turn a
     * tagged or absent link into a borrowed destination pointer. */
    if (!link || (link & 1)) {
        return NULL;
    }
    target = (TranslationBlock *)link;
    if (target->xd_entry || (tb_cflags(target) & CF_INVALID)) {
        return NULL;
    }
    *s = cpu->cc->tcg_ops->get_tb_cpu_state(cpu);
    s->cflags = curr_cflags(cpu);
    /* Match the lookup's exact/default context and its optional Boost ANY
     * fallback before borrowing a linked destination as recovery evidence. */
    if (tb_cflags(target) != s->cflags || target->cs_base != s->cs_base ||
        (target->flags != s->flags &&
         !(xemu_cpu_boost && target->flags == (s->flags | XEMU_TB_CF_ANY))) ||
        (!(tb_cflags(target) & CF_PCREL) && target->pc != s->pc)) {
        return NULL;
    }
    return target;
}

static bool xd_recover_fp_link(CPUX86State *env, TranslationBlock *from,
                               unsigned slot)
{
    CPUState *cpu = env_cpu(env);
    TranslationBlock *target;
    TCGTBCPUState s;

    if (!cpu->neg.xd_fp_left || cpu->neg.xd_fp_live) {
        return false;
    }
    target = xd_left_link(env, from, slot, &s);
    /* No jump lock is held: native invalidation unlinks all incoming jumps,
     * including the current fixed stub's future post-callback continuation.
     * Return normally through its now-reset jump and ordinary CPU epilogue. */
    return target && xd_recover_fp_site(env, from, target, s.pc, s.flags,
                                        s.cs_base, s.cflags);
}

/* Instead of giving up a direct block that keeps leaving for target, TCG's
 * block at the CPU's state now: target taken back, if it went to TCG for
 * no other reason (XD_RETAKES). It is invalid then. */
static bool xd_retake(CPUX86State *env, TranslationBlock *target,
                      const TCGTBCPUState *s)
{
    unsigned i;

    if (!target || target->xd_entry || (tb_cflags(target) & CF_INVALID) ||
        !xd_site_context(env_cpu(env), s->pc, s->flags, s->cs_base,
                         s->cflags)) {
        return false;
    }
    i = xd_site_slot(s->pc);
    if (xd_sites[i].pc != s->pc || xd_sites[i].n != XD_SITE_TCG ||
        xd_sites[i].reasons != XD_SITE_LEFT || tb_io_insn_known(s->pc) ||
        xd_sites[i].retakes >= XD_RETAKES ||
        xd_ms() - xd_sites[i].since <
        (uint32_t)XD_RETAKE_WAIT << xd_sites[i].retakes) {
        return false;
    }
    xd_sites[i].retakes++;
    xd_sites[i].n = 0;
    xd_sites[i].reasons = 0;
    xd_stats.retaken++;
    tb_phys_invalidate_recompile(target);
    return true;
}

/* the counts of a block's ways out start again */
static void xd_left_restart(uint8_t *meta)
{
    stl_le_p(meta, XD_LEAVES);
    stl_le_p(meta + 4, XD_LEAVES);
    stl_le_p(meta + 8, XD_LEAVES);
}

/* tb has left by slot XD_LEAVES times; for a computed jump, to target at
 * *s. Returns whether that is invalid now. */
static bool xd_left_for(CPUX86State *env, TranslationBlock *tb, unsigned slot,
                        TranslationBlock *target, TCGTBCPUState *s)
{
    uint8_t *meta = (uint8_t *)tb->tc.ptr + tb->tc.size - XD_META_SIZE;
    uint64_t now = xd_clock(env_cpu(env));

    if (tb_cflags(tb) & CF_INVALID) {
        return false;
    }
    if (slot < 2) {
        xd_recover_fp_link(env, tb, slot);
    }
    if (tb->xd_fp || env_cpu(env)->neg.xd_fp_left ||
        xd_site_fp_affinity(xd_block_pc(tb))) {
        /* An integer block can belong to a floating-point chain. Remember
         * that observation for this TB, so a later integer-only visit does
         * not permanently move it and its FP callers to the other core. */
        tb->xd_fp = 1;
        /* Not a block with floating-point instructions, and not one that
         * left with the guest's floating-point state in the host's: the
         * code around it is floating-point code, which the recompiler
         * runs many times slower than the host does, and what leaving
         * costs (the state stored and loaded) is paid wherever the last
         * direct block before the recompiler's is. */
        xd_left_restart(meta);
        return false;
    }
    if (now - ldq_le_p(meta + 12) >= (uint64_t)XD_LEAVES * XD_LEAVE_EVERY) {
        /* now and then: the counts start again */
        xd_left_restart(meta);
        stq_le_p(meta + 12, now);
        return false;
    }
    if (slot < 2) {
        target = xd_left_link(env, tb, slot, s);
    }
    if (xd_retake(env, target, s)) {
        xd_left_restart(meta);
        stq_le_p(meta + 12, now);
        return true;
    }
    xd_stats.left++;
    xd_site_hit(xd_block_pc(tb), XD_SITE_LEFT);
    xd_why_insn(tb, xd_block_pc(tb), XD_SITE_LEFT);
    tb_phys_invalidate_recompile(tb);
    return false;
}

/* (called by the blocks, for their direct ways out) */
static void xd_left(CPUX86State *env, TranslationBlock *tb, unsigned slot)
{
    TCGTBCPUState s = { 0 };

    xd_left_for(env, tb, slot, NULL, &s);
}

/* The computed jumps' part of that, for xd_lookup_tb_ptr(), to target at s.
 * Returns whether target is invalid now. */
bool xd_left_by_lookup(CPUArchState *env, TranslationBlock *tb,
                       TranslationBlock *target, TCGTBCPUState s)
{
    uint8_t *count = (uint8_t *)tb->tc.ptr + tb->tc.size - XD_META_SIZE + 8;
    uint32_t n = ldl_le_p(count);

    if (n) {
        stl_le_p(count, n - 1);
        if (n == 1) {
            return xd_left_for(env, tb, XD_LEFT_COMPUTED, target, &s);
        }
    }
    return false;
}

static XDAddr xd_addr(const void *p)
{
    XDAddr a;

    a.lo = (uint32_t)(uintptr_t)p;
    a.hi = (uint32_t)((uint64_t)(uintptr_t)p >> 32);
    return a;
}

/*
 * The guest's floating-point state between the CPU state and the image
 * FXSAVE and FXRSTOR use (in 64-bit mode, without REX.W). The image has
 * the registers by their place on the stack and one tag bit a register;
 * the CPU state has them by their number, with a tag byte each.
 *
 * The last instruction's and operand's addresses are not the image's to
 * give: a block stores the guest's into the CPU state itself, as TCG's
 * do (xd-translate.c), and the host's are left out both ways.
 */
/* What the guest's processor has to have for it: the translator's
 * instructions are a Pentium III's */
static const uint32_t xd_fp_cpuid = CPUID_MMX | CPUID_FXSR | CPUID_SSE |
                                    CPUID_CMOV;

#define XD_FCW_MASKS   0x3Fu
#define XD_MXCSR_MASKS 0x1F80u

/* Whether the guest's control words allow its floating-point instructions
 * to be the host's: with an exception unmasked, or one pending, the host
 * would raise it on this process. The x87's division by zero may be
 * unmasked: the host has it masked then (xd_fp_fill), and one that
 * happened is made the guest's when the state is stored (xd_fp_spill). */
static bool xd_fp_allowed(CPUX86State *env)
{
    return ((env->fpuc | XD_FCW_ZM) & XD_FCW_MASKS) == XD_FCW_MASKS &&
           !(env->fpus & 0x80) &&
           (env->mxcsr & XD_MXCSR_MASKS) == XD_MXCSR_MASKS &&
           !(env->mxcsr & ~xd_mxcsr_mask);
}

/* The x87 half: the stack, its top and tags, the status word */
static void xd_x87_to_image(CPUX86State *env)
{
    uint8_t *img = xd_fp.image;
    unsigned top = env->fpstt & 7, tags = 0, i;

    for (i = 0; i < 8; i++) {
        tags |= (unsigned)!env->fptags[i] << i;
        memcpy(img + XD_FX_ST + 16 * i, &env->fpregs[(top + i) & 7].d, 10);
    }
    /* (no exception pending for the host: one a helper of xd_fp_call's found
     * is seen again when the state is stored) */
    stw_le_p(img + XD_FX_FSW, (env->fpus & ~0xb880) | (top << 11));
    if (tags & (1u << ((top - 1) & 7))) {
        xd_stats.fp_full++;
    }
    /* Every register in use for the host's x87: the recompiler never checks
     * the tags, and a register it left marked empty that the game reads
     * would underflow into a NaN there (NNshi: one stack fault in Fable).
     * A push frees its register first (xd-translate.c), so no overflow
     * either: the stack behaves as the recompiler's does. */
    stw_le_p(img + XD_FX_FTW, 0xff);
}

static void xd_x87_from_image(CPUX86State *env)
{
    const uint8_t *img = xd_fp.image;
    unsigned fcw = lduw_le_p(img + XD_FX_FCW);
    unsigned fsw = lduw_le_p(img + XD_FX_FSW);
    unsigned tags = img[XD_FX_FTW], top = (fsw >> 11) & 7, i;

    /* the guest's own mask of the division by zero */
    fcw = (fcw & ~XD_FCW_ZM) | (env->fpuc & XD_FCW_ZM);
    if (fcw != env->fpuc) {
        /* (FLDCW in a block: the rounding mode alone) */
        cpu_set_fpuc(env, fcw);
    }
    if ((fsw & 0x40) && !(env->fpus & 0x40)) {
        xd_stats.fp_sf++;
        if (fsw & 0x200) {
            xd_stats.fp_overflow++;
        }
    }
    env->fpstt = top;
    env->fpus = fsw & ~0x3800;
    for (i = 0; i < 8; i++) {
        env->fptags[i] = !((tags >> i) & 1);
        memcpy(&env->fpregs[(top + i) & 7].d, img + XD_FX_ST + 16 * i, 10);
    }
}

/* Whether a division by zero was in the status word when it was loaded */
static unsigned xd_fp_had_ze;

static int xd_fp_fill(CPUX86State *env)
{
    uint8_t *img = xd_fp.image;
    unsigned i;

    update_mxcsr_from_sse_status(env);
    if (!xd_fp_allowed(env)) {
        xd_stats.fp_refused++;
        return 0;
    }
    xd_fp_had_ze = env->fpus & XD_FCW_ZM;
    xd_x87_to_image(env);
    for (i = 0; i < 8; i++) {
        memcpy(img + XD_FX_XMM + 16 * i, &env->xmm_regs[i], 16);
    }
    stw_le_p(img + XD_FX_FCW, env->fpuc | XD_FCW_ZM);
    if (!(env->fpuc & XD_FCW_ZM)) {
        xd_stats.fp_zm++;
    }
    stl_le_p(img + XD_FX_MXCSR, env->mxcsr);
    xd_stats.fp_fills++;
    return 1;
}

static void xd_fp_spill(CPUX86State *env)
{
    const uint8_t *img = xd_fp.image;
    uint32_t mxcsr = ldl_le_p(img + XD_FX_MXCSR);
    unsigned i;

    xd_x87_from_image(env);
    if (!xd_fp_had_ze && (env->fpus & XD_FCW_ZM) && !(env->fpuc & XD_FCW_ZM)) {
        /* A division by zero the guest has unmasked: pending (ES, B), as
         * the recompiler's own leave it, so that the recompiler runs what
         * follows and raises it. With the hardware FPU it raises none. */
        xd_stats.fp_ze++;
        if (!g_config.perf.hard_fpu) {
            env->fpus |= 0x8080;
        }
    }
    for (i = 0; i < 8; i++) {
        memcpy(&env->xmm_regs[i], img + XD_FX_XMM + 16 * i, 16);
    }
    if (mxcsr != env->mxcsr) {
        cpu_set_mxcsr(env, mxcsr);
    }
}

/* An x87 instruction TCG has a helper for and a processor its own
 * results (FSIN and the like), from inside a block: the helper TCG's
 * blocks call, on the CPU state's x87 half (the helpers are the stack's
 * alone; the rest of the image stays as it is). */
static void xd_fp_call(CPUX86State *env, void (*helper)(CPUX86State *))
{
    xd_x87_from_image(env);
    helper(env);
    xd_x87_to_image(env);
    xd_stats.fp_calls++;
}

/* The same from where a block's code is left without its spill thunk (a
 * fault TCG is to run): the fault stub made the image. */
static void xd_fp_leave(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);

    if (cs->neg.xd_fp_live) {
        cs->neg.xd_fp_live = 0;
        xd_fp_spill(env);
    }
}

/* An instruction a block found it may not run when it came to it (the
 * guest's state is the CPU state's, EIP the instruction's): TCG runs it;
 * its blocks end before it once that has happened a few times. */
/* The guest-physical pages whose blocks writes that are not the CPU's
 * ([0]) and the CPU's stores ([1]) invalidate most, direct-mapped */
#define XD_INVAL_PAGES 256
static struct {
    uint32_t page;
    uint64_t count;
} xd_inval_pages[2][XD_INVAL_PAGES];

void xd_inval_note(int src, uint32_t page, bool direct)
{
    if (src < 0 || src > 8) {
        src = 0;
    }
    xd_stats.inval[src]++;
    xd_stats.inval_direct[src] += direct;
    if (src == 1 || src >= 4) {
        int w = src != 1;
        unsigned int i = (page ^ (page >> 8)) & (XD_INVAL_PAGES - 1);

        if (xd_inval_pages[w][i].page != page) {
            xd_inval_pages[w][i].page = page;
            xd_inval_pages[w][i].count = 0;
        }
        xd_inval_pages[w][i].count++;
    }
}

/* Which instructions store into pages of code (KOTOR throws blocks away
 * all the time): direct-mapped counts by the store's EIP, the last
 * address each stored to; for the profile */
#define XD_CODE_WRITERS 512
static struct {
    uint32_t eip, addr;
    uint64_t count;
} xd_code_writers[XD_CODE_WRITERS];
static int64_t xd_code_write_addr = -1;

void xd_code_writer(uint32_t eip, uint32_t addr)
{
    unsigned int i = (eip ^ (eip >> 9)) & (XD_CODE_WRITERS - 1);

    if (xd_code_writers[i].eip != eip) {
        xd_code_writers[i].eip = eip;
        xd_code_writers[i].count = 0;
    }
    xd_code_writers[i].count++;
    xd_code_writers[i].addr = addr;
}

/* A store of the CPU's into a page of code (notdirty_write), ra the host
 * address it came from: which code made it. Returns where it came from:
 * 0 a recompiler block, 1 a direct block, 2 no return address (the page
 * walker's probe, a helper without one), 3 a PC-relative block, 4 code
 * that is not a block's. The EIP noted for 2 and 4 is the CPU state's. */
int xd_code_store(uint32_t addr, uintptr_t ra)
{
    TranslationBlock *w = ra ? tcg_tb_lookup(ra) : NULL;
    uint32_t eip;
    int from;

    if (w && !(tb_cflags(w) & CF_PCREL)) {
        from = w->xd_entry ? 1 : 0;
        eip = (uint32_t)w->pc;
    } else {
        from = !ra ? 2 : w ? 3 : 4;
        eip = current_cpu ? (uint32_t)cpu_env(current_cpu)->eip : 0;
    }
    xd_stats.store_from[from]++;
    if (from != 1) {
        /* tagged in the top bits' place the guest's code never is at */
        xd_code_writer(from == 0 ? eip : (eip & 0x0fffffff) |
                       (uint32_t)(from + 0xc) << 28, addr);
    }
    return from;
}

static void xd_bail(CPUX86State *env, TranslationBlock *tb) G_NORETURN;

static void xd_bail(CPUX86State *env, TranslationBlock *tb)
{
    CPUState *cs = env_cpu(env);

    xd_stats.bails++;
    xd_why_insn(tb, env->eip, XD_SITE_BAIL);
    if (xd_site_hit(env->eip, XD_SITE_BAIL) && !(tb_cflags(tb) & CF_INVALID)) {
        tb_phys_invalidate_recompile(tb);
    }
    cs->cflags_next_tb = (curr_cflags(cs) & ~CF_COUNT_MASK) | CF_XD_OFF | 1;
    cpu_loop_exit(cs);
}

static void xd_step_tcg(CPUX86State *env, bool always) G_NORETURN;

/* Leaves the faulting block at its instruction, for TCG to run it. */
static void xd_step_tcg(CPUX86State *env, bool always)
{
    CPUState *cs = env_cpu(env);
    XDFault *f = &xd_fault;
    uintptr_t pc = (uintptr_t)f->rip + GETPC_ADJ;
    TranslationBlock *tb = tcg_tb_lookup(pc);
    uint64_t data[INSN_START_WORDS];
    uint32_t block_pc;
    int r;

    g_assert(tb && tb->xd_entry);
    block_pc = xd_block_pc(tb);
    xd_fp_leave(env);
    /* (REP MOVS and REP STOS run with the host's values in the guest's
     * registers) */
    xd_fault_fix((const uint8_t *)(uintptr_t)f->rip, f->gpr,
                 xd_cfg.mirror_base);

    /* the budget is the register's while a block runs */
    if (tb_cflags(tb) & CF_USE_ICOUNT) {
        retro_atomic_store_relaxed_u16(&cs->neg.icount_decr.u16.low,
                                       (uint16_t)f->gpr[15]);
    }
    if (!cpu_unwind_state_data(cs, pc, data)) {
        g_assert_not_reached();
    }
    /* (the budget's instructions not run; EIP is not the CPU state's
     * between direct blocks, so not from that) */
    cpu_restore_state_from_tb(cs, tb, pc);
    env->eip = (block_pc & TARGET_PAGE_MASK) | (data[0] & ~TARGET_PAGE_MASK);
    for (r = 0; r < 8; r++) {
        env->regs[r] = (uint32_t)f->gpr[xd_host_reg[r]];
    }
    env->cc_src = f->rflags & (CC_O | CC_S | CC_Z | CC_A | CC_P | CC_C);
    env->cc_op = CC_OP_EFLAGS;
    xd_stats.steps++;
    xd_why_insn(tb, env->eip, always ? XD_SITE_IO : XD_SITE_FAULT);
    if (xd_code_write_addr >= 0) {
        xd_code_writer((uint32_t)env->eip, (uint32_t)xd_code_write_addr);
        xd_code_write_addr = -1;
    }
    if (xd_site_hit(env->eip, always ? XD_SITE_IO : XD_SITE_FAULT)) {
        /* Its blocks end before it from now on. This one is not kept to
         * be found again by its bytes (tb-maint.c): it would come back
         * with the instruction in it. */
        tb_phys_invalidate_recompile(tb);
    }
    cs->cflags_next_tb = (curr_cflags(cs) & ~CF_COUNT_MASK) | CF_XD_OFF | 1;
    cpu_loop_exit(cs);
}

/* A fault of a direct block on the mirror (the stub calls it with the
 * block's registers in xd_fault). Returns to run the access again, with
 * its page mapped; or does not return. */
static void xd_fault_enter(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    XDFault *f = &xd_fault;
    int64_t guest = (int64_t)(f->addr - (uint64_t)(uintptr_t)xd_mirror_base());
    void *host = NULL;
    unsigned int epoch;
    int flags;

    if (f->other) {
        /* a divide error, MOVAPS of an address off its boundary: TCG
         * runs the instruction and gives the guest its exception */
        f->other = 0;
        xd_stats.others++;
        xd_step_tcg(env, false);
    }
    if (guest < 0 || guest > UINT32_MAX) {
        /* beside the mirror: the address wrapped at 4 GiB */
        xd_step_tcg(env, false);
    }
    epoch = xd_mirror_epoch();
    /* (the softmmu's entry may be older than the guest's page tables,
     * as a TLB's may; what is shown is told from them from now on) */
    xd_tlb_forget(cs, (vaddr)guest, xd_mmu_idx);
    flags = xd_tlb_probe(cs, (vaddr)guest,
                         f->write ? MMU_DATA_STORE : MMU_DATA_LOAD,
                         xd_mmu_idx, &host);
    if (f->write && flags == TLB_NOTDIRTY &&
        xd_tlb_dirty(cs, (vaddr)guest, xd_mmu_idx)) {
        /* a clean page of data: dirty now, as a store's slow path makes
         * it, and no different from any other page */
        xd_stats.dirtied++;
        flags = 0;
    } else if (f->write && (flags & TLB_NOTDIRTY)) {
        /* a store into a page of code: TCG runs it, and what it stores
         * over goes */
        xd_stats.code_writes++;
        xd_code_write_addr = guest;
    }
    if (flags == 0 && host) {
        if (!xd_pt_note(env, (uint32_t)guest, host)) {
            xd_pt.on = false;
        }
        if (xd_mirror_map((uint32_t)guest >> 12, host, f->write, epoch)) {
            xd_stats.maps++;
            return;
        }
    }
    xd_step_tcg(env, (flags & TLB_MMIO) != 0);
}

void xd_lookup_count(int to_tcg, int cached)
{
    xd_stats.lookups++;
    xd_stats.lookups_tcg += to_tcg;
    xd_stats.nocache += !cached;
}

/* The words before the table: for each form of the CPU state's flags
 * blocks were made for (XD_RET_IDS of them at most; a block's computed
 * jumps look with their form's), the keys' high half - the generation,
 * 24 bits, under the form's number. */
#define XD_RET_W(id) xd_ret_cache[XD_RET_IDS - 1 - (id)]
#define XD_RET_T(i)  xd_ret_cache[XD_RET_IDS + (i)]

/* Which entries of the table's second half (xd_tcg_cache_put) a block of
 * TCG's has: a PC-relative one can be at several addresses, so the block
 * alone does not tell. Hashed by the block's code, a few places each: the
 * code's address over the entry's index. Every live entry of that half is
 * noted here (an entry goes when its note does), so that invalidating the
 * block takes its own entries only. Written by the CPU thread. */
#define XD_TCG_WAYS 8
static retro_atomic_64_t xd_tcg_where[1 << XD_RET_BITS] QEMU_ALIGNED(64);
_Static_assert(XD_RET_BITS == 16, "xd_tcg_where's words hold 16 bits");

static retro_atomic_64_t *xd_tcg_where_of(uintptr_t code)
{
    uint32_t h = (uint32_t)(code >> 4) * 0x9E3779B1u;

    return &xd_tcg_where[(h >> (32 - XD_RET_BITS)) & ~(XD_TCG_WAYS - 1u)];
}

static int xd_ret_id(uint32_t flags, bool make)
{
    int i;

    flags &= ~XEMU_TB_CF_ANY;
    for (i = 0; i < xd_ret_ids; i++) {
        if (xd_ret_flags[i] == flags) {
            return i;
        }
    }
    if (!make || xd_ret_ids == XD_RET_IDS) {
        return -1;
    }
    xd_ret_flags[xd_ret_ids] = flags;
    return xd_ret_ids++;
}

/* The guest-physical page (+1) each page of xd_ret_pages was at when a
 * block there went into the table, and those pages in a list: a full
 * flush of the TLB leaves the table when every one of them is still
 * where it was (a game flushes the whole TLB many times a second, and
 * hardly ever moves its code). The CPU thread's. */
#define XD_RET_CHECK_MAX 8192
static uint32_t xd_ret_phys[1 << 20];
/* ... as of which forgetting of the table (a page is looked up again
 * after one, not at every entry made) */
static uint16_t xd_ret_phys_epoch[1 << 20];
static uint16_t xd_ret_epoch;
static uint32_t xd_ret_list[XD_RET_CHECK_MAX];
static unsigned int xd_ret_nlist;
static bool xd_ret_list_full;

static void xd_ret_page_mark(vaddr pc)
{
    uint32_t page = (uint32_t)pc >> 12;
    hwaddr phys;

    if (!(xd_ret_pages[page >> 3] & (1u << (page & 7)))) {
        if (xd_ret_nlist < XD_RET_CHECK_MAX) {
            xd_ret_list[xd_ret_nlist++] = page;
        } else {
            xd_ret_list_full = true;
        }
    }
    xd_ret_pages[page >> 3] |= 1u << (page & 7);
    if (xd_ret_phys[page] && xd_ret_phys_epoch[page] == xd_ret_epoch) {
        return;
    }
    phys = current_cpu ? cpu_get_phys_page_debug(current_cpu,
                                                 (vaddr)page << 12)
                       : (hwaddr)-1;
    xd_ret_phys[page] = phys == (hwaddr)-1 ? 0 : (uint32_t)(phys >> 12) + 1;
    xd_ret_phys_epoch[page] = xd_ret_epoch;
}

/* A full flush of the TLB (the jump cache's, tcg_flush_jmp_cache): the
 * table is forgotten unless every page it has blocks at is mapped where
 * it was */
void xd_ret_cache_flush_all(CPUState *cpu)
{
    unsigned int i;

    if (!xd_ret_list_full && cpu) {
        for (i = 0; i < xd_ret_nlist; i++) {
            uint32_t page = xd_ret_list[i];
            hwaddr phys = cpu_get_phys_page_debug(cpu, (vaddr)page << 12);

            if (phys == (hwaddr)-1 ||
                (uint32_t)(phys >> 12) + 1 != xd_ret_phys[page]) {
                break;
            }
        }
        if (i == xd_ret_nlist) {
            xd_stats.flush_kept++;
            return;
        }
    }
    xd_ret_cache_purge();
}

void xd_ret_cache_purge_page(unsigned long long vaddr)
{
    uint32_t page = (uint32_t)vaddr >> 12;

    if (vaddr > UINT32_MAX ||
        (xd_ret_pages[page >> 3] & (1u << (page & 7)))) {
        xd_stats.purge_page++;
        xd_ret_cache_purge();
    }
}

void xd_ret_cache_purge(void)
{
    int id;
    bool wrapped = false;

    xd_stats.purges++;
    xd_ret_epoch++;
    for (id = 0; id < XD_RET_IDS; id++) {
        uint64_t was = (uint64_t)retro_atomic_fetch_add_64(
                           &XD_RET_W(id), (int64_t)1 << 32);

        if (((was >> 32) & 0xFFFFFF) == 0xFFFFFF) {
            /* (the count went into the number: back out of it) */
            retro_atomic_store_relaxed_64(&XD_RET_W(id),
                                          (int64_t)((uint64_t)id << 56));
            wrapped = true;
        }
    }
    if (wrapped) {
        /* every generation was used once: none of them is left in a key */
        size_t i;

        for (i = 0; i < (size_t)2 << XD_RET_BITS; i++) {
            retro_atomic_store_relaxed_64(&XD_RET_T(2 * i), 0);
        }
    }
}

/* Why the computed jump to pc asked the lookup, for the profile: what
 * the table held where the block's entry goes (generation as read before
 * the lookup; tcg: the block is the recompiler's, in the second half) */
void xd_ret_miss(uint64_t generation, vaddr pc, uint32_t flags, bool tcg)
{
    int id = xd_ret_id(flags, false);
    size_t i;
    uint64_t key;

    if (id < 0) {
        xd_stats.miss_noform++;
        return;
    }
    i = XD_RET_INDEX((uint32_t)pc, id, XD_RET_BITS);
    if (tcg) {
        i += (size_t)1 << XD_RET_BITS;
    }
    key = (uint64_t)retro_atomic_load_acquire_64(&XD_RET_T(2 * i));
    if ((uint32_t)key != (uint32_t)pc) {
        uint64_t key2 = (uint64_t)retro_atomic_load_acquire_64(
                            &XD_RET_T(2 * (i ^ 1)));

        if ((uint32_t)key2 == (uint32_t)pc || !key) {
            key = key2 ? key2 : key;
        }
    }
    if (!key) {
        xd_stats.miss_empty++;
    } else if ((uint32_t)key != (uint32_t)pc) {
        xd_stats.miss_other++;
    } else if (key == (pc | (generation + ((uint64_t)id << 56)))) {
        xd_stats.miss_match++;
    } else {
        xd_stats.miss_old++;
    }
}

/* Of the two ways for pc at index i (of a half), the one to fill: the one
 * pc already has, else one whose entry is from an earlier generation or
 * empty, else the second (the first keeps the address that came first) */
static size_t xd_ret_way(size_t i, uint32_t pc, uint64_t key_hi)
{
    uint64_t k0 = (uint64_t)retro_atomic_load_acquire_64(&XD_RET_T(2 * i));
    uint64_t k1 = (uint64_t)retro_atomic_load_acquire_64(&XD_RET_T(2 * (i ^ 1)));

    if ((uint32_t)k0 == pc && (k0 >> 32) == (key_hi >> 32)) {
        return i;
    }
    if ((uint32_t)k1 == pc && (k1 >> 32) == (key_hi >> 32)) {
        return i ^ 1;
    }
    if (!k0 || (k0 >> 32) != (key_hi >> 32)) {
        return i;
    }
    return i ^ 1;
}

uint64_t xd_ret_cache_generation(void)
{
    return (uint64_t)retro_atomic_load_acquire_64(&XD_RET_W(0));
}

void xd_ret_cache_put(uint64_t generation, vaddr pc, uint32_t flags,
                      const TranslationBlock *tb)
{
    retro_atomic_64_t *e;
    int id = xd_ret_id(flags, false);

    if (!tb->xd_entry || pc != xd_block_pc(tb) || id < 0) {
        return;
    }
    /* the code first: a key that matches has its code */
    xd_ret_page_mark(pc);
    e = &XD_RET_T(2 * xd_ret_way(XD_RET_INDEX((uint32_t)pc, id, XD_RET_BITS),
                                 (uint32_t)pc,
                                 generation + ((uint64_t)id << 56)));
    retro_atomic_store_relaxed_64(&e[0], 0);
    retro_atomic_store_relaxed_64(&e[1], (int64_t)((uintptr_t)tb->tc.ptr +
                                                   tb->xd_entry));
    retro_atomic_store_release_64(&e[0], (int64_t)(pc | (generation +
                                                   ((uint64_t)id << 56))));
    /* ... unless the block was invalidated meanwhile, by a thread that
     * looked at this entry before it was the block's
     * (xd_ret_cache_forget): each side stores, then looks at what the
     * other stores, so one of the two takes the entry away */
    retro_atomic_thread_fence_seq_cst();
    if (tb_cflags(tb) & CF_INVALID) {
        retro_atomic_store_relaxed_64(&e[0], 0);
    }
}

/* A direct block was invalidated (its CF_INVALID is set): the one entry
 * it may have goes, and every other block's stays - a game that keeps
 * data in a page of its code has blocks invalidated all the time, and
 * forgetting every block's entry each time made most returns ask the
 * lookup. From any thread; the entry is the CPU thread's to make. */
void xd_ret_cache_forget(const TranslationBlock *tb)
{
    uint32_t pc = xd_block_pc(tb);
    retro_atomic_64_t *e;
    size_t way;

    if (tb->xd_ret >= XD_RET_IDS) {
        return;
    }
    retro_atomic_thread_fence_seq_cst();
    for (way = 0; way < 2; way++) {
        e = &XD_RET_T(2 * (XD_RET_INDEX(pc, tb->xd_ret, XD_RET_BITS) ^ way));
        if ((uint64_t)retro_atomic_load_acquire_64(&e[1]) ==
            (uint64_t)((uintptr_t)tb->tc.ptr + tb->xd_entry)) {
            retro_atomic_store_relaxed_64(&e[0], 0);
            xd_stats.forgets++;
        }
    }
}

/* The entry at index i of the table's second half is about to be the
 * block's whose code is at code */
static void xd_tcg_where_note(uintptr_t code, size_t i)
{
    retro_atomic_64_t *w = xd_tcg_where_of(code), *to = NULL;
    uint64_t note = (uint64_t)code << 16 | i;
    static unsigned int victim;
    int n;

    for (n = 0; n < XD_TCG_WAYS; n++) {
        uint64_t was = (uint64_t)retro_atomic_load_acquire_64(&w[n]);
        retro_atomic_64_t *e = &XD_RET_T(2 * (((size_t)1 << XD_RET_BITS) +
                                              (was & 0xFFFF)));

        if (was == note) {
            return;
        }
        /* free, or its entry is gone or another block's by now */
        if (!to && (!was || (was & 0xFFFF) == i ||
                    !retro_atomic_load_acquire_64(&e[0]) ||
                    (uint64_t)retro_atomic_load_acquire_64(&e[1]) !=
                    was >> 16)) {
            to = &w[n];
        }
    }
    if (!to) {
        uint64_t was;

        to = &w[victim++ % XD_TCG_WAYS];
        was = (uint64_t)retro_atomic_load_acquire_64(to);
        retro_atomic_store_relaxed_64(
            &XD_RET_T(2 * (((size_t)1 << XD_RET_BITS) + (was & 0xFFFF))), 0);
    }
    retro_atomic_store_release_64(to, (int64_t)note);
}

/* The same for a block of TCG's a direct block's computed jump went to:
 * the table's second half, looked in once the guest's state is the CPU
 * state's (whose flags are then always in the one form). */
void xd_tcg_cache_put(uint64_t generation, vaddr pc, uint32_t flags,
                      TranslationBlock *tb)
{
    retro_atomic_64_t *e;
    int id = xd_ret_id(flags, false);

    if (tb->xd_entry || id < 0 || ((uintptr_t)tb->tc.ptr >> 47)) {
        return;
    }
    xd_ret_page_mark(pc);
    if (tb_page_addr1(tb) != -1) {
        /* its second page moving is as good as its first one's */
        xd_ret_page_mark((uint32_t)(pc + TARGET_PAGE_SIZE));
    }
    /* Sticky through retained-TB recycling; only fresh TB init resets it. */
    __atomic_store_n(&tb->xd_ret, (uint8_t)0xFE, __ATOMIC_RELAXED);
    e = &XD_RET_T(2 * xd_ret_way(((size_t)1 << XD_RET_BITS) +
                                 XD_RET_INDEX((uint32_t)pc, id, XD_RET_BITS),
                                 (uint32_t)pc,
                                 generation + ((uint64_t)id << 56)));
    retro_atomic_store_relaxed_64(&e[0], 0);
    /* (seen by whoever invalidates the block, or its CF_INVALID is seen
     * below) */
    xd_tcg_where_note((uintptr_t)tb->tc.ptr,
                      (size_t)(e - &XD_RET_T((size_t)2 << XD_RET_BITS)) / 2);
    retro_atomic_store_relaxed_64(&e[1], (int64_t)(uintptr_t)tb->tc.ptr);
    retro_atomic_store_release_64(&e[0], (int64_t)(pc | (generation +
                                                   ((uint64_t)id << 56))));
    /* Paired with CF_INVALID -> fence -> marker in retirement. */
    retro_atomic_thread_fence_seq_cst();
    if (tb_cflags(tb) & CF_INVALID) {
        retro_atomic_store_relaxed_64(&e[0], 0);
    }
}

/* A block of TCG's was invalidated: the entries it has go, wherever they
 * are (xd_tcg_where), and the others stay. Forgetting the whole table here
 * made nearly every computed jump of Need for Speed Most Wanted ask the
 * lookup: it stores into a page of its code 400 times a second (NNshi).
 * Never-published blocks have none. Atomic byte access preserves xd_fp. */
void xd_tcg_cache_forget(const TranslationBlock *tb)
{
    uintptr_t code = (uintptr_t)tb->tc.ptr;
    retro_atomic_64_t *w;
    int n;

    retro_atomic_thread_fence_seq_cst();
    if (__atomic_load_n(&tb->xd_ret, __ATOMIC_RELAXED) != 0xFE) {
        return;
    }
    xd_stats.purge_tcg++;
    w = xd_tcg_where_of(code);
    for (n = 0; n < XD_TCG_WAYS; n++) {
        uint64_t note = (uint64_t)retro_atomic_load_acquire_64(&w[n]);

        if (note && note >> 16 == code) {
            retro_atomic_64_t *e =
                &XD_RET_T(2 * (((size_t)1 << XD_RET_BITS) + (note & 0xFFFF)));

            if ((uint64_t)retro_atomic_load_acquire_64(&e[1]) == code) {
                retro_atomic_store_relaxed_64(&e[0], 0);
                xd_stats.forgets_tcg++;
            }
        }
    }
}

static uint8_t *xd_chain_at(TranslationBlock *tb, int n, uint8_t **stub)
{
    const uint8_t *meta = (const uint8_t *)tb->tc.ptr + tb->tc.size -
                          XD_META_SIZE;
    unsigned at = lduw_le_p(meta + 20 + 2 * n);

    *stub = (uint8_t *)tb->tc.ptr + lduw_le_p(meta + 24 + 2 * n);
    return at ? (uint8_t *)tb->tc.ptr + at : NULL;
}

void xd_chain(TranslationBlock *tb, int n, const TranslationBlock *next)
{
    uint8_t *stub, *at = xd_chain_at(tb, n, &stub);

    if (at) {
        /* a direct jump stays in its page: the next block is at the
         * address jumped to when it was made for that page */
        const uint8_t *to = next && next->xd_entry &&
                            !((xd_block_pc(next) ^ xd_block_pc(tb)) &
                              TARGET_PAGE_MASK)
                            ? (const uint8_t *)next->tc.ptr + next->xd_entry
                            : stub;

        retro_atomic_store_relaxed_int((retro_atomic_int_t *)at,
                                       (int)(to - (at + 4)));
    }
}

size_t xd_prologue(void *buf, const void *tb_ret)
{
    const char *why = NULL;
    size_t n;

    xd_latched = 1;
    if (!xd_requested) {
        return 0;
    }
    if (!xd_host_init(&why)) {
        warn_report("CPU Core: Direct x86 is not available (%s); "
                    "using the recompiler", why ? why : "unknown");
        return 0;
    }
    if (tcg_splitwx_diff) {
        warn_report("CPU Core: Direct x86 needs a writable code buffer; "
                    "using the recompiler");
        return 0;
    }
    {
        /* x87, MMX and SSE directly, unless the tests ask for the
         * blocks without them */
        uint8_t probe[512] QEMU_ALIGNED(16);

        memset(probe, 0, sizeof(probe));
        asm volatile("fxsave %0" : "+m" (probe));
        xd_mxcsr_mask = ldl_le_p(probe + 28);
        if (!xd_mxcsr_mask) {
            xd_mxcsr_mask = 0xFFBF;
        }
        xd_fp_on = !getenv("XEMU_XD_NO_FP");
    }
    n = xd_fault_stub_emit(buf, &xd_fault, xd_fault_enter,
#ifdef _WIN32
                           1,
#else
                           0,
#endif
                           xd_fp_on ? &xd_fp : NULL,
                           (int)offsetof(CPUState, neg.xd_fp_live) -
                           (int)sizeof(CPUState),
                           offsetof(XDFpArea, host_fcw),
                           offsetof(XDFpArea, host_mxcsr),
                           (cpuinfo & CPUINFO_AVX1) != 0);

    xd_cfg.off_regs = offsetof(CPUX86State, regs);
    xd_cfg.off_eip = offsetof(CPUX86State, eip);
    xd_cfg.off_cc_src = offsetof(CPUX86State, cc_src);
    xd_cfg.off_cc_op = offsetof(CPUX86State, cc_op);
    xd_cfg.off_df = offsetof(CPUX86State, df);
    xd_cfg.off_eflags = offsetof(CPUX86State, eflags);
    xd_cfg.off_fs_base = offsetof(CPUX86State, segs[R_FS].base);
    xd_cfg.off_budget_low = (int)offsetof(CPUState, neg.icount_decr.u16.low) -
                            (int)sizeof(CPUState);
    xd_cfg.off_budget_high = (int)offsetof(CPUState, neg.icount_decr.u16.high) -
                             (int)sizeof(CPUState);
    xd_cfg.off_budget_all = (int)offsetof(CPUState, neg.icount_decr.u32) -
                            (int)sizeof(CPUState);
    /* (no idle detection in this core: its blocks never count it) */
    xd_cfg.off_quiet = 0;
    xd_cfg.off_fp_live = (int)offsetof(CPUState, neg.xd_fp_live) -
                         (int)sizeof(CPUState);
    xd_cfg.off_fp_left = (int)offsetof(CPUState, neg.xd_fp_left) -
                         (int)sizeof(CPUState);
    xd_cfg.off_fpuc = offsetof(CPUX86State, fpuc);
    xd_cfg.fp_raise = !g_config.perf.hard_fpu;
    xd_cfg.off_fpip = offsetof(CPUX86State, fpip);
    xd_cfg.off_fpdp = offsetof(CPUX86State, fpdp);
    xd_cfg.off_fpcs = offsetof(CPUX86State, fpcs);
    xd_cfg.off_fpds = offsetof(CPUX86State, fpds);
    xd_cfg.off_seg_sel = offsetof(CPUX86State, segs[0].selector);
    xd_cfg.seg_stride = sizeof(SegmentCache);
    xd_cfg.avx = (cpuinfo & CPUINFO_AVX1) != 0;
    if (xd_fp_on) {
        /* (the helpers TCG's blocks call: the option's, as translate.c
         * takes it) */
        static void (*const helpers[2][8])(CPUX86State *) = {
            { helper_f2xm1__soft, helper_fyl2x__soft, helper_fptan__soft,
              helper_fpatan__soft, helper_fyl2xp1__soft,
              helper_fsincos__soft, helper_fsin__soft, helper_fcos__soft },
            { helper_f2xm1__hard, helper_fyl2x__hard, helper_fptan__hard,
              helper_fpatan__hard, helper_fyl2xp1__hard,
              helper_fsincos__hard, helper_fsin__hard, helper_fcos__hard }
        };
        int k;

        xd_cfg.fp_area = xd_addr(&xd_fp);
        xd_cfg.fp_fill = xd_addr(xd_fp_fill);
        xd_cfg.fp_spill = xd_addr(xd_fp_spill);
        xd_cfg.fp_call = xd_addr(xd_fp_call);
        for (k = 0; k < 8; k++) {
            xd_cfg.fp_helper[k] = xd_addr(helpers[!!g_config.perf.hard_fpu][k]);
        }
    }
    xd_cfg.bail = xd_addr(xd_bail);
    xd_cfg.cc_eflags = CC_OP_EFLAGS;
    xd_cfg.quiet_reset = 0;
#ifdef _WIN32
    xd_cfg.win64 = 1;
#endif
    xd_cfg.mirror_base = xd_addr(xd_mirror_base());
    xd_cfg.tb_ret = xd_addr(tb_ret);
    xd_cfg.lookup = xd_addr(xd_lookup_tb_ptr);
    xd_cfg.flags_sync = xd_addr(xd_flags_sync);
    xd_cfg.moved = xd_addr(xd_moved);
    xd_cfg.left = xd_addr(xd_left);
    {
        int id;

        for (id = 0; id < XD_RET_IDS; id++) {
            retro_atomic_store_relaxed_64(
                &XD_RET_W(id), (int64_t)(((uint64_t)id << 56) |
                                         ((uint64_t)1 << 32)));
        }
    }
    xd_cfg.ret_cache = xd_addr(&XD_RET_T(0));
    xd_cfg.ret_cache_bits = XD_RET_BITS;
    n += xd_emit_thunks(&xd_cfg, (uint8_t *)buf + n,
                        xd_addr((uint8_t *)buf + n));
    xd_fault_arm(tcg_init_ctx.code_gen_buffer,
                 (const char *)tcg_init_ctx.code_gen_buffer +
                 tcg_init_ctx.code_gen_buffer_size, buf, &xd_fault);
    xd_pt.pt = g_new0(XDPt, 1024);
    xd_pt_reset();
    xd_active = 1;
    info_report("CPU Core: Direct x86");
    return n;
}

void xd_tlb_flushed(void)
{
    xd_mirror_flush();
    xd_pt_reset();
}

void xd_tlb_guest_flushed(void)
{
    xd_pt.pending = true;
}

void xd_tlb_revalidate(CPUState *cs)
{
    CPUX86State *env = cpu_env(cs);
    unsigned i, j, k;

    if (!xd_active || !xd_pt.pending) {
        return;
    }
    xd_pt.pending = false;
    if (!xd_pt.on || (xd_pt.keyed && !xd_pt_key_now(env))) {
        xd_tlb_flushed();
        xd_stats.flushes++;
        return;
    }
    xd_stats.kept++;
    if (!xd_pt.keyed || !(xd_pt.cr0 & CR0_PG_MASK)) {
        return; /* nothing is shown; or what is, without page tables */
    }
    if (memcmp(xd_pt.pd, xd_pt.pd_snap, sizeof(xd_pt.pd_snap))) {
        for (i = 0; i < 1024; i++) {
            uint32_t pde = ldl_le_p(&xd_pt.pd[i]);

            if (pde != xd_pt.pd_snap[i]) {
                if (xd_pt_changed(xd_pt.pd_snap[i], pde)) {
                    xd_pt_drop_table(i);
                }
                xd_pt.pd_snap[i] = pde;
            }
        }
    }
    for (k = 0; k < xd_pt.n; k++) {
        XDPt *pt = &xd_pt.pt[i = xd_pt.list[k]];

        if (!memcmp(pt->host, pt->snap, sizeof(pt->snap))) {
            continue;
        }
        for (j = 0; j < 1024; j++) {
            uint32_t pte = ldl_le_p(&pt->host[j]);

            if (pte != pt->snap[j]) {
                if (xd_pt_changed(pt->snap[j], pte)) {
                    xd_mirror_unmap((i << 10) | j);
                }
                pt->snap[j] = pte;
            }
        }
    }
}

void xd_tlb_watch_changed(const void *host, size_t len)
{
    xd_mirror_unmap_ram(host, len);
}

void xd_tlb_page_flushed(unsigned long long vaddr)
{
    if (vaddr <= UINT32_MAX) {
        xd_mirror_unmap((uint32_t)vaddr >> 12);
    }
}

void xd_tlb_write_trapped(const void *host, size_t len)
{
    xd_mirror_protect(host, len);
}

bool xd_block_prepare(CPUState *cpu, const TranslationBlock *tb, vaddr pc,
                      uint32_t flags, uint64_t cs_base, uint32_t cflags,
                      tb_page_addr_t phys_pc, void *host_pc, int max_insns,
                      XDBlock *b)
{
    const uint32_t need = HF_PE_MASK | HF_CS32_MASK | HF_SS32_MASK;
    const uint32_t deny = HF_ADDSEG_MASK | HF_CPL_MASK | HF_INHIBIT_IRQ_MASK |
                          HF_SMM_MASK | HF_LMA_MASK | HF_CS64_MASK |
                          HF_IOBPT_MASK | TF_MASK | RF_MASK | VM_MASK |
                          AC_MASK;
    const uint32_t cdeny = CF_XD_OFF | CF_NO_GOTO_TB | CF_NO_GOTO_PTR |
                           CF_SINGLE_STEP | CF_MEMI_ONLY | CF_NOIRQ |
                           CF_BP_PAGE;
    int idx;

    if ((flags & need) != need || (flags & deny) || (cflags & cdeny) ||
        cs_base != 0 || phys_pc == -1 || !host_pc) {
        /* (not for the single instructions TCG is given to run) */
        if (phys_pc != -1 && !(cflags & cdeny)) {
            xd_why_note((uint32_t)phys_pc, XD_WHY_STATE);
        }
        return false;
    }
    /* the mirror has one set of access rights: the first seen here */
    idx = cpu_mmu_index(cpu, false);
    if (xd_mmu_idx < 0) {
        xd_mmu_idx = idx;
    } else if (xd_mmu_idx != idx) {
        return false;
    }

    memset(b, 0, sizeof(*b));
    b->code = host_pc;
    b->pc = (uint32_t)pc;
    b->code_len = TARGET_PAGE_SIZE - (b->pc & ~TARGET_PAGE_MASK);
    b->max_insns = MIN(max_insns, XD_MAX_INSNS);
    b->use_budget = (cflags & CF_USE_ICOUNT) != 0;
    b->irq_check = 1;
    b->quiet = 0;
    b->same_page_only = 1;
    /* a block of a page, not of an address, knows its address from EIP */
    b->pc_guard = (cflags & CF_PCREL) != 0;
    b->ret_id = xd_ret_id(flags, true);
    b->ret_cache = b->ret_id >= 0;
    b->tb = xd_addr(tb);
    b->stop = xd_site_stop;
    /* x87, MMX and SSE where TCG would raise no exception for them (it
     * tells from these flags too) and the guest has every floating-point
     * exception masked, but for the x87's division by zero (xd_fp_allowed):
     * an unmasked one is delivered by TCG alone. (A
     * block made now and entered when one is unmasked leaves before its
     * first instruction: xd_fp_fill.) */
    if (xd_fp_on && !(flags & (HF_EM_MASK | HF_TS_MASK)) &&
        (cpu_env(cpu)->features[FEAT_1_EDX] & xd_fp_cpuid) == xd_fp_cpuid &&
        xd_fp_allowed(cpu_env(cpu))) {
        b->fp = XD_FP_X87 | (flags & HF_OSFXSR_MASK ? XD_FP_SSE : 0);
        xd_stats.fp_ok++;
    } else {
        CPUX86State *env = cpu_env(cpu);

        if (flags & (HF_EM_MASK | HF_TS_MASK)) {
            xd_stats.nofp_flags++;
        } else if (((env->fpuc | XD_FCW_ZM) & XD_FCW_MASKS) != XD_FCW_MASKS) {
            xd_stats.nofp_x87++;
        } else if (env->fpus & 0x80) {
            xd_stats.nofp_pending++;
        } else if ((env->mxcsr & XD_MXCSR_MASKS) != XD_MXCSR_MASKS) {
            xd_stats.nofp_sse++;
        } else {
            xd_stats.nofp_other++;
        }
        xd_stats.nofp_fpuc = env->fpuc;
        xd_stats.nofp_fpus = env->fpus;
        xd_stats.nofp_mxcsr = env->mxcsr;
    }
    return true;
}

const XDConfig *xd_config(void)
{
    return &xd_cfg;
}

void xd_block_done(TranslationBlock *tb, const XDBlock *b)
{
    if (!b) {
        xd_stats.refused++;
        if (tb_page_addr0(tb) != -1) {
            xd_why_note((uint32_t)tb_page_addr0(tb), XD_WHY_REFUSED);
        }
        return;
    }
    xd_stats.blocks++;
    xd_stats.insns += b->n_insns;
    xd_stats.fp_blocks += b->has_fp;
    tb->xd_entry = b->n_entry;
    tb->xd_fp = b->has_fp;
    tb->xd_ret = b->ret_cache ? b->ret_id : 0xFF;
    stq_le_p((uint8_t *)b->out + b->out_len - XD_META_SIZE + 12,
             xd_clock(current_cpu));
    /* A direct block takes the flags in any form and leaves them as
     * CC_OP_EFLAGS: one block for every class of CC_OP (cpu-boost.h). */
    if (xemu_cpu_boost) {
        tb->flags |= XEMU_TB_CF_ANY;
    }
}

int xd_cc_op_dynamic(void)
{
    return CC_OP_DYNAMIC;
}

/* One line of the counts, through the caller's out (the log, the vCPU
 * profile's file) */
static void G_GNUC_PRINTF(3, 4) xd_line(void (*out)(void *, const char *),
                                        void *opaque, const char *fmt, ...)
{
    va_list ap;
    char *line;

    va_start(ap, fmt);
    line = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    out(opaque, line);
    g_free(line);
}

void xd_stats_lines(void (*out)(void *opaque, const char *line), void *opaque)
{
    xd_stats_on = false;
    if (!xd_active) {
        return;
    }
    {
        xd_line(out, opaque, "CPU Core: Direct x86: %" PRIu64 " blocks of %" PRIu64
                    " instructions, %" PRIu64 " left to the recompiler; %"
                    PRIu64 " pages mapped, %" PRIu64 " instructions run by "
                    "the recompiler at %" PRIu64 " sites; %" PRIu64
                    " clean pages dirtied, %" PRIu64 " blocks given back, %"
                    PRIu64 " of those taken again, %" PRIu64 " flushes of every page, %" PRIu64 " kept",
                    xd_stats.blocks, xd_stats.insns, xd_stats.refused,
                    xd_stats.maps, xd_stats.steps, xd_stats.sites,
                    xd_stats.dirtied, xd_stats.left, xd_stats.retaken,
                    xd_stats.flushes, xd_stats.kept);
        {
            unsigned long fails, full, err;

            xd_mirror_counts(&fails, &full, &err);
            xd_line(out, opaque, "CPU Core: Direct x86: the host refused %lu page "
                        "mappings (last error %lu) and ran out of them %lu "
                        "times", fails, err, full);
        }
        xd_line(out, opaque, "CPU Core: Direct x86: %" PRIu64 " blocks with x87, MMX "
                    "or SSE; the floating-point state loaded %" PRIu64
                    " times and refused %" PRIu64 " times, %" PRIu64
                    " helpers called in blocks; %" PRIu64
                    " instructions left to the recompiler when reached, %"
                    PRIu64 " for a fault that is not the mirror's",
                    xd_stats.fp_blocks, xd_stats.fp_fills,
                    xd_stats.fp_refused, xd_stats.fp_calls, xd_stats.bails,
                    xd_stats.others);
        xd_line(out, opaque, "CPU Core: Direct x86: floating point allowed in "
                    "%" PRIu64 " blocks asked for; not in %" PRIu64
                    " for CR0 (EM, TS), %" PRIu64 " for an x87 exception "
                    "unmasked, %" PRIu64 " for one pending, %" PRIu64
                    " for an SSE exception unmasked, %" PRIu64 " otherwise; "
                    "the last with FCW 0x%04x, FSW 0x%04x, MXCSR 0x%08x",
                    xd_stats.fp_ok, xd_stats.nofp_flags, xd_stats.nofp_x87,
                    xd_stats.nofp_pending, xd_stats.nofp_sse,
                    xd_stats.nofp_other, xd_stats.nofp_fpuc,
                    xd_stats.nofp_fpus, xd_stats.nofp_mxcsr);
        xd_line(out, opaque, "CPU Core: Direct x86: division by zero unmasked "
                    "in %" PRIu64 " of the floating-point states loaded, %"
                    PRIu64 " stored after one", xd_stats.fp_zm,
                    xd_stats.fp_ze);
        xd_line(out, opaque, "CPU Core: Direct x86: x87 stack: loaded %" PRIu64
                    " times with the register a push takes in use; %" PRIu64
                    " stack faults in blocks, %" PRIu64 " of them overflows",
                    xd_stats.fp_full, xd_stats.fp_sf, xd_stats.fp_overflow);
        xd_line(out, opaque, "CPU Core: Direct x86: %" PRIu64 " computed jumps looked "
                    "up (%" PRIu64 " to the recompiler's blocks, %" PRIu64
                    " not kept), %" PRIu64 " times all forgotten, %" PRIu64
                    " times one direct block's, %" PRIu64 " a recompiler "
                    "block's",
                    xd_stats.lookups, xd_stats.lookups_tcg, xd_stats.nocache,
                    xd_stats.purges, xd_stats.forgets, xd_stats.forgets_tcg);
        xd_line(out, opaque, "CPU Core: Direct x86: computed jumps that asked: "
                    "%" PRIu64 " found no entry, %" PRIu64 " an earlier "
                    "generation's, %" PRIu64 " another block's, %" PRIu64
                    " their own, %" PRIu64 " no form for the flags; all "
                    "forgotten by %" PRIu64 " page flushes, %" PRIu64
                    " full flushes; %" PRIu64 " recompiler blocks of it "
                    "invalidated",
                    xd_stats.miss_empty, xd_stats.miss_old, xd_stats.miss_other,
                    xd_stats.miss_match, xd_stats.miss_noform,
                    xd_stats.purge_page,
                    xd_stats.purges - xd_stats.purge_page, xd_stats.purge_tcg);
        xd_line(out, opaque, "CPU Core: Direct x86: %" PRIu64 " full TLB flushes "
                    "left the computed jumps' table (its %u pages mapped as "
                    "they were%s); %" PRIu64 " stores into pages of code",
                    xd_stats.flush_kept, xd_ret_nlist,
                    xd_ret_list_full ? ", too many to check" : "",
                    xd_stats.code_writes);
        xd_line(out, opaque, "CPU Core: Direct x86: blocks invalidated (direct "
                    "ones): %" PRIu64 " (%" PRIu64 ") by writes not the CPU's, "
                    "%" PRIu64 " (%" PRIu64 ") by the CPU's stores, %" PRIu64
                    " (%" PRIu64 ") given back, %" PRIu64 " (%" PRIu64
                    ") otherwise",
                    xd_stats.inval[1], xd_stats.inval_direct[1],
                    xd_stats.inval[2] + xd_stats.inval[4] + xd_stats.inval[5] +
                    xd_stats.inval[6] + xd_stats.inval[7] + xd_stats.inval[8],
                    xd_stats.inval_direct[2] + xd_stats.inval_direct[4] +
                    xd_stats.inval_direct[5] + xd_stats.inval_direct[6] +
                    xd_stats.inval_direct[7] + xd_stats.inval_direct[8],
                    xd_stats.inval[3], xd_stats.inval_direct[3],
                    xd_stats.inval[0], xd_stats.inval_direct[0]);
        xd_line(out, opaque, "CPU Core: Direct x86: the CPU's stores into code "
                    "(blocks invalidated, direct ones) from recompiler blocks "
                    "%" PRIu64 " (%" PRIu64 ", %" PRIu64 "), direct blocks "
                    "%" PRIu64 " (%" PRIu64 ", %" PRIu64 "), no return address "
                    "%" PRIu64 " (%" PRIu64 ", %" PRIu64 "), PC-relative blocks "
                    "%" PRIu64 " (%" PRIu64 ", %" PRIu64 "), code not a block's "
                    "%" PRIu64 " (%" PRIu64 ", %" PRIu64 ")",
                    xd_stats.store_from[0], xd_stats.inval[4], xd_stats.inval_direct[4],
                    xd_stats.store_from[1], xd_stats.inval[5], xd_stats.inval_direct[5],
                    xd_stats.store_from[2], xd_stats.inval[6], xd_stats.inval_direct[6],
                    xd_stats.store_from[3], xd_stats.inval[7], xd_stats.inval_direct[7],
                    xd_stats.store_from[4], xd_stats.inval[8], xd_stats.inval_direct[8]);
        xd_line(out, opaque, "CPU Core: Direct x86: %" PRIu64 " stores beside "
                    "the code of pages that lose only the blocks a store "
                    "overlaps, %" PRIu64 " times a page became one, %" PRIu64
                    " times one went back for too many stores",
                    xd_stores_beside, xd_pages_precise, xd_pages_dear);
        for (int w = 0; w < 2; w++) {
            unsigned int i, k, best;
            bool used[XD_INVAL_PAGES] = { false };

            for (k = 0; k < 6; k++) {
                best = XD_INVAL_PAGES;
                for (i = 0; i < XD_INVAL_PAGES; i++) {
                    if (!used[i] && xd_inval_pages[w][i].count &&
                        (best == XD_INVAL_PAGES ||
                         xd_inval_pages[w][i].count >
                         xd_inval_pages[w][best].count)) {
                        best = i;
                    }
                }
                if (best == XD_INVAL_PAGES) {
                    break;
                }
                used[best] = true;
                xd_line(out, opaque, "CPU Core: Direct x86: blocks invalidated "
                            "by %s at physical page 0x%05x000: %" PRIu64,
                            w ? "the CPU's stores" : "writes not the CPU's",
                            xd_inval_pages[w][best].page,
                            xd_inval_pages[w][best].count);
            }
        }
        {
            /* the stores' top instructions */
            unsigned int i, k, best;
            bool used[XD_CODE_WRITERS] = { false };

            for (k = 0; k < 10; k++) {
                best = XD_CODE_WRITERS;
                for (i = 0; i < XD_CODE_WRITERS; i++) {
                    if (!used[i] && xd_code_writers[i].count &&
                        (best == XD_CODE_WRITERS ||
                         xd_code_writers[i].count > xd_code_writers[best].count)) {
                        best = i;
                    }
                }
                if (best == XD_CODE_WRITERS) {
                    break;
                }
                used[best] = true;
                /* xd_code_store's tags: 0xe the CPU state's EIP for a
                 * store with no return address, 0xf for one from code
                 * that is not a block's, 0xd a PC-relative block's */
                xd_line(out, opaque, "CPU Core: Direct x86: store into code "
                            "by 0x%08x x%" PRIu64 ", last to 0x%08x",
                            xd_code_writers[best].eip,
                            xd_code_writers[best].count,
                            xd_code_writers[best].addr);
            }
        }
    }
}

void xd_stats_begin(void)
{
    memset(&xd_stats, 0, sizeof(xd_stats));
    xd_stores_beside = xd_pages_precise = xd_pages_dear = 0;
    memset(xd_inval_pages, 0, sizeof(xd_inval_pages));
    memset(xd_code_writers, 0, sizeof(xd_code_writers));
    xd_stats_on = true;
}

static void xd_stats_info(void *opaque, const char *line)
{
    info_report("%s", line);
}

void xd_stats_report(void)
{
    if (getenv("XEMU_XD_STATS")) {
        xd_stats_lines(xd_stats_info, NULL);
    }
}

#else /* !XD_AVAILABLE */

void xd_request(int on)
{
    (void)on;
}

void xd_stats_report(void)
{
}

void xd_stats_lines(void (*out)(void *opaque, const char *line), void *opaque)
{
}

void xd_stats_begin(void)
{
}

const char *xd_why(uint32_t at)
{
    return "not known";
}

#endif
