/*
 * x86 direct CPU core: the block translator.
 *
 * The guest is x86-32 and so, on these hosts, is the machine: a guest
 * instruction is re-encoded as the x86-64 instruction that does the same,
 * with the guest's registers in the host's and its flags in the host's
 * flags - and its x87, MMX and SSE state in the host's while blocks with
 * such instructions run. This file is the translator alone. It knows nothing of QEMU: what
 * it needs of the CPU state's layout and of the code around it comes in
 * XDConfig, so it builds and is tested on its own.
 *
 * Plain C89, no dependencies.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef XD_TRANSLATE_H
#define XD_TRANSLATE_H

/* The most guest instructions in a block */
#define XD_MAX_INSNS 64

/* The most host bytes a block of n instructions takes */
#define XD_CODE_BOUND(n) (2048u + 192u * (unsigned)(n))

/* The last 32 bytes of a block's code. Three 32-bit counts down from
 * XD_LEAVES: the times each direct exit, then the computed jumps, may
 * still leave for a block that is not the translator's (XDConfig.left;
 * the third is the lookup's to keep). 64 bits of the caller's (zero).
 * For each direct exit, 16 bits, the offset of the rel32 XDBlock.chain
 * names (0: none); for each, 16 bits, the offset that rel32 jumps to
 * when it is not patched; then the block's address, 32 bits. */
#define XD_META_SIZE  32
#define XD_LEAVES     64

/* No fixed exit slot: the computed lookup's C-side LEFT observation. */
#define XD_LEFT_COMPUTED 2u

/* The x87, MMX and SSE instructions at the start of a block that make it
 * worth taking up to an instruction the translator does not take */
#define XD_FP_PART 3

/* The thunks' code is at most this */
#define XD_THUNKS_SIZE 1024

/* What a block may hold beside the integer instructions (XDBlock.fp):
 * x87 and MMX, and SSE. Its caller knows whether the guest may run them
 * without an exception of the guest's (CR0.EM, CR0.TS, CR4.OSFXSR). */
#define XD_FP_X87 1
#define XD_FP_SSE 2

/* Where the guest's floating-point state is while it is not the host's:
 * the image FXSAVE makes of it and FXRSTOR takes, and beside it what the
 * thunks keep of the host's own. 16-byte aligned, by whoever owns it. */
typedef struct XDFpArea {
    unsigned char image[512];
    unsigned char host_xmm[2][16]; /* Windows: XMM6 and XMM7 */
    unsigned int host_mxcsr;
    unsigned short host_fcw;
    unsigned short cw;             /* a control or status word in passing */
    unsigned int pad[2];
} XDFpArea;

/* The image's fields */
#define XD_FX_FCW   0
#define XD_FX_FSW   2
#define XD_FX_FTW   4    /* one bit a register: 1 valid */
#define XD_FX_MXCSR 24
#define XD_FX_ST    32   /* eight of 16 bytes, from the top of the stack */
#define XD_FX_XMM   160  /* sixteen of 16 bytes */

/* The control word's bits FLDCW may change in a block: all but the
 * exception masks and the precision (the caller's blocks are made for
 * one precision; an exception unmasked is the other translator's) */
#define XD_FCW_KEPT 0x033Fu

/* The mask of the division by zero (and in the status word, that it
 * happened). A guest may have it unmasked in a block (Need for Speed: Most
 * Wanted does): the host's control word has it masked, and the caller
 * raises the guest's exception from the status word (fp_spill). */
#define XD_FCW_ZM 0x04

/* Where in XDConfig.ret_cache the block at pc is, for blocks of ret_id id
 * and a table of 1 << bits pairs */
#define XD_RET_MIX 0x9E5u
#define XD_RET_INDEX(pc, id, bits) \
    ((((pc) ^ ((pc) >> (bits))) ^ ((unsigned)(id) * XD_RET_MIX)) & \
     ((1u << (bits)) - 1))

/* Guest register n's host register */
extern const unsigned char xd_host_reg[8];

/* An address the generated code calls or jumps to */
typedef struct XDAddr {
    unsigned int lo, hi;
} XDAddr;

typedef struct XDConfig {
    /* Offsets from the CPU state pointer the code runs with (r14) */
    int off_regs;        /* eight 32-bit registers, x86 order */
    int off_eip;
    int off_cc_src;      /* 32 bits: the flags, when off_cc_op is cc_eflags */
    int off_cc_op;       /* 32 bits */
    int off_df;          /* 32 bits: 1 or -1 */
    int off_eflags;      /* 32 bits: the flags that are not the six
                            arithmetic ones (RF among them) */
    int off_fs_base;     /* 32 bits */
    int off_budget_low;  /* 16 bits: the instruction budget */
    int off_budget_high; /* 16 bits, signed: negative, leave */
    int off_budget_all;  /* 32 bits, signed: both (no budget) */
    int off_quiet;       /* 32 bits: the store-free run's count */
    int cc_eflags;       /* off_cc_op's value for flags in off_cc_src */
    int quiet_reset;     /* off_quiet's value after a store */
    int win64;           /* Windows calling convention */
    int avx;             /* the host has AVX (VZEROUPPER after C code) */
    int off_fp_live;     /* 8 bits: the guest's floating-point state is
                            the host's (else it is the CPU state's) */
    int off_fp_left;     /* 8 bits: ... and it was when the spill thunk
                            last ran (the caller's to read) */
    int off_fpuc;        /* 16 bits (32 are read): the control word; while
                            the state is the host's, all but its rounding */
    int fp_raise;        /* a division by zero is raised when unmasked */
    int off_fpip;        /* 32 bits each: the last x87 instruction's */
    int off_fpdp;
    int off_fpcs;        /* 16 bits each */
    int off_fpds;
    int off_seg_sel;     /* 32 bits: ES's selector; then CS, SS, DS, FS,
                            GS, each seg_stride bytes on */
    int seg_stride;
    XDAddr mirror_base;  /* host address of guest address 0 */
    XDAddr tb_ret;       /* leaves the code: rax is the exit value */
    XDAddr lookup;       /* void *(*)(env, tb): the code of the block at
                            off_eip, entered as from the code around; tb
                            is the block that asks */
    XDAddr left;         /* void (*)(env, tb, unsigned slot): cold fixed
                            exit 0/1; budget is published/reloaded around
                            the call when enabled. Computed C callers
                            use XD_LEFT_COMPUTED, never a fixed slot. */
    XDAddr flags_sync;   /* void (*)(env): flags to off_cc_src */
    XDAddr moved;        /* void (*)(env): XDBlock.pc_guard failed; it does
                            not come back */
    XDAddr fp_area;      /* an XDFpArea */
    XDAddr fp_fill;      /* int (*)(env): the guest's floating-point state
                            to fp_area's image, to be the host's. Zero:
                            it may not be (an exception is unmasked) */
    XDAddr fp_spill;     /* void (*)(env): the image back */
    /* The x87 instructions the caller's other translator computes its own
     * way (a processor's results for them are its own): D9 F0-F3, F9, FB,
     * FE, FF in that order - F2XM1, FYL2X, FPTAN, FPATAN, FYL2XP1,
     * FSINCOS, FSIN, FCOS. For each, what fp_call is given to run it, or
     * zero: a block does not hold it. */
    XDAddr fp_helper[8];
    XDAddr fp_call;      /* void (*)(env, helper): runs helper on the
                            guest's floating-point state, which is in
                            fp_area's image before and after */
    XDAddr bail;         /* void (*)(env, tb): the instruction at off_eip
                            is not the block's to run, the guest's state
                            is the CPU state's; it does not come back */
    /* The blocks entered by a computed jump: 1 << ret_cache_bits pairs of
     * 64-bit words, a key and the address of that block's second way in;
     * then as many for the caller's other blocks (entered once the
     * guest's state is spilled), a key and the address of the code.
     * A key is the guest address, with the high half of a 64-bit word
     * above it: the word XDBlock.ret_id + 1 words before the table.
     * Changing the words forgets them all. A block's pair is the one
     * XD_RET_INDEX gives for its address and ret_id: functions are
     * aligned and a game's sections far apart, so the address's low bits
     * alone put many of them in each other's place. */
    XDAddr ret_cache;
    int ret_cache_bits;
    /* xd_emit_thunks()'s */
    XDAddr fill, spill;
    XDAddr fp_fill_thunk, fp_call_thunk;
} XDConfig;

/* Why a block may not hold an instruction */
typedef int (*XDStopFn)(void *opaque, unsigned int pc);

typedef struct XDBlock {
    /* in */
    const unsigned char *code; /* the guest's bytes at pc */
    unsigned int pc;
    unsigned int code_len;     /* bytes that may be read (to the page's end) */
    int max_insns;
    int use_budget;            /* count instructions off the budget */
    int irq_check;             /* leave when asked to (off_budget_high) */
    int quiet;                 /* 0 off, 1 reset at stores, 2 and count */
    int same_page_only;        /* direct exits only inside pc's page */
    int pc_guard;              /* the block may be entered at another
                                  address than pc (off_eip tells, valid at
                                  entry and kept so at every exit): it
                                  then leaves through XDConfig.moved */
    XDAddr tb;                 /* the exit value's block pointer */
    int ret_id;                /* ... under this number (below) */
    int ret_cache;             /* computed jumps look in XDConfig.ret_cache
                                  (the block's kind is the table's) */
    int fp;                    /* XD_FP_*: what the block may hold */
    XDStopFn stop;             /* optional: nonzero ends the block before pc */
    void *stop_opaque;
    unsigned char *out;        /* XD_CODE_BOUND(max_insns) bytes */
    XDAddr out_addr;           /* where they will run */
    /* out */
    int n_insns;
    unsigned int guest_len;
    unsigned int out_len;      /* with the 8 bytes of metadata */
    unsigned int insn_pc[XD_MAX_INSNS];
    unsigned short insn_end[XD_MAX_INSNS]; /* host offset past each */
    int jmp_insn[2];           /* offset of a direct exit's rel32, or -1:
                                  the jump every block of the core has */
    int jmp_reset[2];          /* offset past it */
    int chain[2];              /* offset of the rel32 that jumps to it, to
                                  patch to the second way in of a next
                                  block that is the translator's too */
    int n_entry;               /* offset of the second way in */
    int has_fp;                /* it holds x87, MMX or SSE instructions */
} XDBlock;

/* The thunks every block's code calls, XD_THUNKS_SIZE bytes at most, to
 * run at `at`: sets cfg->fill and cfg->spill from the rest of cfg. Returns
 * their size. */
unsigned int xd_emit_thunks(XDConfig *cfg, unsigned char *out, XDAddr at);

/* Translates the block at b->pc. Returns the number of guest instructions
 * taken, 0 when the first one cannot be (the caller's other translator
 * takes the block). */
int xd_translate(const XDConfig *cfg, XDBlock *b);

/* Probe only the first instruction with the same decoder used to emit it.
 * MORE means the supplied span ended before the decode could finish;
 * it never requests a 16th byte. Failed probes leave *length unchanged. */
enum XDDecodeProbe { XD_DECODE_UNSUPPORTED, XD_DECODE_SUPPORTED, XD_DECODE_MORE };
int xd_first_insn_probe(const XDConfig *cfg, const unsigned char *code,
                        unsigned int avail, unsigned int pc, int caps,
                        unsigned int *length);

/* A fault at host_pc, in a block's code, with the host's registers gpr[16]
 * (by their numbers in the instruction encoding): when the instruction
 * there is one of the translator's that runs with host values in the
 * guest's registers (REP MOVS, REP STOS: host addresses in RSI and RDI,
 * the count in pieces, the iterations paid for in advance), makes them
 * the guest's again - R15 the budget as if the iterations not yet run
 * had not been paid for - and returns 1. mirror is XDConfig.mirror_base.
 * The instruction can then be run again as it is (after the page was
 * mapped), or by someone else from the guest's state. */
#if defined(_MSC_VER)
typedef unsigned __int64 xd_reg64;
#else
typedef unsigned long long xd_reg64;
#endif
int xd_fault_fix(const unsigned char *host_pc, xd_reg64 *gpr, XDAddr mirror);

/* The length of the instruction at code if the translator takes it (with
 * every XD_FP_*), else 0 (the tests'). */
int xd_insn_len(const unsigned char *code, unsigned int avail);

#endif
