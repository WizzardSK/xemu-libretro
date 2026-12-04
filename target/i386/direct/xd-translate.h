/*
 * x86 direct CPU core: the block translator.
 *
 * The guest is x86-32 and so, on these hosts, is the machine: a guest
 * instruction is re-encoded as the x86-64 instruction that does the same,
 * with the guest's registers in the host's and its flags in the host's
 * flags. This file is the translator alone. It knows nothing of QEMU: what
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
#define XD_CODE_BOUND(n) (1024u + 96u * (unsigned)(n))

/* The last 32 bytes of a block's code. Three 32-bit counts down from
 * XD_LEAVES: the times each direct exit, then the computed jumps, may
 * still leave for a block that is not the translator's (XDConfig.left;
 * the third is the lookup's to keep). 64 bits of the caller's (zero).
 * For each direct exit, 16 bits, the offset of the rel32 XDBlock.chain
 * names (0: none); for each, 16 bits, the offset that rel32 jumps to
 * when it is not patched; then the block's address, 32 bits. */
#define XD_META_SIZE  32
#define XD_LEAVES     64

/* The thunks' code is at most this */
#define XD_THUNKS_SIZE 512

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
    int off_fs_base;     /* 32 bits */
    int off_budget_low;  /* 16 bits: the instruction budget */
    int off_budget_high; /* 16 bits, signed: negative, leave */
    int off_budget_all;  /* 32 bits, signed: both (no budget) */
    int off_quiet;       /* 32 bits: the store-free run's count */
    int cc_eflags;       /* off_cc_op's value for flags in off_cc_src */
    int quiet_reset;     /* off_quiet's value after a store */
    int win64;           /* Windows calling convention */
    XDAddr mirror_base;  /* host address of guest address 0 */
    XDAddr tb_ret;       /* leaves the code: rax is the exit value */
    XDAddr lookup;       /* void *(*)(env, tb): the code of the block at
                            off_eip, entered as from the code around; tb
                            is the block that asks */
    XDAddr left;         /* void (*)(env, tb): tb left XD_LEAVES times by
                            one exit for a block not the translator's */
    XDAddr flags_sync;   /* void (*)(env): flags to off_cc_src */
    XDAddr moved;        /* void (*)(env): XDBlock.pc_guard failed; it does
                            not come back */
    /* The blocks entered by a computed jump: 1 << ret_cache_bits pairs of
     * 64-bit words, a key and the address of that block's second way in;
     * then as many for the caller's other blocks (entered once the
     * guest's state is spilled), a key and the address of the code.
     * A key is the guest address, with the high half of a 64-bit word
     * above it: the word XDBlock.ret_id + 1 words before the table.
     * Changing the words forgets them all. */
    XDAddr ret_cache;
    int ret_cache_bits;
    /* xd_emit_thunks()'s */
    XDAddr fill, spill;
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
} XDBlock;

/* The thunks every block's code calls, XD_THUNKS_SIZE bytes at most, to
 * run at `at`: sets cfg->fill and cfg->spill from the rest of cfg. Returns
 * their size. */
unsigned int xd_emit_thunks(XDConfig *cfg, unsigned char *out, XDAddr at);

/* Translates the block at b->pc. Returns the number of guest instructions
 * taken, 0 when the first one cannot be (the caller's other translator
 * takes the block). */
int xd_translate(const XDConfig *cfg, XDBlock *b);

/* The length of the instruction at code if the translator takes it, else 0
 * (the tests'). */
int xd_insn_len(const unsigned char *code, unsigned int avail);

#endif
