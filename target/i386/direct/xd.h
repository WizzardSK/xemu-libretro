/*
 * x86 direct CPU core: what the rest of the emulator sees of it.
 *
 * The core's second way to run the guest's code, for x86-64 hosts: blocks
 * the translator of xd-translate.h takes run as the guest's own
 * instructions, floating point included, on guest memory mapped by the
 * host's MMU (xd-host.h); the rest, and every instruction that reaches a
 * device, a page that is not plain RAM or a fault of the guest's, stay
 * TCG's. Off unless asked for
 * (the CPU Core option), and then nothing here does anything.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef XD_H
#define XD_H

#if (defined(__x86_64__) || defined(_M_X64)) && \
    (defined(__linux__) || defined(_WIN32))
#define XD_AVAILABLE 1
#else
#define XD_AVAILABLE 0
#endif

/* The CPU Core option's choice, before the machine is made. */
void xd_request(int on);
/* With XEMU_XD_STATS set: what the direct core did, to the log. */
void xd_stats_report(void);
/* The same counts, a line at a time through out (the vCPU profile);
 * nothing unless the direct core runs. */
void xd_stats_lines(void (*out)(void *opaque, const char *line), void *opaque);
/* A profile starts: the counters from zero. */
void xd_stats_begin(void);
/* Why the block at this place in RAM (its tb_page_addr0) is the
 * recompiler's, in a few words. */
const char *xd_why(uint32_t at);

#if XD_AVAILABLE

/* Set once the direct core runs blocks. */
extern int xd_active;

/* Guest RAM for a new RAM block when the direct core was asked for and
 * the host can: NULL otherwise (the caller's own allocation). */
void *xd_ram_block_alloc(size_t size);
int xd_ram_block_free(void *host, size_t size);

/* After TCG's prologue: the direct core's own code at buf (the fault
 * stub); returns its size. tb_ret is where a block leaves to. */
size_t xd_prologue(void *buf, const void *tb_ret);

/* The soft TLB changed: every page, one page, or pages over RAM at
 * [host, host + len) were made to trap writes again. */
void xd_tlb_flushed(void);
/* ... were dropped because the guest asked (tlb_flush_guest): the pages
 * shown are kept until xd_tlb_revalidate() has compared the guest's page
 * tables with the ones they were mapped by. */
void xd_tlb_guest_flushed(void);
struct CPUState;
void xd_tlb_revalidate(struct CPUState *cpu);
/* ... its entries were dropped only because what is watched in the RAM at
 * [host, host + len) changed: no mapping did. */
void xd_tlb_watch_changed(const void *host, size_t len);
void xd_tlb_page_flushed(unsigned long long vaddr);
void xd_tlb_write_trapped(const void *host, size_t len);

#else

#define xd_active 0

#endif

#endif
