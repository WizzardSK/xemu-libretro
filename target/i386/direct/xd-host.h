/*
 * x86 direct CPU core: the guest's memory in the host's address space.
 *
 * The translated code reaches guest memory at the mirror: 4 GiB of host
 * address space in which guest address x is at xd_mirror_base() + x. A
 * page of it is nothing at first; an access faults, and the fault handler
 * hands the access to the core (the stub's function), which maps the page
 * the guest's page tables put there, readable or writable as the guest may
 * use it right now, or runs the instruction otherwise. The RAM the
 * mirror's pages are views of is allocated here for that: shared memory
 * that maps any number of times.
 *
 * Plain C89 over the host's own interfaces, no dependencies.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef XD_HOST_H
#define XD_HOST_H

#include <stddef.h>

#if defined(_MSC_VER)
typedef unsigned __int64 xd_u64;
#else
typedef unsigned long long xd_u64;
#endif

/* The host registers' numbers in XDFault.gpr: the instruction encoding's */
typedef struct XDFault {
    xd_u64 gpr[16];
    xd_u64 rip;
    xd_u64 rflags;
    xd_u64 addr;   /* the address the access faulted at */
    int write;
    int other;     /* not an access to the mirror: a divide error, a
                      general protection fault (MOVAPS of an address not
                      on a 16-byte boundary) - the instruction is not the
                      block's to run */
} XDFault;

/* Whether this host has what the mirror takes; sets it up at the first
 * call. A reason for the log when not. */
int xd_host_init(const char **why);
/* Everything xd_host_init took, back to the host; no guest code runs. */
void xd_host_exit(void);

unsigned char *xd_mirror_base(void);

/* RAM the mirror can show: size bytes, zeroed, or NULL. */
void *xd_ram_alloc(size_t size);
/* Returns 0 if p is not xd_ram_alloc's. */
int xd_ram_free(void *p, size_t size);

/* Guest page vpage (address >> 12) shows the page of RAM at host, to read
 * or to read and write. epoch is xd_mirror_epoch() from before the caller
 * found out that the page may be written: a page protected since comes
 * out read-only. Returns 0 if host is not xd_ram_alloc's or the host
 * refuses (the caller runs the access another way). The CPU thread's. */
unsigned int xd_mirror_epoch(void);
int xd_mirror_map(unsigned int vpage, const void *host, int writable,
                  unsigned int epoch);
void xd_mirror_unmap(unsigned int vpage);
/* ... every guest page that shows RAM in [host, host + len) */
void xd_mirror_unmap_ram(const void *host, size_t len);
void xd_mirror_flush(void);
/* The pages showing RAM in [host, host + len) become read-only. From any
 * thread. */
void xd_mirror_protect(const void *host, size_t len);
/* Whether anything is mapped (the callers' quick way out). */
int xd_mirror_busy(void);
/* For the log: the pages the host refused to map (they stay the other
 * translator's), the times it was out of mappings and every page was
 * unmapped to make room, and its last error code. */
void xd_mirror_counts(unsigned long *map_failures,
                      unsigned long *full_flushes, unsigned long *os_error);

/* Faults on the mirror from code in [code_lo, code_hi) continue at stub
 * with the registers of the fault in *save; so do the other faults of
 * that code while its R13 is the mirror's base (as in every block of the
 * translator's, and in no other code there). */
void xd_fault_arm(const void *code_lo, const void *code_hi, const void *stub,
                  XDFault *save);

/* The stub's code, at most XD_STUB_SIZE bytes at out: calls
 * fn(arg in r14), then goes on at save->rip with save's registers and
 * flags. Returns its size.
 *
 * fp_area (or NULL) is the translator's XDFpArea and fp_live_off the
 * offset from r14 of the byte that says the guest's floating-point state
 * is the host's: around the call it is then in the area's FXSAVE image
 * (which fn may turn into the CPU state's when it does not come back),
 * and fn runs with the host's own control words, host_fcw_off and
 * host_mxcsr_off into the area. avx: the host has VZEROUPPER, for the
 * way back. */
#define XD_STUB_SIZE 256
unsigned int xd_fault_stub_emit(unsigned char *out, const XDFault *save,
                                const void *fn, int win64,
                                const void *fp_area, int fp_live_off,
                                unsigned int host_fcw_off,
                                unsigned int host_mxcsr_off, int avx);

#endif
