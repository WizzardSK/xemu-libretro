/*
 * x86 direct CPU core: the block translator (xd-translate.h).
 *
 * A block is a straight line of guest instructions, as the other
 * translator's. While blocks of this translator run one after the other,
 * the guest's state is the host's: EAX-EDI in RAX-RDI (but ESP in R12:
 * RSP stays the host's), the flags in the flags. R13 is the host address
 * of guest address 0, R14 the CPU state, R15 the instruction budget,
 * R8-R11 scratch.
 *
 * A block's code has two ways in. Its start is for the code around the
 * translator's blocks, which has the guest's state in the CPU state (and
 * that in RBP): the fill thunk loads it. Past that is where another of
 * the translator's blocks jumps to:
 *
 *   - the block's instructions come off the budget, and the block leaves
 *     if asked to, as every block of the core does (around the flags when
 *     the block needs the ones it was entered with);
 *   - the instructions run, each re-encoded for 64-bit mode. A memory
 *     operand is the host address of the guest's: [reg + disp] becomes
 *     [R13 + reg + disp], anything else has its 32-bit address made in R8
 *     first. Stack instructions are stores and loads through R12;
 *   - a jump leaves the block. It is patched to the next block's second
 *     way in when that is one of the translator's; until then, and for
 *     any other block, it goes to code after the block that stores the
 *     guest's state back (the spill thunk) and leaves as the core's blocks
 *     do. A computed address finds its block's code in a table, or asks.
 *
 * x87, MMX and SSE instructions are the host's own, on the host's
 * floating-point state: a block that has any makes sure, where it checks
 * the budget, that the state is the guest's (XDConfig.off_fp_live; the
 * fp_fill thunk loads it), and the spill thunk gives it back with the
 * registers. The string instructions and DIV are the host's too.
 *
 * Nothing here can fault but a guest memory access, a division and an
 * aligned SSE move, and no guest state has changed for the faulting
 * instruction when one does: the caller's fault handler restarts it
 * where it likes, from the host's registers and flags (REP MOVS and REP
 * STOS: after xd_fault_fix()).
 *
 * Plain C89, no dependencies.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "xd-translate.h"

#include <stddef.h>

const unsigned char xd_host_reg[8] = { 0, 1, 2, 3, 12, 5, 6, 7 };

/* What an instruction does with the flags */
#define F_R 1 /* needs them */
#define F_W 2 /* sets some */
#define F_A 4 /* sets all six */

/* How a register field names its register */
#define RK_NONE 0 /* an opcode extension */
#define RK_GPR  1 /* 16 or 32 bits */
#define RK_BYTE 2 /* 8 bits: 4-7 are AH, CH, DH, BH */
#define RK_VEC  3 /* an x87, MMX or SSE register: the host's of that number */

enum {
    K_PASS,     /* the same instruction */
    K_NONE,     /* nothing */
    K_INCDEC,   /* 40-4F: REX prefixes in 64-bit mode */
    K_PUSH_R,
    K_POP_R,
    K_PUSH_I,
    K_PUSH_E,
    K_JCC,
    K_JMP,
    K_JMP_E,
    K_CALL,
    K_CALL_E,
    K_RET,
    K_LEAVE,
    K_LEA,
    K_OPREG,    /* the register is in the opcode */
    K_XCHG_A,
    K_DF,
    K_FLDCW,
    K_FNSTCW,
    K_FWAIT,
    K_FPCALL,
    K_STR       /* MOVS, STOS, LODS, CMPS, SCAS; REP MOVS, REP STOS */
};

#define R_EAX 0
#define R_ECX 1
#define R_EDX 2
#define R_ESP 4
#define R_EBP 5
#define R_ESI 6
#define R_EDI 7

#define H_R8  8
#define H_R10 10

typedef struct XDInsn {
    unsigned int pc;
    unsigned int target;       /* K_JCC, K_JMP, K_CALL */
    int disp;
    int imm_len;
    unsigned char imm[4];
    unsigned char len;
    unsigned char p66, lock, seg_fs, map, op;
    unsigned char has_modrm, mod, reg, rm, scale;
    signed char base, index;   /* guest registers, -1 none */
    unsigned char regk, rmk;
    unsigned char kind, fl;
    unsigned char use, dirty;  /* guest register masks */
    unsigned char mem_read, mem_write;
    unsigned char opreg;       /* K_OPREG and the like: the register */
    unsigned char opbyte;      /* ... it is a byte register */
    unsigned char pf3;         /* an F3 prefix that is part of the opcode */
    unsigned char pf2;         /* F2: REPNE of CMPS and SCAS */
    unsigned char fp;          /* XD_FP_*: the state it runs on */
    unsigned char seg;         /* its memory operand's segment register */
    unsigned char fip, fdp;    /* x87: sets the last instruction's address,
                                  the last operand's */
} XDInsn;

/* Segment registers by their number in the CPU state */
#define SEG_ES 0
#define SEG_CS 1
#define SEG_SS 2
#define SEG_DS 3
#define SEG_FS 4
#define SEG_NONE 0xFF

/* Whether in is known never to fault: it has no memory operand, no use
 * of the stack and is no division */
static int xd_no_fault(const XDInsn *in)
{
    if (in->mem_read || in->mem_write) {
        return 0;
    }
    switch (in->kind) {
    case K_NONE:
    case K_INCDEC:
    case K_LEA:
    case K_OPREG:
    case K_XCHG_A:
    case K_DF:
        return 1;
    case K_PASS:
        return in->has_modrm && in->mod == 3 &&
               !(in->map == 0 && (in->op == 0xF6 || in->op == 0xF7));
    default:
        return 0;
    }
}

/* ------------------------------------------------------------ decoding */

typedef struct XDDec {
    const unsigned char *p;
    unsigned int avail, pos;
    int bad;
    int *more;
} XDDec;

static unsigned int xd_get8(XDDec *d)
{
    if (d->pos >= d->avail || d->pos >= 15) {
        d->bad = 1;
        if (d->more && d->pos < 15) {
            *d->more = 1;
        }
        return 0;
    }
    return d->p[d->pos++];
}

static unsigned int xd_get32(XDDec *d)
{
    unsigned int v = xd_get8(d);

    v |= xd_get8(d) << 8;
    v |= xd_get8(d) << 16;
    v |= xd_get8(d) << 24;
    return v;
}

static void xd_get_imm(XDDec *d, XDInsn *in, int n)
{
    int i;

    in->imm_len = n;
    for (i = 0; i < n; i++) {
        in->imm[i] = (unsigned char)xd_get8(d);
    }
}

static void xd_get_modrm(XDDec *d, XDInsn *in)
{
    unsigned int m = xd_get8(d);

    in->has_modrm = 1;
    in->mod = (unsigned char)(m >> 6);
    in->reg = (unsigned char)((m >> 3) & 7);
    in->rm = (unsigned char)(m & 7);
    in->base = -1;
    in->index = -1;
    in->scale = 0;
    in->disp = 0;
    if (in->mod == 3) {
        return;
    }
    if (in->rm == 4) {
        unsigned int s = xd_get8(d);

        in->scale = (unsigned char)(s >> 6);
        if (((s >> 3) & 7) != 4) {
            in->index = (signed char)((s >> 3) & 7);
        }
        in->base = (signed char)(s & 7);
        if (in->base == 5 && in->mod == 0) {
            in->base = -1;
            in->disp = (int)xd_get32(d);
        }
    } else if (in->rm == 5 && in->mod == 0) {
        in->disp = (int)xd_get32(d);
    } else {
        in->base = (signed char)in->rm;
    }
    if (in->mod == 1) {
        in->disp = (int)(signed char)xd_get8(d);
    } else if (in->mod == 2) {
        in->disp = (int)xd_get32(d);
    }
}

static unsigned int xd_bit(int rk, unsigned int r)
{
    if (rk == RK_BYTE && r >= 4) {
        r -= 4;
    }
    return 1u << r;
}

/* The ALU operations by their number: ADD OR ADC SBB AND SUB XOR CMP */
static unsigned char xd_alu_flags(unsigned int sub)
{
    return (unsigned char)(F_W | F_A | (sub == 2 || sub == 3 ? F_R : 0));
}

/* An operand of ModRM: reg a register of kind regk (RK_NONE: an
 * extension), r/m of kind rmk, read and written as told. */
static void xd_modrm(XDDec *d, XDInsn *in, int regk, int rmk, int rd, int wr)
{
    xd_get_modrm(d, in);
    in->regk = (unsigned char)regk;
    in->rmk = (unsigned char)rmk;
    if (in->mod != 3) {
        in->mem_read = (unsigned char)rd;
        in->mem_write = (unsigned char)wr;
    }
}

/* An operand of ModRM between x87, MMX or SSE registers (in a reg field:
 * regk; in r/m: rmk) and memory. fp: the state the instruction runs on. */
static void xd_vec(XDDec *d, XDInsn *in, int fp, int regk, int rmk, int rd,
                   int wr)
{
    xd_modrm(d, in, regk, rmk, rd, wr);
    in->fp = (unsigned char)fp;
}

/* D8-DF. The transcendental instructions are left to the caller's other
 * translator (a processor's results are its own, and differ between
 * makes), and so is whatever loads or stores the whole state. */
static int xd_classify_x87(XDDec *d, XDInsn *in, const XDConfig *cfg)
{
    static const signed char call[16] = {
        0, 1, 2, 3, -1, -1, -1, -1,     /* D9 F0-F7 */
        -1, 4, -1, 5, -1, -1, 6, 7      /* D9 F8-FF */
    };
    unsigned int g = in->op & 7, r, rm;

    xd_vec(d, in, XD_FP_X87, RK_NONE, RK_VEC, 0, 0);
    r = in->reg;
    rm = in->rm;
    if (in->p66) {
        return 0;
    }
    in->fip = 1;
    if (in->mod != 3) {
        int rd = 0, wr = 0;

        in->fdp = 1;
        switch (g) {
        case 0:
        case 2:
        case 4:
        case 6:
            /* arithmetic with m32, m32int, m64, m16int */
            rd = 1;
            break;
        case 1:
            if (r == 0) {
                rd = 1;
            } else if (r == 2 || r == 3) {
                wr = 1;
            } else if (r == 5) {
                in->kind = K_FLDCW;
                in->fip = in->fdp = 0;
                rd = 1;
            } else if (r == 7) {
                in->kind = K_FNSTCW;
                in->fip = in->fdp = 0;
                wr = 1;
            } else {
                return 0;
            }
            break;
        case 3:
            if (r == 0 || r == 5) {
                rd = 1;
            } else if (r == 2 || r == 3 || r == 7) {
                wr = 1;
            } else {
                return 0;
            }
            break;
        case 5:
            if (r == 0) {
                rd = 1;
            } else if (r == 2 || r == 3) {
                wr = 1;
            } else if (r == 7) {
                in->fip = in->fdp = 0;
                wr = 1;
            } else {
                return 0;
            }
            break;
        default:
            if (r == 0 || r == 5) {
                rd = 1;
            } else if (r == 2 || r == 3 || r == 7) {
                wr = 1;
            } else {
                return 0;
            }
            break;
        }
        in->mem_read = (unsigned char)rd;
        in->mem_write = (unsigned char)wr;
        return 1;
    }
    switch (g) {
    case 0:
        return 1;
    case 1:
        switch (r) {
        case 0:
        case 1:
            return 1;
        case 4:
            /* FCHS, FABS, FTST, FXAM */
            return rm == 0 || rm == 1 || rm == 4 || rm == 5;
        case 5:
            /* FLD1 and the other constants */
            return rm != 7;
        case 6:
        case 7: {
            int k = call[((r - 6) << 3) | rm];

            if (k >= 0) {
                /* the caller's to compute, from inside the block */
                in->kind = K_FPCALL;
                in->opreg = (unsigned char)k;
                return cfg && (cfg->fp_helper[k].lo || cfg->fp_helper[k].hi);
            }
            /* FPREM1, FDECSTP, FINCSTP; FPREM, FSQRT, FRNDINT, FSCALE */
            return r == 6 ? rm >= 5 : rm != 6 && rm != 7;
        }
        default:
            return 0;
        }
    case 2:
        if (r < 4) {
            in->fl = F_R;
            return 1;
        }
        return r == 5 && rm == 1;
    case 3:
        if (r < 4) {
            in->fl = F_R;
            return 1;
        }
        if (r == 4) {
            /* FNCLEX */
            in->fip = 0;
            return rm == 2;
        }
        if (r == 5 || r == 6) {
            in->fl = F_W | F_A;
            return 1;
        }
        return 0;
    case 4:
        return r != 2 && r != 3;
    case 5:
        return r == 0 || (r >= 2 && r <= 5);
    case 6:
        if (r == 2) {
            return 0;
        }
        return r != 3 || rm == 1;
    default:
        if (r == 4) {
            /* FNSTSW AX */
            in->use |= 1u << R_EAX;
            return rm == 0;
        }
        if (r == 5 || r == 6) {
            in->fl = F_W | F_A;
            return 1;
        }
        return 0;
    }
}

/* 0F xx of MMX and SSE as a Pentium III has them: no 66 or F2 forms, and
 * of the F3 ones the scalar single-precision ones. The reciprocals are
 * left out as the transcendentals are (approximations, each make's own);
 * MASKMOVQ and LDMXCSR, FXSAVE and FXRSTOR are the other translator's. */
static int xd_classify_vec(XDDec *d, XDInsn *in)
{
    unsigned int op = in->op;
    const int x = XD_FP_SSE, m = XD_FP_X87;

    if (in->p66) {
        return 0;
    }
    if (in->pf3) {
        switch (op) {
        case 0x10:
            xd_vec(d, in, x, RK_VEC, RK_VEC, 1, 0);
            return 1;
        case 0x11:
            xd_vec(d, in, x, RK_VEC, RK_VEC, 0, 1);
            return 1;
        case 0x2A:
            xd_vec(d, in, x, RK_VEC, RK_GPR, 1, 0);
            return 1;
        case 0x2C:
        case 0x2D:
            xd_vec(d, in, x, RK_GPR, RK_VEC, 1, 0);
            return 1;
        case 0x51:
        case 0x58:
        case 0x59:
        case 0x5C:
        case 0x5D:
        case 0x5E:
        case 0x5F:
            xd_vec(d, in, x, RK_VEC, RK_VEC, 1, 0);
            return 1;
        case 0xC2:
            xd_vec(d, in, x, RK_VEC, RK_VEC, 1, 0);
            xd_get_imm(d, in, 1);
            return 1;
        default:
            return 0;
        }
    }
    switch (op) {
    case 0x10:
    case 0x12:
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x28:
    case 0x51:
    case 0x54:
    case 0x55:
    case 0x56:
    case 0x57:
    case 0x58:
    case 0x59:
    case 0x5C:
    case 0x5D:
    case 0x5E:
    case 0x5F:
        xd_vec(d, in, x, RK_VEC, RK_VEC, 1, 0);
        return 1;
    case 0x11:
    case 0x29:
        xd_vec(d, in, x, RK_VEC, RK_VEC, 0, 1);
        return 1;
    case 0x13:
    case 0x17:
    case 0x2B:
        /* MOVLPS, MOVHPS, MOVNTPS to memory */
        xd_vec(d, in, x, RK_VEC, RK_VEC, 0, 1);
        return in->mod != 3;
    case 0x2A:
    case 0x2C:
    case 0x2D:
        /* between an XMM register and an MMX one */
        xd_vec(d, in, x | m, RK_VEC, RK_VEC, 1, 0);
        return 1;
    case 0x2E:
    case 0x2F:
        in->fl = F_W | F_A;
        xd_vec(d, in, x, RK_VEC, RK_VEC, 1, 0);
        return 1;
    case 0x50:
        xd_vec(d, in, x, RK_GPR, RK_VEC, 0, 0);
        return in->mod == 3;
    case 0xC2:
    case 0xC6:
        xd_vec(d, in, x, RK_VEC, RK_VEC, 1, 0);
        xd_get_imm(d, in, 1);
        return 1;
    case 0xAE:
        xd_get_modrm(d, in);
        in->regk = RK_NONE;
        in->rmk = RK_VEC;
        if (in->mod == 3) {
            /* SFENCE */
            return in->reg == 7;
        }
        if (in->reg == 3) {
            /* STMXCSR */
            in->fp = (unsigned char)x;
            in->mem_write = 1;
            return 1;
        }
        return 0;
    case 0x6E:
        xd_vec(d, in, m, RK_VEC, RK_GPR, 1, 0);
        return 1;
    case 0x7E:
        xd_vec(d, in, m, RK_VEC, RK_GPR, 0, 1);
        return 1;
    case 0x7F:
        xd_vec(d, in, m, RK_VEC, RK_VEC, 0, 1);
        return 1;
    case 0xE7:
        xd_vec(d, in, m, RK_VEC, RK_VEC, 0, 1);
        return in->mod != 3;
    case 0x70:
        xd_vec(d, in, m, RK_VEC, RK_VEC, 1, 0);
        xd_get_imm(d, in, 1);
        return 1;
    case 0x71:
    case 0x72:
    case 0x73:
        /* shifts by a constant */
        xd_vec(d, in, m, RK_NONE, RK_VEC, 0, 0);
        xd_get_imm(d, in, 1);
        if (in->mod != 3) {
            return 0;
        }
        return in->reg == 2 || in->reg == 6 || (in->reg == 4 && op != 0x73);
    case 0x77:
        /* EMMS: the tags empty and the top of the x87 stack zero, which
         * is what the other translator makes of it too */
        in->fp = (unsigned char)m;
        return 1;
    case 0xC4:
        xd_vec(d, in, m, RK_VEC, RK_GPR, 1, 0);
        xd_get_imm(d, in, 1);
        return 1;
    case 0xC5:
        xd_vec(d, in, m, RK_GPR, RK_VEC, 0, 0);
        xd_get_imm(d, in, 1);
        return in->mod == 3;
    case 0xD7:
        xd_vec(d, in, m, RK_GPR, RK_VEC, 0, 0);
        return in->mod == 3;
    default:
        break;
    }
    if ((op >= 0x60 && op <= 0x6B) || op == 0x6F ||
        (op >= 0x74 && op <= 0x76) ||
        (op >= 0xD1 && op <= 0xD3) || op == 0xD5 ||
        (op >= 0xD8 && op <= 0xDF) ||
        (op >= 0xE0 && op <= 0xE5) ||
        (op >= 0xE8 && op <= 0xEF) ||
        (op >= 0xF1 && op <= 0xF3) || op == 0xF5 || op == 0xF6 ||
        (op >= 0xF8 && op <= 0xFA) ||
        (op >= 0xFC && op <= 0xFE)) {
        xd_vec(d, in, m, RK_VEC, RK_VEC, 1, 0);
        return 1;
    }
    return 0;
}

static int xd_classify1(XDDec *d, XDInsn *in, const XDConfig *cfg)
{
    unsigned int op = in->op;
    int iz = in->p66 ? 2 : 4;
    int byte;

    if (op < 0x40 && (op & 7) < 6) {
        unsigned int sub = op >> 3;

        in->fl = xd_alu_flags(sub);
        switch (op & 7) {
        case 0:
            xd_modrm(d, in, RK_BYTE, RK_BYTE, 1, sub != 7);
            break;
        case 1:
            xd_modrm(d, in, RK_GPR, RK_GPR, 1, sub != 7);
            break;
        case 2:
            xd_modrm(d, in, RK_BYTE, RK_BYTE, 1, 0);
            break;
        case 3:
            xd_modrm(d, in, RK_GPR, RK_GPR, 1, 0);
            break;
        case 4:
            xd_get_imm(d, in, 1);
            in->use |= 1u << R_EAX;
            break;
        default:
            xd_get_imm(d, in, iz);
            in->use |= 1u << R_EAX;
            break;
        }
        return 1;
    }
    if (op >= 0x40 && op <= 0x4F) {
        in->kind = K_INCDEC;
        in->opreg = (unsigned char)(op & 7);
        in->fl = F_R | F_W;
        return 1;
    }
    if (op >= 0x50 && op <= 0x5F) {
        in->kind = (unsigned char)(op < 0x58 ? K_PUSH_R : K_POP_R);
        in->opreg = (unsigned char)(op & 7);
        return !in->p66;
    }
    if (op >= 0x70 && op <= 0x7F) {
        in->kind = K_JCC;
        in->fl = F_R;
        in->opreg = (unsigned char)(op & 15);
        in->target = (unsigned int)(int)(signed char)xd_get8(d);
        return 1;
    }
    if (op >= 0x91 && op <= 0x97) {
        in->kind = K_XCHG_A;
        in->opreg = (unsigned char)(op & 7);
        in->use |= 1u << R_EAX;
        return 1;
    }
    if (op >= 0xD8 && op <= 0xDF) {
        return xd_classify_x87(d, in, cfg);
    }
    if (op >= 0xB0 && op <= 0xBF) {
        in->kind = K_OPREG;
        in->opreg = (unsigned char)(op & 7);
        in->opbyte = (unsigned char)(op < 0xB8);
        xd_get_imm(d, in, op < 0xB8 ? 1 : iz);
        return 1;
    }
    byte = !(op & 1);
    switch (op) {
    case 0x68:
        in->kind = K_PUSH_I;
        xd_get_imm(d, in, 4);
        return !in->p66;
    case 0x6A:
        in->kind = K_PUSH_I;
        xd_get_imm(d, in, 1);
        return !in->p66;
    case 0x69:
        in->fl = F_W | F_A;
        xd_modrm(d, in, RK_GPR, RK_GPR, 1, 0);
        xd_get_imm(d, in, iz);
        return 1;
    case 0x6B:
        in->fl = F_W | F_A;
        xd_modrm(d, in, RK_GPR, RK_GPR, 1, 0);
        xd_get_imm(d, in, 1);
        return 1;
    case 0x80:
    case 0x81:
    case 0x83:
        xd_get_modrm(d, in);
        in->regk = RK_NONE;
        in->rmk = (unsigned char)(op == 0x80 ? RK_BYTE : RK_GPR);
        in->fl = xd_alu_flags(in->reg);
        if (in->mod != 3) {
            in->mem_read = 1;
            in->mem_write = (unsigned char)(in->reg != 7);
        }
        xd_get_imm(d, in, op == 0x81 ? iz : 1);
        return 1;
    case 0x84:
    case 0x85:
        in->fl = F_W | F_A;
        xd_modrm(d, in, byte ? RK_BYTE : RK_GPR, byte ? RK_BYTE : RK_GPR,
                 1, 0);
        return 1;
    case 0x86:
    case 0x87:
        xd_modrm(d, in, byte ? RK_BYTE : RK_GPR, byte ? RK_BYTE : RK_GPR,
                 1, 1);
        return 1;
    case 0x88:
    case 0x89:
        xd_modrm(d, in, byte ? RK_BYTE : RK_GPR, byte ? RK_BYTE : RK_GPR,
                 0, 1);
        return 1;
    case 0x8A:
    case 0x8B:
        xd_modrm(d, in, byte ? RK_BYTE : RK_GPR, byte ? RK_BYTE : RK_GPR,
                 1, 0);
        return 1;
    case 0x8D:
        in->kind = K_LEA;
        xd_modrm(d, in, RK_GPR, RK_GPR, 0, 0);
        return in->mod != 3;
    case 0x8F:
        xd_get_modrm(d, in);
        in->kind = K_POP_R;
        in->opreg = in->rm;
        in->has_modrm = 0;
        return in->mod == 3 && in->reg == 0 && !in->p66;
    case 0x90:
        in->kind = K_NONE;
        return 1;
    case 0x98:
        in->use |= 1u << R_EAX;
        return 1;
    case 0x9B:
        /* FWAIT */
        in->kind = K_FWAIT;
        in->fp = XD_FP_X87;
        return !in->p66;
    case 0x99:
        in->use |= (1u << R_EAX) | (1u << R_EDX);
        return 1;
    case 0x9E:
        in->fl = F_R | F_W;
        in->use |= 1u << R_EAX;
        return 1;
    case 0x9F:
        in->fl = F_R;
        in->use |= 1u << R_EAX;
        return 1;
    case 0xA0:
    case 0xA1:
    case 0xA2:
    case 0xA3:
        /* MOV between the accumulator and an absolute address: the same
         * as its ModRM form */
        in->has_modrm = 1;
        in->mod = 0;
        in->reg = R_EAX;
        in->rm = 5;
        in->base = -1;
        in->index = -1;
        in->disp = (int)xd_get32(d);
        in->regk = in->rmk = (unsigned char)(byte ? RK_BYTE : RK_GPR);
        if (op < 0xA2) {
            in->mem_read = 1;
            in->op = (unsigned char)(byte ? 0x8A : 0x8B);
        } else {
            in->mem_write = 1;
            in->op = (unsigned char)(byte ? 0x88 : 0x89);
        }
        return 1;
    case 0xA4:
    case 0xA5:
        in->kind = K_STR;
        in->use |= (1u << R_ESI) | (1u << R_EDI);
        in->mem_read = in->mem_write = 1;
        return !in->seg_fs;
    case 0xA6:
    case 0xA7:
        in->kind = K_STR;
        in->fl = F_W | F_A;
        in->use |= (1u << R_ESI) | (1u << R_EDI);
        in->mem_read = 1;
        return !in->seg_fs;
    case 0xAA:
    case 0xAB:
        in->kind = K_STR;
        in->use |= (1u << R_EAX) | (1u << R_EDI);
        in->mem_write = 1;
        return 1;
    case 0xAC:
    case 0xAD:
        in->kind = K_STR;
        in->use |= (1u << R_EAX) | (1u << R_ESI);
        in->mem_read = 1;
        return !in->seg_fs;
    case 0xAE:
    case 0xAF:
        in->kind = K_STR;
        in->fl = F_W | F_A;
        in->use |= (1u << R_EAX) | (1u << R_EDI);
        in->mem_read = 1;
        return 1;
    case 0xA8:
        in->fl = F_W | F_A;
        in->use |= 1u << R_EAX;
        xd_get_imm(d, in, 1);
        return 1;
    case 0xA9:
        in->fl = F_W | F_A;
        in->use |= 1u << R_EAX;
        xd_get_imm(d, in, iz);
        return 1;
    case 0xC0:
    case 0xC1:
    case 0xD0:
    case 0xD1:
    case 0xD2:
    case 0xD3:
        /* the shifts leave the flags alone for a count of zero */
        in->fl = F_R | F_W;
        xd_modrm(d, in, RK_NONE, byte ? RK_BYTE : RK_GPR, 1, 1);
        if (op < 0xD0) {
            xd_get_imm(d, in, 1);
        } else if (op >= 0xD2) {
            in->use |= 1u << R_ECX;
        }
        return 1;
    case 0xC2:
        in->kind = K_RET;
        xd_get_imm(d, in, 2);
        return !in->p66;
    case 0xC3:
        in->kind = K_RET;
        return !in->p66;
    case 0xC6:
    case 0xC7:
        xd_modrm(d, in, RK_NONE, byte ? RK_BYTE : RK_GPR, 0, 1);
        xd_get_imm(d, in, byte ? 1 : iz);
        return in->reg == 0;
    case 0xC9:
        in->kind = K_LEAVE;
        return !in->p66;
    case 0xE8:
        in->kind = K_CALL;
        in->target = xd_get32(d);
        return !in->p66;
    case 0xE9:
        in->kind = K_JMP;
        in->target = xd_get32(d);
        return !in->p66;
    case 0xEB:
        in->kind = K_JMP;
        in->target = (unsigned int)(int)(signed char)xd_get8(d);
        return 1;
    case 0xF5:
    case 0xF8:
    case 0xF9:
        in->fl = F_R | F_W;
        return 1;
    case 0xFC:
    case 0xFD:
        in->kind = K_DF;
        return 1;
    case 0xF6:
    case 0xF7:
        xd_get_modrm(d, in);
        in->regk = RK_NONE;
        in->rmk = (unsigned char)(byte ? RK_BYTE : RK_GPR);
        if (in->mod != 3) {
            in->mem_read = 1;
        }
        switch (in->reg) {
        case 0:
        case 1:
            in->fl = F_W | F_A;
            xd_get_imm(d, in, byte ? 1 : iz);
            return 1;
        case 2:
            in->mem_write = in->mem_read;
            return 1;
        case 3:
            in->fl = F_W | F_A;
            in->mem_write = in->mem_read;
            return 1;
        case 4:
        case 5:
            in->fl = F_W | F_A;
            in->use |= (1u << R_EAX) | (1u << R_EDX);
            return 1;
        default:
            /* DIV, IDIV: a divide error is the host's, and the caller's
             * fault handler's to give the guest; the flags they leave
             * are undefined (the host's) */
            in->fl = F_W;
            in->use |= (1u << R_EAX) | (1u << R_EDX);
            return 1;
        }
    case 0xFE:
        in->fl = F_R | F_W;
        xd_modrm(d, in, RK_NONE, RK_BYTE, 1, 1);
        return in->reg < 2;
    case 0xFF:
        xd_modrm(d, in, RK_NONE, RK_GPR, 1, 0);
        switch (in->reg) {
        case 0:
        case 1:
            in->fl = F_R | F_W;
            in->mem_write = in->mem_read;
            return 1;
        case 2:
            in->kind = K_CALL_E;
            return !in->p66;
        case 4:
            in->kind = K_JMP_E;
            return !in->p66;
        case 6:
            in->kind = K_PUSH_E;
            return !in->p66;
        default:
            return 0;
        }
    default:
        return 0;
    }
}

static int xd_classify2(XDDec *d, XDInsn *in)
{
    unsigned int op = in->op;
    int byte = !(op & 1);

    if (op >= 0x40 && op <= 0x4F) {
        in->fl = F_R;
        xd_modrm(d, in, RK_GPR, RK_GPR, 1, 0);
        return 1;
    }
    if (op >= 0x80 && op <= 0x8F) {
        in->kind = K_JCC;
        in->fl = F_R;
        in->opreg = (unsigned char)(op & 15);
        in->target = xd_get32(d);
        return !in->p66;
    }
    if (op >= 0x90 && op <= 0x9F) {
        in->fl = F_R;
        xd_modrm(d, in, RK_NONE, RK_BYTE, 0, 1);
        return 1;
    }
    if (op >= 0xC8 && op <= 0xCF) {
        in->kind = K_OPREG;
        in->opreg = (unsigned char)(op & 7);
        return !in->p66;
    }
    switch (op) {
    case 0x18:
    case 0x1F:
        /* prefetches and the long NOP */
        xd_get_modrm(d, in);
        in->kind = K_NONE;
        in->has_modrm = 0;
        return 1;
    case 0xA3:
        in->fl = F_R | F_W;
        xd_modrm(d, in, RK_GPR, RK_GPR, 1, 0);
        return 1;
    case 0xAB:
    case 0xB3:
    case 0xBB:
        in->fl = F_R | F_W;
        xd_modrm(d, in, RK_GPR, RK_GPR, 1, 1);
        return 1;
    case 0xA4:
    case 0xAC:
        in->fl = F_R | F_W;
        xd_modrm(d, in, RK_GPR, RK_GPR, 1, 1);
        xd_get_imm(d, in, 1);
        return 1;
    case 0xA5:
    case 0xAD:
        in->fl = F_R | F_W;
        in->use |= 1u << R_ECX;
        xd_modrm(d, in, RK_GPR, RK_GPR, 1, 1);
        return 1;
    case 0xAF:
        in->fl = F_W | F_A;
        xd_modrm(d, in, RK_GPR, RK_GPR, 1, 0);
        return 1;
    case 0xB0:
    case 0xB1:
    case 0xC0:
    case 0xC1:
        in->fl = F_W | F_A;
        if (op < 0xC0) {
            in->use |= 1u << R_EAX;
        }
        xd_modrm(d, in, byte ? RK_BYTE : RK_GPR, byte ? RK_BYTE : RK_GPR,
                 1, 1);
        return 1;
    case 0xB6:
    case 0xBE:
        xd_modrm(d, in, RK_GPR, RK_BYTE, 1, 0);
        return 1;
    case 0xB7:
    case 0xBF:
        xd_modrm(d, in, RK_GPR, RK_GPR, 1, 0);
        return 1;
    case 0xBA:
        in->fl = F_R | F_W;
        xd_modrm(d, in, RK_NONE, RK_GPR, 1, 1);
        xd_get_imm(d, in, 1);
        if (in->reg == 4) {
            in->mem_write = 0;
        }
        return in->reg >= 4;
    case 0xBC:
    case 0xBD:
        in->fl = F_R | F_W;
        xd_modrm(d, in, RK_GPR, RK_GPR, 1, 0);
        return 1;
    default:
        return xd_classify_vec(d, in);
    }
}

/* Decodes the instruction at code. Returns 0 if the translator does not
 * take it; of x87, MMX and SSE it takes what caps (XD_FP_*) allows. */
static int xd_decode_internal(const unsigned char *code, unsigned int avail,
                     unsigned int pc, int caps, const XDConfig *cfg,
                     XDInsn *in, int *more)
{
    XDDec d;
    unsigned int op;
    int ok, need_rex, pf3 = 0, pf2 = 0;
    unsigned int i, adr = 0;

    d.p = code;
    d.avail = avail;
    d.pos = 0;
    d.bad = 0;
    d.more = more;
    for (i = 0; i < sizeof(*in); i++) {
        ((unsigned char *)in)[i] = 0;
    }
    in->pc = pc;
    in->base = -1;
    in->index = -1;
    in->kind = K_PASS;
    in->seg = SEG_NONE;

    for (;;) {
        op = xd_get8(&d);
        if (d.bad) {
            return 0;
        }
        if (op == 0x66) {
            in->p66 = 1;
        } else if (op == 0xF0) {
            in->lock = 1;
        } else if (op == 0x64) {
            in->seg_fs = 1;
            in->seg = SEG_FS;
        } else if (op == 0x26 || op == 0x2E || op == 0x36 || op == 0x3E) {
            /* ES, CS, SS, DS: their bases are zero here */
            in->seg = (unsigned char)(op == 0x26 ? SEG_ES :
                                      op == 0x2E ? SEG_CS :
                                      op == 0x36 ? SEG_SS : SEG_DS);
        } else if (op == 0xF3) {
            pf3 = 1;
        } else if (op == 0xF2) {
            pf2 = 1;
        } else {
            break;
        }
    }
    if (pf2) {
        /* REPNE CMPS and REPNE SCAS only */
        if (pf3 || (op != 0xA6 && op != 0xA7 && op != 0xAE && op != 0xAF)) {
            return 0;
        }
        in->pf2 = 1;
    }
    if (pf3) {
        /* PAUSE, the scalar SSE instructions and REP of the string
         * instructions */
        if (op != 0x90 && op != 0x0F && (op < 0xA4 || op > 0xAF)) {
            return 0;
        }
        if (op != 0x0F) {
            in->pf3 = 1;
        }
    }
    if (op == 0x0F) {
        in->map = 1;
        in->op = (unsigned char)xd_get8(&d);
        in->pf3 = (unsigned char)pf3;
        ok = xd_classify2(&d, in);
        if (pf3 && !in->fp) {
            ok = 0;
        }
    } else {
        in->op = (unsigned char)op;
        ok = xd_classify1(&d, in, cfg);
    }
    if (!ok || d.bad) {
        return 0;
    }
    in->len = (unsigned char)d.pos;
    if (in->fp & ~caps) {
        return 0;
    }
    if (in->fp && in->lock) {
        return 0;
    }
    if (in->map && in->op == 0xAE && !(caps & XD_FP_SSE)) {
        return 0; /* SFENCE */
    }

    if (in->has_modrm) {
        if (in->regk != RK_NONE && in->regk != RK_VEC) {
            in->use |= (unsigned char)xd_bit(in->regk, in->reg);
        }
        if (in->mod == 3) {
            if (in->rmk != RK_VEC) {
                in->use |= (unsigned char)xd_bit(in->rmk, in->rm);
            }
        } else {
            if (in->seg == SEG_NONE) {
                in->seg = (unsigned char)(in->base == R_ESP ||
                                          in->base == R_EBP ? SEG_SS
                                                            : SEG_DS);
            }
            if (in->base >= 0) {
                adr |= 1u << in->base;
            }
            if (in->index >= 0) {
                adr |= 1u << in->index;
            }
        }
    }
    if (in->lock && (!in->has_modrm || in->mod == 3 || !in->mem_write)) {
        return 0;
    }
    if (in->kind == K_STR && (in->pf3 || in->pf2)) {
        in->use |= 1u << R_ECX;
    } else if (in->pf3 && !in->map && in->op != 0x90) {
        return 0;
    }
    if (in->seg_fs && (!in->has_modrm || in->mod == 3)) {
        in->seg_fs = 0;
    }
    switch (in->kind) {
    case K_INCDEC:
    case K_OPREG:
    case K_XCHG_A:
        in->use |= (unsigned char)xd_bit(in->opbyte ? RK_BYTE : RK_GPR,
                                         in->opreg);
        break;
    case K_POP_R:
        in->use |= (unsigned char)((1u << in->opreg) | (1u << R_ESP));
        in->mem_read = 1;
        break;
    case K_PUSH_R:
        in->use |= (unsigned char)((1u << in->opreg) | (1u << R_ESP));
        in->mem_write = 1;
        break;
    case K_PUSH_I:
    case K_PUSH_E:
    case K_CALL:
    case K_CALL_E:
        in->use |= 1u << R_ESP;
        in->mem_write = 1;
        break;
    case K_RET:
        in->use |= 1u << R_ESP;
        in->mem_read = 1;
        break;
    case K_LEAVE:
        in->use |= (1u << R_ESP) | (1u << R_EBP);
        in->mem_read = 1;
        break;
    default:
        break;
    }
    /* Every register an instruction names as an operand is stored back
     * (one it only read is stored unchanged); the registers of an address
     * are only read. */
    in->dirty = in->use;
    in->use |= (unsigned char)adr;

    /* AH, CH, DH and BH cannot be named beside a REX prefix */
    if (in->has_modrm) {
        need_rex = in->mod != 3 ||
                   (in->regk == RK_GPR && in->reg == R_ESP) ||
                   (in->rmk == RK_GPR && in->rm == R_ESP);
        if (need_rex &&
            ((in->regk == RK_BYTE && in->reg >= 4) ||
             (in->mod == 3 && in->rmk == RK_BYTE && in->rm >= 4))) {
            return 0;
        }
    }
    if (in->kind == K_JCC || in->kind == K_JMP || in->kind == K_CALL) {
        in->target += pc + in->len;
    }
    return 1;
}

static int xd_decode(const unsigned char *code, unsigned int avail,
                     unsigned int pc, int caps, const XDConfig *cfg, XDInsn *in)
{
    return xd_decode_internal(code, avail, pc, caps, cfg, in, NULL);
}

int xd_first_insn_probe(const XDConfig *cfg, const unsigned char *code,
                        unsigned int avail, unsigned int pc, int caps,
                        unsigned int *length)
{
    XDInsn in;
    int more = 0;
    if (!cfg || !code || !length || !avail || avail > 15)
        return XD_DECODE_UNSUPPORTED;
    if (xd_decode_internal(code, avail, pc, caps, cfg, &in, &more)) {
        *length = in.len;
        return XD_DECODE_SUPPORTED;
    }
    /* Missing bytes may have been noticed before a known rejection. Do not
     * speculate on a disabled FP domain or an already invalid MOV extension. */
    if ((in.fp & ~caps) || (in.fp && in.lock) ||
        (!in.map && (in.op == 0xC6 || in.op == 0xC7) && in.reg != 0)) {
        return XD_DECODE_UNSUPPORTED;
    }
    return more && avail < 15 ? XD_DECODE_MORE : XD_DECODE_UNSUPPORTED;
}


int xd_insn_len(const unsigned char *code, unsigned int avail)
{
    XDInsn in;

    return xd_decode(code, avail, 0, XD_FP_X87 | XD_FP_SSE, NULL, &in)
           ? in.len : 0;
}

/* ------------------------------------------------------------ emitting */

typedef struct XDEmit {
    unsigned char *p;
    unsigned int n;
    const XDConfig *cfg;
    XDBlock *b;
    /* rel32s to the computed jumps' count, and what follows each */
    unsigned int count_at[8];
    unsigned char count_after[8];
    int ncount;
} XDEmit;

static void e8(XDEmit *e, unsigned int v)
{
    e->p[e->n++] = (unsigned char)v;
}

static void e16(XDEmit *e, unsigned int v)
{
    e8(e, v);
    e8(e, v >> 8);
}

static void e32(XDEmit *e, unsigned int v)
{
    e16(e, v);
    e16(e, v >> 16);
}

static void eaddr(XDEmit *e, XDAddr a)
{
    e32(e, a.lo);
    e32(e, a.hi);
}

static int xd_fits8(int v)
{
    return v >= -128 && v <= 127;
}

/* ModRM for [r14 + off] with reg field r (low three bits) */
static void e_env(XDEmit *e, unsigned int r, int off)
{
    if (xd_fits8(off)) {
        e8(e, 0x40 | ((r & 7) << 3) | 6);
        e8(e, (unsigned int)off);
    } else {
        e8(e, 0x80 | ((r & 7) << 3) | 6);
        e32(e, (unsigned int)off);
    }
}

/* mov r32, [r14 + off] */
static void e_env_load(XDEmit *e, unsigned int hreg, int off)
{
    e8(e, 0x41 | ((hreg >> 3) << 2));
    e8(e, 0x8B);
    e_env(e, hreg, off);
}

/* mov [r14 + off], r32 */
static void e_env_store(XDEmit *e, unsigned int hreg, int off)
{
    e8(e, 0x41 | ((hreg >> 3) << 2));
    e8(e, 0x89);
    e_env(e, hreg, off);
}

/* mov dword [r14 + off], imm32 */
static void e_env_store_imm(XDEmit *e, int off, unsigned int v)
{
    e8(e, 0x41);
    e8(e, 0xC7);
    e_env(e, 0, off);
    e32(e, v);
}

/* mov rax, imm64; call rax, with env as the argument */
static void e_call_env(XDEmit *e, XDAddr fn)
{
    /* mov rdi, r14 / mov rcx, r14 */
    e8(e, 0x4C);
    e8(e, 0x89);
    e8(e, e->cfg->win64 ? 0xF1 : 0xF7);
    e8(e, 0x48);
    e8(e, 0xB8);
    eaddr(e, fn);
    e8(e, 0xFF);
    e8(e, 0xD0);
}

/* The same with the block as the second argument */
static void e_call_env_tb(XDEmit *e, XDAddr fn)
{
    /* mov rsi, tb / mov rdx, tb */
    e8(e, 0x48);
    e8(e, e->cfg->win64 ? 0xBA : 0xBE);
    eaddr(e, e->b->tb);
    e_call_env(e, fn);
}

/* jmp to an address near the code */
static int e_jmp_abs(XDEmit *e, XDAddr to)
{
    unsigned int at_lo = e->b->out_addr.lo + e->n + 5;
    unsigned int at_hi = e->b->out_addr.hi +
                         (at_lo < e->b->out_addr.lo ? 1u : 0u);
    unsigned int d_lo = to.lo - at_lo;
    unsigned int d_hi = to.hi - at_hi - (to.lo < at_lo ? 1u : 0u);

    /* the difference must be a signed 32-bit value */
    if (!((d_hi == 0 && !(d_lo & 0x80000000u)) ||
          (d_hi == 0xFFFFFFFFu && (d_lo & 0x80000000u)))) {
        return 0;
    }
    e8(e, 0xE9);
    e32(e, d_lo);
    return 1;
}

/* lea dst, [the guest address of in's memory operand], 32 bits (16: p66);
 * for a bare displacement, mov dst, imm */
static void e_lea_ea(XDEmit *e, const XDInsn *in, unsigned int dst, int p66)
{
    int hb = in->base >= 0 ? xd_host_reg[in->base] : -1;
    int hi = in->index >= 0 ? xd_host_reg[in->index] : -1;
    unsigned int rex, mod;

    if (p66) {
        e8(e, 0x66);
    }
    if (hb < 0 && hi < 0) {
        if (dst >= 8) {
            e8(e, 0x41);
        }
        e8(e, 0xB8 | (dst & 7));
        if (p66) {
            e16(e, (unsigned int)in->disp);
        } else {
            e32(e, (unsigned int)in->disp);
        }
        return;
    }
    rex = 0x40 | ((dst >> 3) << 2) | (hi >= 8 ? 2u : 0u) | (hb >= 8 ? 1u : 0u);
    if (rex != 0x40) {
        e8(e, rex);
    }
    e8(e, 0x8D);
    if (hb < 0) {
        e8(e, ((dst & 7) << 3) | 4);
        e8(e, ((unsigned int)in->scale << 6) | (((unsigned int)hi & 7) << 3) |
              5);
        e32(e, (unsigned int)in->disp);
        return;
    }
    if (in->disp == 0 && (hb & 7) != 5) {
        mod = 0;
    } else if (xd_fits8(in->disp)) {
        mod = 1;
    } else {
        mod = 2;
    }
    if (hi >= 0 || (hb & 7) == 4) {
        e8(e, (mod << 6) | ((dst & 7) << 3) | 4);
        e8(e, ((unsigned int)in->scale << 6) |
              ((hi >= 0 ? (unsigned int)hi & 7 : 4u) << 3) |
              ((unsigned int)hb & 7));
    } else {
        e8(e, (mod << 6) | ((dst & 7) << 3) | ((unsigned int)hb & 7));
    }
    if (mod == 1) {
        e8(e, (unsigned int)in->disp);
    } else if (mod == 2) {
        e32(e, (unsigned int)in->disp);
    }
}

/* A guest memory operand as the host addresses it: [r13 + idx + disp], or
 * [r13 + disp] (idx < 0) */
typedef struct XDMem {
    int idx;  /* host register */
    int disp;
} XDMem;

/* Displacements below this are high addresses, not offsets back from a
 * register: the sum wraps at 4 GiB in the guest, which the host's does
 * only when made in 32 bits. (Either choice is right for every value: one
 * that wraps here lands in the guard beside the guest's memory and is run
 * by the other translator.) */
#define XD_DISP_BACK (-0x1000000)

static void e_mem_prep(XDEmit *e, const XDInsn *in, XDMem *m)
{
    if (!in->seg_fs && in->index < 0 && in->base >= 0 &&
        in->disp >= XD_DISP_BACK) {
        m->idx = xd_host_reg[in->base];
        m->disp = in->disp;
        return;
    }
    if (!in->seg_fs && in->index < 0 && in->base < 0 && in->disp >= 0) {
        m->idx = -1;
        m->disp = in->disp;
        return;
    }
    e_lea_ea(e, in, H_R8, 0);
    if (in->seg_fs) {
        /* mov r9d, [r14 + fs base]; lea r8d, [r8 + r9] */
        e_env_load(e, 9, e->cfg->off_fs_base);
        e8(e, 0x47);
        e8(e, 0x8D);
        e8(e, 0x04);
        e8(e, 0x08);
    }
    m->idx = H_R8;
    m->disp = 0;
}

/* ModRM, SIB and displacement of m with reg field r */
static void e_mem_modrm(XDEmit *e, unsigned int r, const XDMem *m)
{
    if (m->idx < 0) {
        e8(e, 0x80 | ((r & 7) << 3) | 5);
        e32(e, (unsigned int)m->disp);
        return;
    }
    if (xd_fits8(m->disp)) {
        e8(e, 0x40 | ((r & 7) << 3) | 4);
        e8(e, (((unsigned int)m->idx & 7) << 3) | 5);
        e8(e, (unsigned int)m->disp);
    } else {
        e8(e, 0x80 | ((r & 7) << 3) | 4);
        e8(e, (((unsigned int)m->idx & 7) << 3) | 5);
        e32(e, (unsigned int)m->disp);
    }
}

static unsigned int xd_mem_rex(unsigned int r, const XDMem *m)
{
    return 0x41 | ((r >> 3) << 2) | (m->idx >= 8 ? 2u : 0u);
}

/* The instruction in with opcode bytes opc and host register (or
 * extension) hreg in its reg field; the immediate follows. */
static void e_modrm_insn(XDEmit *e, const XDInsn *in,
                         const unsigned char *opc, int nopc,
                         unsigned int hreg, unsigned int pfx)
{
    XDMem m;
    unsigned int rex, hrm;
    int i;

    if (in->mod != 3) {
        e_mem_prep(e, in, &m);
        if (in->lock) {
            e8(e, 0xF0);
        }
        if (pfx) {
            e8(e, pfx);
        }
        e8(e, xd_mem_rex(hreg, &m));
        for (i = 0; i < nopc; i++) {
            e8(e, opc[i]);
        }
        e_mem_modrm(e, hreg, &m);
        return;
    }
    hrm = in->rmk == RK_GPR ? xd_host_reg[in->rm] : in->rm;
    if (pfx) {
        e8(e, pfx);
    }
    rex = 0x40 | ((hreg >> 3) << 2) | (hrm >> 3);
    if (rex != 0x40) {
        e8(e, rex);
    }
    for (i = 0; i < nopc; i++) {
        e8(e, opc[i]);
    }
    e8(e, 0xC0 | ((hreg & 7) << 3) | (hrm & 7));
}

static void e_imm(XDEmit *e, const XDInsn *in)
{
    int i;

    for (i = 0; i < in->imm_len; i++) {
        e8(e, in->imm[i]);
    }
}

/* lea r12d, [r12 + d] */
static void e_esp_add(XDEmit *e, int d)
{
    e8(e, 0x45);
    e8(e, 0x8D);
    if (xd_fits8(d)) {
        e8(e, 0x64);
        e8(e, 0x24);
        e8(e, (unsigned int)d);
    } else {
        e8(e, 0xA4);
        e8(e, 0x24);
        e32(e, (unsigned int)d);
    }
}

/* mov [r13 + r12 - 4], hreg */
static void e_push_reg(XDEmit *e, unsigned int hreg)
{
    e8(e, 0x43 | ((hreg >> 3) << 2));
    e8(e, 0x89);
    e8(e, 0x40 | ((hreg & 7) << 3) | 4);
    e8(e, 0x25);
    e8(e, 0xFC);
    e_esp_add(e, -4);
}

/* mov dword [r13 + r12 - 4], v */
static void e_push_imm(XDEmit *e, unsigned int v)
{
    e8(e, 0x43);
    e8(e, 0xC7);
    e8(e, 0x44);
    e8(e, 0x25);
    e8(e, 0xFC);
    e32(e, v);
    e_esp_add(e, -4);
}

/* mov hreg, [r13 + r12] */
static void e_load_top(XDEmit *e, unsigned int hreg)
{
    e8(e, 0x43 | ((hreg >> 3) << 2));
    e8(e, 0x8B);
    e8(e, 0x40 | ((hreg & 7) << 3) | 4);
    e8(e, 0x25);
    e8(e, 0x00);
}

/* call an address near the code */
static int e_call_abs(XDEmit *e, XDAddr to)
{
    if (!e_jmp_abs(e, to)) {
        return 0;
    }
    e->p[e->n - 5] = 0xE8;
    return 1;
}

static void e_bytes(XDEmit *e, const unsigned char *p, unsigned int n)
{
    unsigned int i;

    for (i = 0; i < n; i++) {
        e8(e, p[i]);
    }
}

/* The host flags aside while code that sets flags runs: RAX in R8, the
 * flags in AH and AL */
static void e_flags_save(XDEmit *e)
{
    static const unsigned char seq[] = {
        0x49, 0x89, 0xC0,             /* mov r8, rax */
        0x9F,                         /* lahf */
        0x0F, 0x90, 0xC0              /* seto al */
    };

    e_bytes(e, seq, sizeof(seq));
}

static void e_flags_restore(XDEmit *e)
{
    static const unsigned char seq[] = {
        0x04, 0x7F,                   /* add al, 0x7F: OF */
        0x9E,                         /* sahf */
        0x4C, 0x89, 0xC0              /* mov rax, r8 */
    };

    e_bytes(e, seq, sizeof(seq));
}

/* mov [r14 + low], r15w / movzx r15d, word [r14 + low] */
static void e_budget_publish(XDEmit *e)
{
    e8(e, 0x66);
    e8(e, 0x45);
    e8(e, 0x89);
    e_env(e, 15, e->cfg->off_budget_low);
}

static void e_budget_reload(XDEmit *e)
{
    e8(e, 0x45);
    e8(e, 0x0F);
    e8(e, 0xB7);
    e_env(e, 15, e->cfg->off_budget_low);
}

static void e_exit_value(XDEmit *e, unsigned int n)
{
    XDAddr v = e->b->tb;

    v.lo |= n;
    e8(e, 0x48);
    e8(e, 0xB8);
    eaddr(e, v);
}

/* The floating-point state's place and its neighbours, from R11 */
static void e_fp_area(XDEmit *e)
{
    e8(e, 0x49);
    e8(e, 0xBB);
    eaddr(e, e->cfg->fp_area);
}

/* An instruction with opcode bytes opc on [r11 + off], reg field r */
static void e_r11(XDEmit *e, const unsigned char *opc, int nopc,
                  unsigned int r, unsigned int off)
{
    int i;

    e8(e, 0x41 | ((r >> 3) << 2));
    for (i = 0; i < nopc; i++) {
        e8(e, opc[i]);
    }
    e8(e, 0x80 | ((r & 7) << 3) | 3);
    e32(e, off);
}

static const unsigned char xd_op_fxsr[2] = { 0x0F, 0xAE };
static const unsigned char xd_op_x87[1] = { 0xD9 };
static const unsigned char xd_op_movaps_ld[2] = { 0x0F, 0x28 };
static const unsigned char xd_op_movaps_st[2] = { 0x0F, 0x29 };

/* cmp byte [r14 + live], 0 */
static void e_fp_live_cmp(XDEmit *e)
{
    e8(e, 0x41);
    e8(e, 0x80);
    e_env(e, 7, e->cfg->off_fp_live);
    e8(e, 0);
}

/* mov byte [r14 + live], v */
static void e_fp_live_set(XDEmit *e, unsigned int v)
{
    e8(e, 0x41);
    e8(e, 0xC6);
    e_env(e, 0, e->cfg->off_fp_live);
    e8(e, v);
}

/* The guest's floating-point state out of the host's, into the image
 * (R11 is the area's address after it), and the host's own control words
 * back: C code runs next. */
static void e_fp_save(XDEmit *e, int quick)
{
    e_fp_area(e);
    e_r11(e, xd_op_fxsr, 2, 0, 0);                              /* fxsave */
    if (quick) {
        /* emms: an empty stack is all the helpers called from a block
         * want of the x87 (and its control word, below) */
        e8(e, 0x0F);
        e8(e, 0x77);
    } else {
        e8(e, 0xDB);
        e8(e, 0xE3);                                            /* fninit */
    }
    e_r11(e, xd_op_x87, 1, 5, (unsigned int)offsetof(XDFpArea, host_fcw));
    e_r11(e, xd_op_fxsr, 2, 2,
          (unsigned int)offsetof(XDFpArea, host_mxcsr));       /* ldmxcsr */
}

static int xd_has_fp(const XDConfig *cfg)
{
    return cfg->fp_fill.lo || cfg->fp_fill.hi;
}

unsigned int xd_emit_thunks(XDConfig *cfg, unsigned char *out, XDAddr at)
{
    static const unsigned char flags_in[] = {
        0x41, 0x89, 0xC0,             /* mov r8d, eax */
        0x41, 0xC1, 0xE8, 0x0B,       /* shr r8d, 11 */
        0x41, 0x83, 0xE0, 0x01,       /* and r8d, 1 */
        0x41, 0x80, 0xC0, 0x7F,       /* add r8b, 0x7F: OF */
        0x88, 0xC4,                   /* mov ah, al */
        0x9E                          /* sahf */
    };
    static const unsigned char flags_out[] = {
        0x41, 0x0F, 0x90, 0xC0,       /* seto r8b */
        0x9F,                         /* lahf */
        0x0F, 0xB6, 0xC4,             /* movzx eax, ah */
        0x25, 0xD5, 0x00, 0x00, 0x00, /* and eax, 0xD5 */
        0x45, 0x0F, 0xB6, 0xC0,       /* movzx r8d, r8b */
        0x41, 0xC1, 0xE0, 0x0B,       /* shl r8d, 11 */
        0x44, 0x09, 0xC0              /* or eax, r8d */
    };
    XDBlock dummy;
    XDEmit em;
    XDEmit *e = &em;
    unsigned int r, skip;

    dummy.out_addr = at;
    e->p = out;
    e->n = 0;
    e->cfg = cfg;
    e->b = &dummy;

    /* Into a block from the code around it: the flags, whatever form the
     * CPU state has them in, and the registers, to the host's. */
    cfg->fill.lo = at.lo + e->n;
    cfg->fill.hi = at.hi + (cfg->fill.lo < at.lo ? 1u : 0u);
    e8(e, 0x41);
    e8(e, 0x81);
    e_env(e, 7, cfg->off_cc_op);
    e32(e, (unsigned int)cfg->cc_eflags);
    e8(e, 0x74);
    skip = e->n;
    e8(e, 0);
    /* sub rsp, 40; call flags_sync; add rsp, 40 */
    e8(e, 0x48);
    e8(e, 0x83);
    e8(e, 0xEC);
    e8(e, 0x28);
    e_call_env(e, cfg->flags_sync);
    e8(e, 0x48);
    e8(e, 0x83);
    e8(e, 0xC4);
    e8(e, 0x28);
    e->p[skip] = (unsigned char)(e->n - skip - 1);
    e_env_load(e, 0, cfg->off_cc_src);
    e_bytes(e, flags_in, sizeof(flags_in));
    e8(e, 0x49);
    e8(e, 0xBD);
    eaddr(e, cfg->mirror_base);
    for (r = 0; r < 8; r++) {
        e_env_load(e, xd_host_reg[r], cfg->off_regs + 4 * (int)r);
    }
    e8(e, 0xC3);

    /* Out of one: the registers and the flags to the CPU state, which is
     * in RBP again. */
    cfg->spill.lo = at.lo + e->n;
    cfg->spill.hi = at.hi + (cfg->spill.lo < at.lo ? 1u : 0u);
    for (r = 0; r < 8; r++) {
        e_env_store(e, xd_host_reg[r], cfg->off_regs + 4 * (int)r);
    }
    e_bytes(e, flags_out, sizeof(flags_out));
    e_env_store(e, 0, cfg->off_cc_src);
    e_env_store_imm(e, cfg->off_cc_op, (unsigned int)cfg->cc_eflags);
    if (xd_has_fp(cfg)) {
        /* ... and the floating-point state, when blocks made it the
         * host's: the image, then from that to the CPU state. What runs
         * next has the host's own control words, and Windows' XMM6 and
         * XMM7 as the blocks' caller left them. */
        /* movzx eax, byte [r14 + live]; mov [r14 + left], al */
        e8(e, 0x41);
        e8(e, 0x0F);
        e8(e, 0xB6);
        e_env(e, 0, cfg->off_fp_live);
        e8(e, 0x41);
        e8(e, 0x88);
        e_env(e, 0, cfg->off_fp_left);
        e_fp_live_cmp(e);
        e8(e, 0x74);
        skip = e->n;
        e8(e, 0);
        e_fp_save(e, 0);
        if (cfg->win64) {
            e_r11(e, xd_op_movaps_ld, 2, 6,
                  (unsigned int)offsetof(XDFpArea, host_xmm));
            e_r11(e, xd_op_movaps_ld, 2, 7,
                  (unsigned int)offsetof(XDFpArea, host_xmm) + 16);
        }
        e_fp_live_set(e, 0);
        e8(e, 0x48);
        e8(e, 0x83);
        e8(e, 0xEC);
        e8(e, 0x28);
        e_call_env(e, cfg->fp_spill);
        e8(e, 0x48);
        e8(e, 0x83);
        e8(e, 0xC4);
        e8(e, 0x28);
        e->p[skip] = (unsigned char)(e->n - skip - 1);
    }
    e8(e, 0x4C);
    e8(e, 0x89);
    e8(e, 0xF5);
    e8(e, 0xC3);

    if (xd_has_fp(cfg)) {
        /* The guest's floating-point state to the host's, for a block
         * that has such instructions and finds it in the CPU state: the
         * caller's function makes the image, FXRSTOR loads it. Every
         * register and the saved flags (R8, RAX) are kept; the zero flag
         * says the state may not be loaded.
         *
         * The host's control words are remembered to be put back, and
         * what Windows wants preserved of its registers: XMM6 and XMM7
         * beside the image, XMM8-XMM15 (no block touches them) through
         * the image itself. */
        static const unsigned char push[] = {
            0x50, 0x51, 0x52, 0x56, 0x57, 0x41, 0x50, /* rax rcx rdx rsi
                                                         rdi r8 */
            0x48, 0x83, 0xEC, 0x28                    /* sub rsp, 40 */
        };
        static const unsigned char pop[] = {
            0x41, 0x58, 0x5F, 0x5E, 0x5A, 0x59, 0x58
        };

        cfg->fp_fill_thunk.lo = at.lo + e->n;
        cfg->fp_fill_thunk.hi = at.hi + (cfg->fp_fill_thunk.lo < at.lo ? 1u
                                                                       : 0u);
        e_bytes(e, push, sizeof(push));
        e_call_env(e, cfg->fp_fill);
        e8(e, 0x48);
        e8(e, 0x83);
        e8(e, 0xC4);
        e8(e, 0x28);
        e8(e, 0x85);
        e8(e, 0xC0);                                    /* test eax, eax */
        e8(e, 0x74);
        skip = e->n;
        e8(e, 0);
        e_fp_area(e);
        e_r11(e, xd_op_x87, 1, 7,
              (unsigned int)offsetof(XDFpArea, host_fcw));      /* fnstcw */
        e_r11(e, xd_op_fxsr, 2, 3,
              (unsigned int)offsetof(XDFpArea, host_mxcsr));   /* stmxcsr */
        if (cfg->win64) {
            e_r11(e, xd_op_movaps_st, 2, 6,
                  (unsigned int)offsetof(XDFpArea, host_xmm));
            e_r11(e, xd_op_movaps_st, 2, 7,
                  (unsigned int)offsetof(XDFpArea, host_xmm) + 16);
            for (r = 8; r < 16; r++) {
                e_r11(e, xd_op_movaps_st, 2, r, XD_FX_XMM + 16 * r);
            }
        }
        if (cfg->avx) {
            /* vzeroupper: the SSE instructions to come are not VEX ones */
            e8(e, 0xC5);
            e8(e, 0xF8);
            e8(e, 0x77);
        }
        e_r11(e, xd_op_fxsr, 2, 1, 0);                        /* fxrstor */
        e_fp_live_set(e, 1);
        e->p[skip] = (unsigned char)(e->n - skip - 1);
        e_bytes(e, pop, sizeof(pop));
        e_fp_live_cmp(e);
        e8(e, 0xC3);
    }
    if (xd_has_fp(cfg)) {
        /* An x87 instruction the caller computes (R10: with what), from
         * a block whose floating-point state is the host's: the state to
         * the image, the caller's function with the host's own control
         * words, the image back. Every register and the flags are kept. */
        static const unsigned char push[] = {
            0x9C, 0x50, 0x51, 0x52, 0x56, 0x57,   /* pushfq; rax rcx rdx
                                                     rsi rdi */
            0x48, 0x83, 0xEC, 0x28                /* sub rsp, 40 */
        };
        static const unsigned char pop[] = {
            0x48, 0x83, 0xC4, 0x28,
            0x5F, 0x5E, 0x5A, 0x59, 0x58, 0x9D, 0xC3
        };

        cfg->fp_call_thunk.lo = at.lo + e->n;
        cfg->fp_call_thunk.hi = at.hi + (cfg->fp_call_thunk.lo < at.lo ? 1u
                                                                       : 0u);
        e_bytes(e, push, sizeof(push));
        e_fp_save(e, 1);
        /* mov rsi / rdx, r10 */
        e8(e, 0x4C);
        e8(e, 0x89);
        e8(e, cfg->win64 ? 0xD2 : 0xD6);
        e_call_env(e, cfg->fp_call);
        e_fp_area(e);
        if (cfg->avx) {
            e8(e, 0xC5);
            e8(e, 0xF8);
            e8(e, 0x77);
        }
        e_r11(e, xd_op_fxsr, 2, 1, 0);
        e_bytes(e, pop, sizeof(pop));
    }
    return e->n;
}

/* A jump out of the block, whose target's code comes after the body */
typedef struct XDLeave {
    unsigned int rel_at;   /* its rel32 */
    unsigned int pc;       /* where the guest goes */
    int slot;              /* the direct exit's number, -1: by the lookup */
} XDLeave;

static void e_patch32(XDEmit *e, unsigned int rel_at)
{
    unsigned int d = e->n - rel_at - 4;

    e->p[rel_at] = (unsigned char)d;
    e->p[rel_at + 1] = (unsigned char)(d >> 8);
    e->p[rel_at + 2] = (unsigned char)(d >> 16);
    e->p[rel_at + 3] = (unsigned char)(d >> 24);
}

/* Inspect only an already borrowed, complete first-page suffix. No target
 * lookback or optional page fetch: incomplete loans keep the original exit. */
static int e_boundary_lookup(const XDEmit *e, unsigned int pc)
{
    const XDBlock *b = e->b;
    unsigned int offset, avail, length;

    if (!b->ret_cache || pc < b->pc || ((pc ^ b->pc) & ~0xFFFu)) {
        return 0;
    }
    avail = 0x1000u - (pc & 0xFFFu);
    offset = pc - b->pc;
    if (avail >= 15 || offset >= b->code_len ||
        avail > b->code_len - offset) {
        return 0;
    }
    return xd_first_insn_probe(e->cfg, b->code + offset, avail, pc,
               xd_has_fp(e->cfg) ? b->fp : 0, &length) == XD_DECODE_MORE;
}

/* Leaves for the block at pc by a jump (jcc: its condition, or -1) */
static void e_leave(XDEmit *e, XDLeave *lv, int *nlv, int *slot,
                    unsigned int pc, int jcc)
{
    XDLeave *l = &lv[(*nlv)++];

    if (jcc >= 0) {
        e8(e, 0x0F);
        e8(e, 0x80 | (unsigned int)jcc);
    } else {
        e8(e, 0xE9);
    }
    l->rel_at = e->n;
    e32(e, 0);
    l->pc = pc;
    /* Only a proved incomplete prefix uses the existing computed cache.
     * Legal one-page and unknown targets retain ordinary static exits. */
    int boundary_lookup = e_boundary_lookup(e, pc);
    if (!boundary_lookup && *slot < 2 &&
        (!e->b->same_page_only || ((pc ^ e->b->pc) & ~0xFFFu) == 0)) {
        l->slot = (*slot)++;
    } else {
        l->slot = -1;
    }
}

/* shl r9d, 4 of the address in src's (R10D or EAX) index in the table of
 * blocks entered by computed jumps (XD_RET_INDEX):
 * mov r9d, src; shr r9d, bits; xor r9d, src; xor r9d, mix; and r9d, mask;
 * shl r9d, 4 */
static void e_ret_index(XDEmit *e, int src_r10)
{
    unsigned int mix = (unsigned int)e->b->ret_id * XD_RET_MIX;

    e8(e, src_r10 ? 0x45 : 0x41);
    e8(e, 0x89);
    e8(e, src_r10 ? 0xD1 : 0xC1);
    e8(e, 0x41);
    e8(e, 0xC1);
    e8(e, 0xE9);
    e8(e, (unsigned int)e->cfg->ret_cache_bits);
    e8(e, src_r10 ? 0x45 : 0x41);
    e8(e, 0x31);
    e8(e, src_r10 ? 0xD1 : 0xC1);
    if (mix) {
        e8(e, 0x41);
        e8(e, 0x81);
        e8(e, 0xF1);
        e32(e, mix);
    }
    e8(e, 0x41);
    e8(e, 0x81);
    e8(e, 0xE1);
    e32(e, (1u << e->cfg->ret_cache_bits) - 1);
    e8(e, 0x41);
    e8(e, 0xC1);
    e8(e, 0xE1);
    e8(e, 0x04);
}

/* Leaves for the block at the address in R10D: its code from the table of
 * blocks entered this way, else by the lookup, which enters it there. The
 * flags are the guest's throughout. */
static int e_leave_r10(XDEmit *e)
{
    unsigned int miss;

    if (!e->b->ret_cache) {
        goto ask;
    }
    e_flags_save(e);
    e_ret_index(e, 1);
    /* mov r11, table; add r9, r11 */
    e8(e, 0x49);
    e8(e, 0xBB);
    eaddr(e, e->cfg->ret_cache);
    e8(e, 0x4D);
    e8(e, 0x01);
    e8(e, 0xD9);
    /* mov r11, [r11 - 8]: the key's high half; or r11, r10;
     * cmp [r9], r11; jne miss */
    e8(e, 0x4D);
    e8(e, 0x8B);
    e8(e, 0x9B);
    e32(e, (unsigned int)(-8 * (e->b->ret_id + 1)));
    e8(e, 0x4D);
    e8(e, 0x09);
    e8(e, 0xD3);
    e8(e, 0x4D);
    e8(e, 0x39);
    e8(e, 0x19);
    e8(e, 0x75);
    miss = e->n;
    e8(e, 0);
    e_flags_restore(e);
    /* jmp [r9 + 8] */
    e8(e, 0x41);
    e8(e, 0xFF);
    e8(e, 0x61);
    e8(e, 0x08);
    e->p[miss] = (unsigned char)(e->n - miss - 1);
    /* the other way: xor r9, 16; cmp [r9], r11; jne miss */
    e8(e, 0x49);
    e8(e, 0x83);
    e8(e, 0xF1);
    e8(e, 0x10);
    e8(e, 0x4D);
    e8(e, 0x39);
    e8(e, 0x19);
    e8(e, 0x75);
    miss = e->n;
    e8(e, 0);
    e_flags_restore(e);
    e8(e, 0x41);
    e8(e, 0xFF);
    e8(e, 0x61);
    e8(e, 0x08);
    e->p[miss] = (unsigned char)(e->n - miss - 1);
    e_flags_restore(e);
ask:
    e_env_store(e, H_R10, e->cfg->off_eip);
    if (!e_call_abs(e, e->cfg->spill)) {
        return 0;
    }
    if (e->b->use_budget) {
        e_budget_publish(e);
    }
    if (e->b->ret_cache && e->ncount + 2 <= 8) {
        /* Not a direct block's address, or none known: the other
         * translator's blocks have the table's second half, looked in
         * the same way now that the guest's state is the CPU state's.
         * Found there, the way out is counted as the lookup counts it
         * (XDConfig.left), and at the count's end is the lookup's. */
        unsigned int miss2, go, slow;

        e_env_load(e, 0, e->cfg->off_eip);
        e_ret_index(e, 0);
        /* mov r11, table; lea r9, [r9 + r11 + its half]; mov r11,
         * [r11 - 8]; or r11, rax; cmp [r9], r11; jne miss */
        e8(e, 0x49);
        e8(e, 0xBB);
        eaddr(e, e->cfg->ret_cache);
        e8(e, 0x4F);
        e8(e, 0x8D);
        e8(e, 0x8C);
        e8(e, 0x19);
        e32(e, 16u << e->cfg->ret_cache_bits);
        e8(e, 0x4D);
        e8(e, 0x8B);
        e8(e, 0x9B);
        e32(e, (unsigned int)(-8 * (e->b->ret_id + 1)));
        e8(e, 0x49);
        e8(e, 0x09);
        e8(e, 0xC3);
        /* cmp [r9], r11; je found; xor r9, 16 (the other way);
         * cmp [r9], r11; jne miss */
        e8(e, 0x4D);
        e8(e, 0x39);
        e8(e, 0x19);
        e8(e, 0x74);
        e8(e, 0x09);
        e8(e, 0x49);
        e8(e, 0x83);
        e8(e, 0xF1);
        e8(e, 0x10);
        e8(e, 0x4D);
        e8(e, 0x39);
        e8(e, 0x19);
        e8(e, 0x75);
        miss2 = e->n;
        e8(e, 0);
        /* sub dword [rip + count], 1; jnz go; mov dword [rip + count], 1;
         * jmp miss; go: jmp [r9 + 8] */
        e8(e, 0x83);
        e8(e, 0x2D);
        e->count_at[e->ncount] = e->n;
        e->count_after[e->ncount++] = 1;
        e32(e, 0);
        e8(e, 0x01);
        e8(e, 0x75);
        go = e->n;
        e8(e, 0);
        e8(e, 0xC7);
        e8(e, 0x05);
        e->count_at[e->ncount] = e->n;
        e->count_after[e->ncount++] = 4;
        e32(e, 0);
        e32(e, 1);
        e8(e, 0xEB);
        slow = e->n;
        e8(e, 0);
        e->p[go] = (unsigned char)(e->n - go - 1);
        e8(e, 0x41);
        e8(e, 0xFF);
        e8(e, 0x61);
        e8(e, 0x08);
        e->p[miss2] = (unsigned char)(e->n - miss2 - 1);
        e->p[slow] = (unsigned char)(e->n - slow - 1);
    }
    e_call_env_tb(e, e->cfg->lookup);
    if (e->b->use_budget) {
        e_budget_reload(e);
    }
    /* jmp rax */
    e8(e, 0xFF);
    e8(e, 0xE0);
    return 1;
}

/* The instruction's code when it is the same instruction */
/* Whether the x87 instruction pushes onto the stack: FLD and FILD from
 * memory, FLD ST(i) and the constants (FLD1, FLDZ and the like) */
static int xd_x87_pushes(const XDInsn *in)
{
    unsigned int g = in->op & 7;

    /* (MMX is of the x87 class too) */
    if (in->map || in->op < 0xD8 || in->op > 0xDF) {
        return 0;
    }
    if (in->mod != 3) {
        return (g == 1 && in->reg == 0) || (g == 3 && (in->reg == 0 || in->reg == 5)) ||
               (g == 5 && in->reg == 0) || (g == 7 && (in->reg == 0 || in->reg == 5));
    }
    return g == 1 && (in->reg == 0 || (in->reg == 5 && in->rm != 7));
}

static void e_pass(XDEmit *e, const XDInsn *in)
{
    unsigned char opc[2];
    int nopc = 0;

    if (in->map) {
        opc[nopc++] = 0x0F;
    }
    opc[nopc++] = in->op;
    if (in->has_modrm) {
        unsigned int hreg = in->regk == RK_GPR ? xd_host_reg[in->reg]
                                               : in->reg;

        e_modrm_insn(e, in, opc, nopc, hreg,
                     in->pf3 ? 0xF3u : in->p66 ? 0x66u : 0u);
    } else {
        if (in->p66) {
            e8(e, 0x66);
        }
        e8(e, opc[0]);
        if (nopc > 1) {
            e8(e, opc[1]);
        }
    }
    e_imm(e, in);
}

/* mov r10d, r/m32 */
static void e_load_rm_r10(XDEmit *e, const XDInsn *in)
{
    static const unsigned char opc[1] = { 0x8B };

    e_modrm_insn(e, in, opc, 1, H_R10, 0);
}

/* A string instruction (in->op: A4-AF). The guest's direction flag is
 * the CPU state's: the step is taken from there. */
static void e_string(XDEmit *e, const XDInsn *in)
{
    unsigned int op = in->op;
    int byte = !(op & 1);
    unsigned int scale = byte ? 0u : in->p66 ? 1u : 2u;
    unsigned int ld = byte ? 0x8Au : 0x8Bu, st = byte ? 0x88u : 0x89u;
    unsigned int cmp = byte ? 0x3Au : 0x3Bu;
    int src = op == 0xA4 || op == 0xA5 || op == 0xA6 || op == 0xA7 ||
              op == 0xAC || op == 0xAD;
    int dst = !(op == 0xAC || op == 0xAD);

    /* mov r10d, [r14 + df] */
    e_env_load(e, H_R10, e->cfg->off_df);
    switch (op & 0xFE) {
    case 0xA4:
        /* mov r9, [r13 + rsi]; mov [r13 + rdi], r9 */
        if (in->p66) {
            e8(e, 0x66);
        }
        e8(e, 0x45);
        e8(e, ld);
        e8(e, 0x4C);
        e8(e, 0x35);
        e8(e, 0x00);
        if (in->p66) {
            e8(e, 0x66);
        }
        e8(e, 0x45);
        e8(e, st);
        e8(e, 0x4C);
        e8(e, 0x3D);
        e8(e, 0x00);
        break;
    case 0xA6:
        /* mov r9, [r13 + rsi]; cmp r9, [r13 + rdi] */
        if (in->p66) {
            e8(e, 0x66);
        }
        e8(e, 0x45);
        e8(e, ld);
        e8(e, 0x4C);
        e8(e, 0x35);
        e8(e, 0x00);
        if (in->p66) {
            e8(e, 0x66);
        }
        e8(e, 0x45);
        e8(e, cmp);
        e8(e, 0x4C);
        e8(e, 0x3D);
        e8(e, 0x00);
        break;
    case 0xAA:
        /* mov [r13 + rdi], eax */
        if (in->p66) {
            e8(e, 0x66);
        }
        e8(e, 0x41);
        e8(e, st);
        e8(e, 0x44);
        e8(e, 0x3D);
        e8(e, 0x00);
        break;
    case 0xAC:
        /* mov eax, [r13 + rsi] */
        if (in->p66) {
            e8(e, 0x66);
        }
        e8(e, 0x41);
        e8(e, ld);
        e8(e, 0x44);
        e8(e, 0x35);
        e8(e, 0x00);
        break;
    default:
        /* cmp eax, [r13 + rdi] */
        if (in->p66) {
            e8(e, 0x66);
        }
        e8(e, 0x41);
        e8(e, cmp);
        e8(e, 0x44);
        e8(e, 0x3D);
        e8(e, 0x00);
        break;
    }
    /* lea esi, [rsi + r10 * size]; lea edi, [rdi + r10 * size]: the
     * flags stay */
    if (src) {
        e8(e, 0x42);
        e8(e, 0x8D);
        e8(e, 0x34);
        e8(e, (scale << 6) | 0x16);
    }
    if (dst) {
        e8(e, 0x42);
        e8(e, 0x8D);
        e8(e, 0x3C);
        e8(e, (scale << 6) | 0x17);
    }
}

/* REP MOVS and REP STOS, by the host's own, on host addresses.
 *
 * The other translator counts an iteration as an instruction and may
 * leave between two; here the iterations the budget still pays for are
 * run at once (ECX of them, or fewer), and when some are left the block
 * is left with RF set, as that translator leaves it between iterations.
 * A count going backwards (DF set) is not run here at all.
 *
 * While the host's instruction runs, RSI and RDI are host addresses, RCX
 * counts this run's iterations and R10 has the ones left for later: a
 * fault there finds the guest's values with xd_fault_fix(). */
static void e_rep_string(XDEmit *e, const XDInsn *in, unsigned int *bail_at,
                         unsigned int *more_at)
{
    static const unsigned char split[] = {
        0x41, 0x89, 0xC9              /* mov r9d, ecx */
    };
    static const unsigned char pay[] = {
        0x45, 0x39, 0xF9,             /* cmp r9d, r15d */
        0x45, 0x0F, 0x47, 0xCF,       /* cmova r9d, r15d */
        0x45, 0x29, 0xCF              /* sub r15d, r9d */
    };
    static const unsigned char rest[] = {
        0x41, 0x89, 0xCA,             /* mov r10d, ecx */
        0x45, 0x29, 0xCA,             /* sub r10d, r9d */
        0x44, 0x89, 0xC9              /* mov ecx, r9d */
    };
    static const unsigned char to_host_si[] = {
        0x49, 0x8D, 0x74, 0x35, 0x00  /* lea rsi, [r13 + rsi] */
    };
    static const unsigned char to_host_di[] = {
        0x49, 0x8D, 0x7C, 0x3D, 0x00  /* lea rdi, [r13 + rdi] */
    };
    static const unsigned char back_si[] = {
        0x4C, 0x29, 0xEE,             /* sub rsi, r13 */
        0x89, 0xF6                    /* mov esi, esi: 4 GiB wraps */
    };
    static const unsigned char back_di[] = {
        0x4C, 0x29, 0xEF,             /* sub rdi, r13 */
        0x89, 0xFF                    /* mov edi, edi */
    };
    static const unsigned char left[] = {
        0x44, 0x01, 0xD1,             /* add ecx, r10d: what this run left
                                         (a compare that stopped) and the
                                         ones for later */
        0x45, 0x85, 0xD2              /* test r10d, r10d */
    };
    const unsigned int op = in->op & 0xFE;
    const int src = op == 0xA4 || op == 0xA6 || op == 0xAC;
    const int dst = op != 0xAC;
    const int cmp = op == 0xA6 || op == 0xAE;

    e_flags_save(e);
    /* cmp dword [r14 + df], 1; jne bail */
    e8(e, 0x41);
    e8(e, 0x83);
    e_env(e, 7, e->cfg->off_df);
    e8(e, 0x01);
    e8(e, 0x0F);
    e8(e, 0x85);
    *bail_at = e->n;
    e32(e, 0);
    e_bytes(e, split, sizeof(split));
    if (e->b->use_budget) {
        e_bytes(e, pay, sizeof(pay));
    }
    e_bytes(e, rest, sizeof(rest));
    e_flags_restore(e);
    if (src) {
        e_bytes(e, to_host_si, sizeof(to_host_si));
    }
    if (dst) {
        e_bytes(e, to_host_di, sizeof(to_host_di));
    }
    e8(e, in->pf2 ? 0xF2 : 0xF3);
    if (in->p66) {
        e8(e, 0x66);
    }
    e8(e, in->op);
    e_flags_save(e);
    if (src) {
        e_bytes(e, back_si, sizeof(back_si));
    }
    if (dst) {
        e_bytes(e, back_di, sizeof(back_di));
    }
    e_bytes(e, left, sizeof(left));
    if (!cmp) {
        /* jnz more */
        e8(e, 0x0F);
        e8(e, 0x85);
        *more_at = e->n;
        e32(e, 0);
    } else {
        /* A compare that stopped on its condition is done, whatever the
         * count left. It goes on (the block left with RF set, as for the
         * others) only when ones are left for later and this run did
         * not stop: it ran some (r9d), and ZF (AH bit 6, from LAHF) says
         * to go on, set for REPE, clear for REPNE.
         * jz done; test r9d, r9d; jz more; test ah, 40h; jz/jnz done;
         * more: jmp (patched); done: */
        unsigned int done1, done2;

        e8(e, 0x74);
        done1 = e->n;
        e8(e, 0);
        e8(e, 0x45);
        e8(e, 0x85);
        e8(e, 0xC9);
        e8(e, 0x74);
        e8(e, 5);                     /* over test ah and its jump */
        e8(e, 0xF6);
        e8(e, 0xC4);
        e8(e, 0x40);
        e8(e, in->pf2 ? 0x75 : 0x74);
        done2 = e->n;
        e8(e, 0);
        e8(e, 0xE9);
        *more_at = e->n;
        e32(e, 0);
        e->p[done1] = (unsigned char)(e->n - done1 - 1);
        e->p[done2] = (unsigned char)(e->n - done2 - 1);
    }
    e_flags_restore(e);
}

int xd_fault_fix(const unsigned char *host_pc, xd_reg64 *gpr, XDAddr mirror)
{
    xd_reg64 base = ((xd_reg64)mirror.hi << 32) | mirror.lo;
    const unsigned char *p = host_pc;

    if (*p != 0xF3 && *p != 0xF2) {
        return 0;
    }
    p++;
    if (*p == 0x66) {
        p++;
    }
    switch (*p) {
    case 0xA4:
    case 0xA5:
    case 0xA6:
    case 0xA7:
        gpr[6] -= base;
        /* fall through */
    case 0xAA:
    case 0xAB:
    case 0xAE:
    case 0xAF:
        gpr[7] -= base;
        break;
    case 0xAC:
    case 0xAD:
        gpr[6] -= base;
        break;
    default:
        return 0;
    }
    gpr[15] += gpr[1];
    gpr[1] += gpr[10];
    return 1;
}

/* Whether a store-free run's count is still checked: not when the block's
 * first guest access is a store (the store resets the count at once). */
static int xd_quiet_checked(const XDInsn *ins, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        if (ins[i].mem_write) {
            return ins[i].mem_read != 0;
        }
        if (ins[i].mem_read) {
            return 1;
        }
    }
    return 1;
}

/* Whether the block of len bytes is a delay loop: a count on the stack
 * taken down to zero, four instructions an iteration and nothing else
 *
 *     mov eax, [esp + d]; dec eax; mov [esp + d], eax; jne (the mov)
 *
 * (every game's Direct3D waits for the GPU in one). The translator runs
 * as many of its iterations at once as the budget pays for: the guest's
 * registers, flags, memory and time are the ones it would have reached
 * one iteration at a time. */
static int xd_countdown(const XDBlock *b, unsigned int len)
{
    const unsigned char *c = b->code;

    return len == 11 && c[0] == 0x8B && c[1] == 0x44 && c[2] == 0x24 &&
           c[4] == 0x48 && c[5] == 0x89 && c[6] == 0x44 && c[7] == 0x24 &&
           c[8] == c[3] && c[9] == 0x75 && c[10] == 0xF5;
}

int xd_translate(const XDConfig *cfg, XDBlock *b)
{
    XDInsn ins[XD_MAX_INSNS];
    XDLeave lv[2];
    XDEmit em;
    XDEmit *e = &em;
    unsigned int off = 0;
    unsigned int fix_budget[2], fix_quiet = 0, fix_moved = 0;
    unsigned int stub[2], count_fix[2];
    unsigned int fix_fp = 0, fp_back = 0;
    unsigned int bail_at[XD_MAX_INSNS], more_at[XD_MAX_INSNS];
    unsigned char bail_insn[XD_MAX_INSNS], more_insn[XD_MAX_INSNS];
    int nbail = 0, nmore = 0, has_fp = 0, last_fip = -1, last_fdp = -1;
    int nfp = 0;
    int n = 0, nfb = 0, nlv = 0, i, slot = 0;
    int ended = 0, stored = 0, flags_live = 1, flags_seen = 0, quiet_check;
    int countdown;
    int max = b->max_insns;

    if (max > XD_MAX_INSNS) {
        max = XD_MAX_INSNS;
    }
    while (n < max) {
        XDInsn *in = &ins[n];

        if (b->stop && b->stop(b->stop_opaque, b->pc + off)) {
            break;
        }
        if (!xd_decode(b->code + off, b->code_len - off, b->pc + off,
                       xd_has_fp(cfg) ? b->fp : 0, cfg, in)) {
            break;
        }
        if (in->fp) {
            has_fp = 1;
            nfp++;
        }
        if (in->fip) {
            last_fip = n;
        }
        if (in->fdp) {
            last_fdp = n;
        }
        b->insn_pc[n] = in->pc;
        if (!flags_seen && !xd_no_fault(in)) {
            /* an instruction that may fault before the flags are set
             * anew: the fault is taken with the flags the block was
             * entered with */
            flags_seen = 1;
        }
        if (in->fl && !flags_seen) {
            /* the flags the block is entered with are dead when its first
             * instruction to touch them sets them all (and none could
             * fault so far) */
            flags_seen = 1;
            flags_live = (in->fl & (F_R | F_A)) != F_A;
        }
        off += in->len;
        n++;
        if (in->kind == K_JCC || in->kind == K_JMP || in->kind == K_JMP_E ||
            in->kind == K_CALL || in->kind == K_CALL_E ||
            in->kind == K_RET) {
            ended = 1;
            break;
        }
    }
    if (n == 0 || (!ended && n < max && nfp < XD_FP_PART)) {
        /* The block is taken whole or not at all: one that stopped at an
         * instruction the translator leaves alone would hand the rest to
         * the other translator every time it runs, and the guest's state
         * with it, which costs more than the block saves. But not when
         * what it has so far is floating-point code, which the other
         * translator runs many times slower: that part is taken, and
         * the block ends before the instruction. */
        return 0;
    }
    countdown = b->use_budget && xd_countdown(b, off);
    quiet_check = b->quiet == 2 && xd_quiet_checked(ins, n);

    e->p = b->out;
    e->n = 0;
    e->ncount = 0;
    e->cfg = cfg;
    e->b = b;
    b->n_insns = n;
    b->has_fp = has_fp;
    b->guest_len = off;
    b->jmp_insn[0] = b->jmp_insn[1] = -1;
    b->jmp_reset[0] = b->jmp_reset[1] = -1;
    b->chain[0] = b->chain[1] = -1;
    stub[0] = stub[1] = 0;
    count_fix[0] = count_fix[1] = 0;

    /* From the code around: the CPU state to R14, the guest's to the
     * host's registers */
    e8(e, 0x49);
    e8(e, 0x89);
    e8(e, 0xEE);
    if (b->pc_guard) {
        /* cmp dword [r14 + eip], pc; jne moved */
        e8(e, 0x41);
        e8(e, 0x81);
        e_env(e, 7, cfg->off_eip);
        e32(e, b->pc);
        e8(e, 0x0F);
        e8(e, 0x85);
        fix_moved = e->n;
        e32(e, 0);
    }
    if (!e_call_abs(e, cfg->fill)) {
        return 0;
    }

    /* From another block: here. The budget, as every block of the core:
     * the block's instructions come off, and a negative count or a
     * request leaves before any of them ran. The guest's flags are put
     * aside for it: leaving, they are the guest's state; staying, they
     * are put back unless the block sets them before it needs them. */
    b->n_entry = (int)e->n;
    if (b->use_budget || b->irq_check || quiet_check || has_fp) {
        e_flags_save(e);
    }
    if (b->use_budget) {
        /* sub r15d, n; js leave */
        e8(e, 0x41);
        e8(e, 0x81);
        e8(e, 0xEF);
        e32(e, (unsigned int)n);
        e8(e, 0x0F);
        e8(e, 0x88);
        fix_budget[nfb++] = e->n;
        e32(e, 0);
        if (b->irq_check) {
            /* cmp byte [r14 + high + 1], 0; js leave */
            e8(e, 0x41);
            e8(e, 0x80);
            e_env(e, 7, cfg->off_budget_high + 1);
            e8(e, 0);
            e8(e, 0x0F);
            e8(e, 0x88);
            fix_budget[nfb++] = e->n;
            e32(e, 0);
        }
    } else if (b->irq_check) {
        /* cmp dword [r14 + all], 0; js leave */
        e8(e, 0x41);
        e8(e, 0x83);
        e_env(e, 7, cfg->off_budget_all);
        e8(e, 0);
        e8(e, 0x0F);
        e8(e, 0x88);
        fix_quiet = e->n;
        e32(e, 0);
    }
    if (has_fp) {
        /* The block's floating-point instructions run on the host's
         * state: when that is not the guest's yet, it is loaded (after
         * the block's code), or the block is not run:
         * cmp byte [r14 + live], 0; je load */
        e_fp_live_cmp(e);
        e8(e, 0x0F);
        e8(e, 0x84);
        fix_fp = e->n;
        e32(e, 0);
        fp_back = e->n;
    }
    if (quiet_check) {
        /* mov r9d, [r14 + quiet]; sub r9d, n; mov [...], r9d; js leave */
        e_env_load(e, 9, cfg->off_quiet);
        e8(e, 0x41);
        e8(e, 0x81);
        e8(e, 0xE9);
        e32(e, (unsigned int)n);
        e_env_store(e, 9, cfg->off_quiet);
        e8(e, 0x0F);
        e8(e, 0x88);
        if (fix_quiet) {
            return 0; /* (no quiet count without a budget) */
        }
        fix_quiet = e->n;
        e32(e, 0);
    }
    if (b->use_budget || b->irq_check || quiet_check || has_fp) {
        if (flags_live) {
            e_flags_restore(e);
        } else {
            /* mov rax, r8: the block sets the flags before it needs them */
            e8(e, 0x4C);
            e8(e, 0x89);
            e8(e, 0xC0);
        }
    }

    for (i = 0; i < n; i++) {
        const XDInsn *in = &ins[i];
        unsigned int next = in->pc + in->len;

        if (i == 0 && countdown) {
            /* The count is loaded and stored back (a store that fails
             * leaves before anything changed: the ones not run could
             * not fail either), then taken down by the iterations the
             * count and the budget both still have, less this one; the
             * budget by their instructions. The DEC that follows makes
             * the flags the last of them left, but for CF, kept here. */
            static const unsigned char load[1] = { 0x8B };
            static const unsigned char store[1] = { 0x89 };
            static const unsigned char skip[] = {
                0x44, 0x89, 0xD0,           /* mov eax, r10d */
                0x41, 0x0F, 0x92, 0xC3,     /* setc r11b */
                0x45, 0x8D, 0x42, 0xFF,     /* lea r8d, [r10 - 1] */
                0x45, 0x89, 0xF9,           /* mov r9d, r15d */
                0x41, 0xC1, 0xE9, 0x02,     /* shr r9d, 2 */
                0x45, 0x39, 0xC8,           /* cmp r8d, r9d */
                0x45, 0x0F, 0x47, 0xC1,     /* cmova r8d, r9d */
                0x44, 0x29, 0xC0,           /* sub eax, r8d */
                0x41, 0xC1, 0xE0, 0x02,     /* shl r8d, 2 */
                0x45, 0x29, 0xC7,           /* sub r15d, r8d */
                0x41, 0x80, 0xC3, 0xFF      /* add r11b, 0xFF */
            };

            (void)next;
            e_modrm_insn(e, in, load, 1, H_R10, 0);
            e_modrm_insn(e, in, store, 1, H_R10, 0);
            e_bytes(e, skip, sizeof(skip));
            b->insn_end[0] = (unsigned short)e->n;
            continue;
        }
        if (in->mem_write && !stored && b->quiet) {
            stored = 1;
            e_env_store_imm(e, cfg->off_quiet, (unsigned int)cfg->quiet_reset);
        }
        switch (in->kind) {
        case K_PASS:
            if (in->fp == XD_FP_X87 && xd_x87_pushes(in)) {
                /* ffree st(7): the register the push takes, empty. The
                 * recompiler never checks the tags, and leaves some in use
                 * that a processor would have emptied; the host's x87 then
                 * overflows on the push and loads the indefinite NaN in
                 * place of the value (NNshi: Fable's assert, the flicker in
                 * PGR and PGR2). For the guest's own code, which never
                 * pushes onto a register in use, it changes nothing. */
                e8(e, 0xDD);
                e8(e, 0xC7);
            }
            e_pass(e, in);
            break;
        case K_NONE:
            break;
        case K_INCDEC: {
            unsigned int h = xd_host_reg[in->opreg];

            if (in->p66) {
                e8(e, 0x66);
            }
            if (h >= 8) {
                e8(e, 0x41);
            }
            e8(e, 0xFF);
            e8(e, 0xC0 | (in->op & 8) | (h & 7));
            break;
        }
        case K_OPREG:
        case K_XCHG_A: {
            unsigned int h = in->opbyte ? in->opreg : xd_host_reg[in->opreg];

            if (in->p66) {
                e8(e, 0x66);
            }
            if (h >= 8) {
                e8(e, 0x41);
            }
            if (in->map) {
                e8(e, 0x0F);
            }
            e8(e, (in->op & 0xF8) | (h & 7));
            e_imm(e, in);
            break;
        }
        case K_DF:
            e_env_store_imm(e, cfg->off_df,
                            in->op == 0xFC ? 1u : 0xFFFFFFFFu);
            break;
        case K_STR:
            if (in->pf3 || in->pf2) {
                e_rep_string(e, in, &bail_at[nbail], &more_at[nmore]);
                bail_insn[nbail++] = (unsigned char)i;
                more_insn[nmore++] = (unsigned char)i;
            } else {
                e_string(e, in);
            }
            break;
        case K_FPCALL:
            /* mov r10, helper; call the thunk */
            e8(e, 0x49);
            e8(e, 0xBA);
            eaddr(e, cfg->fp_helper[in->opreg]);
            if (!e_call_abs(e, cfg->fp_call_thunk)) {
                return 0;
            }
            break;
        case K_FLDCW: {
            /* The new control word against the guest's one in force (the
             * CPU state's: what may change in a block is the rounding
             * alone): one that changes the precision or an exception's
             * mask is not loaded here (XD_FCW_KEPT). The host's has the
             * division by zero masked whatever the guest's says
             * (XD_FCW_ZM). The flags are the guest's around it.
             * movzx r10d, word [m]; mov r9d, [r14 + fpuc]; xor r9d, r10d;
             * test r9d, kept; jnz bail; or r10d, ZM; mov [cw], r10w;
             * fldcw [cw] */
            static const unsigned char ld[2] = { 0x0F, 0xB7 };
            static const unsigned char st[1] = { 0x89 };
            static const unsigned char cmp[] = {
                0x45, 0x31, 0xD1, 0x41, 0xF7, 0xC1
            };
            static const unsigned char zm[] = {
                0x41, 0x83, 0xCA, XD_FCW_ZM
            };

            e_modrm_insn(e, in, ld, 2, H_R10, 0);
            e_flags_save(e);
            e_env_load(e, 9, cfg->off_fpuc);
            e_bytes(e, cmp, sizeof(cmp));
            e32(e, XD_FCW_KEPT);
            e8(e, 0x0F);
            e8(e, 0x85);
            bail_at[nbail] = e->n;
            bail_insn[nbail++] = (unsigned char)i;
            e32(e, 0);
            e_bytes(e, zm, sizeof(zm));
            e_fp_area(e);
            e8(e, 0x66);
            e_r11(e, st, 1, H_R10, (unsigned int)offsetof(XDFpArea, cw));
            e_r11(e, xd_op_x87, 1, 5, (unsigned int)offsetof(XDFpArea, cw));
            e_flags_restore(e);
            break;
        }
        case K_FNSTCW: {
            /* The host's control word, with the guest's own bit for the
             * division by zero (XD_FCW_ZM):
             * fnstcw [cw]; movzx r10d, word [cw]; mov r9d, [r14 + fpuc];
             * or r9d, ~ZM; and r10d, r9d; mov [m], r10w */
            static const unsigned char ld[2] = { 0x0F, 0xB7 };
            static const unsigned char st[1] = { 0x89 };
            static const unsigned char zm[] = {
                0x41, 0x83, 0xC9, 0xFF & ~XD_FCW_ZM, 0x45, 0x21, 0xCA
            };

            e_flags_save(e);
            e_fp_area(e);
            e_r11(e, xd_op_x87, 1, 7, (unsigned int)offsetof(XDFpArea, cw));
            e_r11(e, ld, 2, H_R10, (unsigned int)offsetof(XDFpArea, cw));
            e_env_load(e, 9, cfg->off_fpuc);
            e_bytes(e, zm, sizeof(zm));
            e_flags_restore(e);
            e_modrm_insn(e, in, st, 1, H_R10, 0x66);
            break;
        }
        case K_FWAIT: {
            /* Where the other translator raises a division by zero that
             * the guest has unmasked: one that happened is its to run.
             * fnstsw [cw]; movzx r10d, word [cw]; mov r9d, [r14 + fpuc];
             * not r9d; and r10d, r9d; test r10b, ZE; jnz bail */
            static const unsigned char ld[2] = { 0x0F, 0xB7 };
            static const unsigned char sw[1] = { 0xDD };
            static const unsigned char ze[] = {
                0x41, 0xF7, 0xD1, 0x45, 0x21, 0xCA,
                0x41, 0xF6, 0xC2, XD_FCW_ZM
            };

            if (!cfg->fp_raise) {
                break;
            }
            e_flags_save(e);
            e_fp_area(e);
            e_r11(e, sw, 1, 7, (unsigned int)offsetof(XDFpArea, cw));
            e_r11(e, ld, 2, H_R10, (unsigned int)offsetof(XDFpArea, cw));
            e_env_load(e, 9, cfg->off_fpuc);
            e_bytes(e, ze, sizeof(ze));
            e8(e, 0x0F);
            e8(e, 0x85);
            bail_at[nbail] = e->n;
            bail_insn[nbail++] = (unsigned char)i;
            e32(e, 0);
            e_flags_restore(e);
            break;
        }
        case K_LEA:
            e_lea_ea(e, in, xd_host_reg[in->reg], in->p66);
            break;
        case K_PUSH_R:
            e_push_reg(e, xd_host_reg[in->opreg]);
            break;
        case K_PUSH_I:
            e_push_imm(e, in->imm_len == 1
                          ? (unsigned int)(int)(signed char)in->imm[0]
                          : (unsigned int)in->imm[0] |
                            ((unsigned int)in->imm[1] << 8) |
                            ((unsigned int)in->imm[2] << 16) |
                            ((unsigned int)in->imm[3] << 24));
            break;
        case K_PUSH_E:
            e_load_rm_r10(e, in);
            e_push_reg(e, H_R10);
            break;
        case K_POP_R:
            e_load_top(e, xd_host_reg[in->opreg]);
            if (in->opreg != R_ESP) {
                e_esp_add(e, 4);
            }
            break;
        case K_LEAVE:
            /* mov r8d, [r13 + rbp]; lea r12d, [rbp + 4]; mov ebp, r8d */
            e8(e, 0x45);
            e8(e, 0x8B);
            e8(e, 0x44);
            e8(e, 0x2D);
            e8(e, 0x00);
            e8(e, 0x44);
            e8(e, 0x8D);
            e8(e, 0x65);
            e8(e, 0x04);
            e8(e, 0x44);
            e8(e, 0x89);
            e8(e, 0xC5);
            break;
        case K_JCC:
            e_leave(e, lv, &nlv, &slot, in->target, in->opreg);
            e_leave(e, lv, &nlv, &slot, next, -1);
            break;
        case K_JMP:
            e_leave(e, lv, &nlv, &slot, in->target, -1);
            break;
        case K_CALL:
            e_push_imm(e, next);
            e_leave(e, lv, &nlv, &slot, in->target, -1);
            break;
        case K_JMP_E:
            e_load_rm_r10(e, in);
            if (!e_leave_r10(e)) {
                return 0;
            }
            break;
        case K_CALL_E:
            e_load_rm_r10(e, in);
            e_push_imm(e, next);
            if (!e_leave_r10(e)) {
                return 0;
            }
            break;
        case K_RET: {
            int pop = 4;

            if (in->imm_len == 2) {
                pop += (int)(in->imm[0] | ((unsigned int)in->imm[1] << 8));
            }
            e_load_top(e, H_R10);
            e_esp_add(e, pop);
            if (!e_leave_r10(e)) {
                return 0;
            }
            break;
        }
        default:
            return 0;
        }
        if (i == last_fip) {
            /* The last x87 instruction's address and code segment, as
             * FNSTENV and FNSAVE tell them:
             * mov dword [r14 + fpip], pc; mov r9d, [r14 + CS];
             * mov [r14 + fpcs], r9w */
            e_env_store_imm(e, cfg->off_fpip, in->pc);
            e_env_load(e, 9, cfg->off_seg_sel + SEG_CS * cfg->seg_stride);
            e8(e, 0x66);
            e_env_store(e, 9, cfg->off_fpcs);
        }
        if (i == last_fdp) {
            /* ... and its operand's: lea r9d, [m]; mov [r14 + fpdp], r9d;
             * mov r9d, [r14 + its segment]; mov [r14 + fpds], r9w */
            e_lea_ea(e, in, 9, 0);
            e_env_store(e, 9, cfg->off_fpdp);
            e_env_load(e, 9, cfg->off_seg_sel + in->seg * cfg->seg_stride);
            e8(e, 0x66);
            e_env_store(e, 9, cfg->off_fpds);
        }
        if (i == n - 1 && !ended) {
            e_leave(e, lv, &nlv, &slot, next, -1);
        }
        if (i < n - 1) {
            b->insn_end[i] = (unsigned short)e->n;
        }
    }

    /* Where the jumps out of the block go until they are patched to the
     * next block's code: the guest's state to the CPU state, then the
     * jump every block of the core leaves by */
    for (i = 0; i < nlv; i++) {
        e_patch32(e, lv[i].rel_at);
        if (lv[i].slot >= 0) {
            unsigned int skip;

            stub[lv[i].slot] = e->n;
            b->chain[lv[i].slot] = (int)lv[i].rel_at;
            e_env_store_imm(e, cfg->off_eip, lv[i].pc);
            if (!e_call_abs(e, cfg->spill)) {
                return 0;
            }
            /* This way out is not to one of the translator's blocks. Now
             * and then is fine; XD_LEAVES times, the block is better left
             * to the other translator, with the blocks around it:
             * sub dword [rip + count], 1; jnz over; left(env, tb, slot) */
            e8(e, 0x83);
            e8(e, 0x2D);
            count_fix[lv[i].slot] = e->n;
            e32(e, 0);
            e8(e, 0x01);
            e8(e, 0x75);
            skip = e->n;
            e8(e, 0);
            if (b->use_budget) {
                e_budget_publish(e);
            }
            /* Registers/flags are already materialized by spill.
             * Third ABI argument: SysV EDX, Windows R8D. Cold path only. */
            if (cfg->win64) {
                e8(e, 0x41); e8(e, 0xB8);
            } else {
                e8(e, 0xBA);
            }
            e32(e, (unsigned int)lv[i].slot);
            e_call_env_tb(e, cfg->left);
            if (b->use_budget) {
                e_budget_reload(e);
            }
            if (e->n - skip - 1 > 127) {
                return 0;
            }
            e->p[skip] = (unsigned char)(e->n - skip - 1);
            e8(e, 0xE9);
            b->jmp_insn[lv[i].slot] = (int)e->n;
            e32(e, 0);
            b->jmp_reset[lv[i].slot] = (int)e->n;
            e_exit_value(e, (unsigned int)lv[i].slot);
            if (!e_jmp_abs(e, cfg->tb_ret)) {
                return 0;
            }
        } else {
            /* mov r10d, pc */
            e8(e, 0x41);
            e8(e, 0xBA);
            e32(e, lv[i].pc);
            if (!e_leave_r10(e)) {
                return 0;
            }
        }
    }
    /* An instruction that is not run here after all: the instructions
     * from it on back on the budget, the guest's state stored, and the
     * caller runs it another way */
    for (i = 0; i < nbail; i++) {
        e_patch32(e, bail_at[i]);
        e_flags_restore(e);
        if (b->use_budget) {
            /* lea r15d, [r15 + the instructions not run] */
            e8(e, 0x45);
            e8(e, 0x8D);
            e8(e, 0x7F);
            e8(e, (unsigned int)(n - bail_insn[i]));
        }
        e_env_store_imm(e, cfg->off_eip, ins[bail_insn[i]].pc);
        if (!e_call_abs(e, cfg->spill)) {
            return 0;
        }
        if (b->use_budget) {
            e_budget_publish(e);
        }
        e_call_env_tb(e, cfg->bail);
    }
    /* REP MOVS, REP STOS with iterations left that the budget does not
     * pay for now: back at the instruction with RF set, as the other
     * translator leaves between iterations, and its block of that goes
     * on (the lookup's: no block of the translator's is entered so) */
    for (i = 0; i < nmore; i++) {
        e_patch32(e, more_at[i]);
        /* or dword [r14 + eflags], RF: before the guest's flags are the
         * host's again, which the spill stores */
        e8(e, 0x41);
        e8(e, 0x81);
        e_env(e, 1, cfg->off_eflags);
        e32(e, 0x10000);
        e_flags_restore(e);
        if (b->use_budget) {
            e8(e, 0x45);
            e8(e, 0x8D);
            e8(e, 0x7F);
            e8(e, (unsigned int)(n - more_insn[i]));
        }
        e_env_store_imm(e, cfg->off_eip, ins[more_insn[i]].pc);
        if (!e_call_abs(e, cfg->spill)) {
            return 0;
        }
        if (b->use_budget) {
            e_budget_publish(e);
        }
        e_call_env_tb(e, cfg->lookup);
        if (b->use_budget) {
            e_budget_reload(e);
        }
        e8(e, 0xFF);
        e8(e, 0xE0);
    }
    if (has_fp) {
        /* The floating-point state from the CPU state (the thunk keeps
         * the registers and the flags put aside): call load; jnz back.
         * Or it may not be the host's now: the block leaves before its
         * first instruction, which the caller runs another way. */
        unsigned int d;

        e_patch32(e, fix_fp);
        if (!e_call_abs(e, cfg->fp_fill_thunk)) {
            return 0;
        }
        e8(e, 0x0F);
        e8(e, 0x85);
        d = fp_back - (e->n + 4);
        e32(e, d);
        if (b->use_budget) {
            /* add r15d, n */
            e8(e, 0x41);
            e8(e, 0x81);
            e8(e, 0xC7);
            e32(e, (unsigned int)n);
        }
        e_flags_restore(e);
        e_env_store_imm(e, cfg->off_eip, b->pc);
        if (!e_call_abs(e, cfg->spill)) {
            return 0;
        }
        if (b->use_budget) {
            e_budget_publish(e);
        }
        e_call_env_tb(e, cfg->bail);
    }
    b->insn_end[n - 1] = (unsigned short)e->n;

    /* Leaving before the first instruction: the budget back as it was
     * (not after the quiet count's check, which comes after its store) */
    if (nfb || fix_quiet) {
        for (i = 0; i < nfb; i++) {
            e_patch32(e, fix_budget[i]);
        }
        if (nfb) {
            /* add r15d, n */
            e8(e, 0x41);
            e8(e, 0x81);
            e8(e, 0xC7);
            e32(e, (unsigned int)n);
        }
        if (fix_quiet) {
            e_patch32(e, fix_quiet);
        }
        e_flags_restore(e);
        e_env_store_imm(e, cfg->off_eip, b->pc);
        if (!e_call_abs(e, cfg->spill)) {
            return 0;
        }
        e_exit_value(e, 3);
        if (!e_jmp_abs(e, cfg->tb_ret)) {
            return 0;
        }
    }
    if (b->pc_guard) {
        e_patch32(e, fix_moved);
        if (b->use_budget) {
            e_budget_publish(e);
        }
        e_call_env(e, cfg->moved);
        /* (not reached) */
        e_exit_value(e, 3);
        if (!e_jmp_abs(e, cfg->tb_ret)) {
            return 0;
        }
    }
    /* the counts of the ways out, then of the computed jumps' */
    for (i = 0; i < 2; i++) {
        if (count_fix[i]) {
            /* (the rel32 is followed by the instruction's immediate) */
            unsigned int d = e->n - count_fix[i] - 5;

            e->p[count_fix[i]] = (unsigned char)d;
            e->p[count_fix[i] + 1] = (unsigned char)(d >> 8);
        }
        e32(e, XD_LEAVES);
    }
    for (i = 0; i < e->ncount; i++) {
        unsigned int d = e->n - e->count_at[i] - 4 - e->count_after[i];

        e->p[e->count_at[i]] = (unsigned char)d;
        e->p[e->count_at[i] + 1] = (unsigned char)(d >> 8);
    }
    e32(e, XD_LEAVES);
    e32(e, 0);
    e32(e, 0);
    e16(e, b->chain[0] > 0 ? (unsigned int)b->chain[0] : 0);
    e16(e, b->chain[1] > 0 ? (unsigned int)b->chain[1] : 0);
    e16(e, stub[0]);
    e16(e, stub[1]);
    e32(e, b->pc);
    b->out_len = e->n;
    return n;
}
