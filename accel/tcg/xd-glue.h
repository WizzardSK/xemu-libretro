/*
 * x86 direct CPU core: between its glue and TCG's block maker.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ACCEL_TCG_XD_GLUE_H
#define ACCEL_TCG_XD_GLUE_H

#include "accel/tcg/tb-cpu-state.h"
#include "target/i386/direct/xd.h"

#if XD_AVAILABLE
#include "target/i386/direct/xd-translate.h"

/* Whether the block tb is to be may be a direct one; fills in what
 * xd_translate() takes but the output buffer. */
bool xd_block_prepare(CPUState *cpu, const TranslationBlock *tb, vaddr pc,
                      uint32_t flags, uint64_t cs_base, uint32_t cflags,
                      tb_page_addr_t phys_pc, void *host_pc, int max_insns,
                      XDBlock *b);
const XDConfig *xd_config(void);
/* The block was made (its key's last word), or b NULL: it is TCG's. */
void xd_block_done(TranslationBlock *tb, const XDBlock *b);
int xd_cc_op_dynamic(void);

/* A direct block's jump n to next: past next's loading of the guest's
 * state when next is a direct block too, else (and for no next block:
 * the jump is reset) to the code that stores it. With the lock of the jump's target held, as the
 * jump every block has is patched. */
void xd_chain(TranslationBlock *tb, int n, const TranslationBlock *next);

/* The table of direct blocks entered by computed jumps. Forgetting it:
 * wherever the jump cache forgets. Adding to it: with the generation read
 * before the block was looked up, so an entry made across a purge is
 * dead. */
void xd_ret_cache_purge(void);
/* ... on a full flush of the TLB: unless its pages are mapped as they were */
void xd_ret_cache_flush_all(CPUState *cpu);
/* For the profile: a block invalidated, by what (tb-maint.c) */
void xd_inval_note(int src, uint32_t page, bool direct);
/* ... and who stored into code: the instruction (a direct block's store)
 * or the recompiler's block (its start), and where */
void xd_code_writer(uint32_t eip, uint32_t addr);
int xd_code_store(uint32_t addr, uintptr_t ra);
/* A profile runs (xd_stats_begin to xd_stats_lines): where the stores
 * into code come from is looked up. */
extern bool xd_stats_on;
/* Stores beside the blocks of a precise page, and pages that became one
 * and stopped being one (tb-maint.c) */
extern uint64_t xd_stores_beside, xd_pages_precise, xd_pages_dear;
/* ... when the guest flushes the page at vaddr from its TLB: only if a
 * block of the table is (or ever was) at an address in it. The CPU
 * thread's. */
void xd_ret_cache_purge_page(unsigned long long vaddr);
/* ... one block's entry, when the block is invalidated */
void xd_ret_cache_forget(const TranslationBlock *tb);
void xd_tcg_cache_forget(const TranslationBlock *tb);
uint64_t xd_ret_cache_generation(void);
/* For the profile: why the computed jump to pc asked the lookup */
void xd_ret_miss(uint64_t generation, vaddr pc, uint32_t flags, bool tcg);
void xd_ret_cache_put(uint64_t generation, vaddr pc, uint32_t flags,
                      const TranslationBlock *tb);
void xd_tcg_cache_put(uint64_t generation, vaddr pc, uint32_t flags,
                      TranslationBlock *tb);
/* helper_lookup_tb_ptr() for the computed jump of direct block from
 * (cpu-exec.c); xd_left_by_lookup() when what it found, target, is not one:
 * true when target is invalid now (taken back from TCG). */
const void *xd_lookup_tb_ptr(CPUArchState *env, TranslationBlock *from);
bool xd_left_by_lookup(CPUArchState *env, TranslationBlock *tb,
                       TranslationBlock *target, TCGTBCPUState s);
/* A fresh computed FP arrival may retire only an advisory LEFT-only target.
 * True requires the caller to return the normal lookup-miss epilogue. */
bool xd_recover_fp_site(CPUArchState *env, const TranslationBlock *from,
                        TranslationBlock *target, vaddr pc, uint32_t flags,
                        uint64_t cs_base, uint32_t cflags);
bool xd_reuse_allowed(CPUState *cpu, const TranslationBlock *tb, vaddr pc,
                       uint32_t flags, uint64_t cs_base, uint32_t cflags);
void xd_lookup_count(int to_tcg, int cached);

/* The soft TLB's answer for an access to addr, with no fault raised and
 * nothing marked dirty: its flags (0: plain RAM, at *phost). */
int xd_tlb_probe(CPUState *cpu, vaddr addr, MMUAccessType access_type,
                 int mmu_idx, void **phost);
/* A store to addr found its page clean (TLB_NOTDIRTY alone): marks it
 * dirty for the devices that track it, as the store's slow path does.
 * False if the page has translated code (the store may change it: TCG's)
 * or stays clean. */
bool xd_tlb_dirty(CPUState *cpu, vaddr addr, int mmu_idx);
/* Drops addr's entry (as any TLB may at any time): the next probe is the
 * guest's page tables as they are now. */
void xd_tlb_forget(CPUState *cpu, vaddr addr, int mmu_idx);
#endif

#endif
