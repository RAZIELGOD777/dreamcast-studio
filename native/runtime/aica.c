/* Dreamcast Studio native runtime: the AICA's ARM7 and its registers (no sound output yet). MIT licence.
 * Written from the ARM architecture reference and public AICA register notes; no emulator code used.
 *
 * Every Katana game loads a sound driver into AICA RAM and releases the ARM7 from reset. The SH-4
 * then talks to the driver through command queues in AICA RAM and interrupts in both directions, so
 * the boot cannot get far without the driver running. Here:
 *   - an ARM7DI interpreter (ARM state, banked modes, FIQ/IRQ/SWI/undefined exceptions);
 *   - the AICA register block: ARM reset, interrupts to the ARM (FIQ, with a level register) and
 *     to the SH-4 (Holly's external interrupt bit 1), timers A/B/C on the 44.1 kHz sample clock;
 *   - time: the ARM runs at about 22.6 MHz of SH-4 virtual time and catches up whenever the SH-4
 *     touches AICA RAM or registers, and at every hardware event.
 * The 64 voices and the DSP (M4) will hang off the same sample clock. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "sh4rt.h"
#include "rt.h"
#include "m1.h"
#include "aica.h"

uint8_t *g_aram;                      /* 2 MB sound RAM, shared with hw.c */
static uint8_t regs[0x8000];          /* AICA register block (channels, common, DSP) */
static FILE *alog;                    /* M1_AICALOG / M1_ARMBP: aica.txt */
static long alog_left = 20000;
static uint32_t armbp = 0xFFFFFFFFu;

#define SH4_PER_ARM_NUM 200           /* SH-4 200 MHz : ARM 22.5792 MHz */
#define SH4_PER_ARM_DEN 22.5792
#define ARM_PER_SAMPLE 512            /* 22.5792 MHz / 44100 Hz */

/* ---- register helpers ------------------------------------------------------------------------- */
static inline uint32_t R16(uint32_t off) { return regs[off] | (regs[off + 1] << 8); }
static inline void W16(uint32_t off, uint32_t v) { regs[off] = (uint8_t)v; regs[off + 1] = (uint8_t)(v >> 8); }

/* common registers (offsets in the AICA block) */
#define TIMA 0x2890
#define TIMB 0x2894
#define TIMC 0x2898
#define SCIEB 0x289C
#define SCIPD 0x28A0
#define SCIRE 0x28A4
#define SCILV0 0x28A8
#define SCILV1 0x28AC
#define SCILV2 0x28B0
#define MCIEB 0x28B4
#define MCIPD 0x28B8
#define MCIRE 0x28BC
#define ARMRST 0x2C00
#define INTREQ 0x2D00
#define INTCLR 0x2D04

/* ---- the ARM7 ------------------------------------------------------------------------------- */
enum { M_USR = 0x10, M_FIQ = 0x11, M_IRQ = 0x12, M_SVC = 0x13, M_ABT = 0x17, M_UND = 0x1B, M_SYS = 0x1F };
#define F_N 0x80000000u
#define F_Z 0x40000000u
#define F_C 0x20000000u
#define F_V 0x10000000u
#define F_I 0x80u
#define F_F 0x40u

typedef struct {
    uint32_t r[16];
    uint32_t cpsr;
    uint32_t spsr;                   /* of the current mode */
    uint32_t usr8_14[7], fiq8_14[7]; /* r8-r14 outside FIQ / in FIQ */
    uint32_t bank13[6], bank14[6], bankspsr[6];   /* usr/sys, svc, abt, und, irq, (fiq unused) */
    int fiq_line;
    uint64_t cycles;                 /* ARM cycles run */
    unsigned long long instrs, fiqs, swis, undefs;
} ARM;
static ARM arm;
static int arm_reset = 1;
static uint64_t sh4_synced;          /* SH-4 cycles the AICA has caught up to */
static double arm_debt;              /* ARM cycles owed */
static uint32_t sample_acc;
static uint64_t samples;
static unsigned tim_div[3];
static unsigned long sh4_irqs, arm_cmds;

static int bank_of(uint32_t mode) {
    switch (mode) {
    case M_SVC: return 1;
    case M_ABT: return 2;
    case M_UND: return 3;
    case M_IRQ: return 4;
    case M_FIQ: return 5;
    default: return 0;
    }
}

static void set_mode(uint32_t newcpsr) {
    uint32_t om = arm.cpsr & 0x1F, nm = newcpsr & 0x1F;
    if (om != nm) {
        int ob = bank_of(om), nb = bank_of(nm);
        arm.bank13[ob] = arm.r[13]; arm.bank14[ob] = arm.r[14]; arm.bankspsr[ob] = arm.spsr;
        if (om == M_FIQ) { memcpy(arm.fiq8_14, &arm.r[8], 7 * 4); memcpy(&arm.r[8], arm.usr8_14, 7 * 4); }
        else memcpy(arm.usr8_14, &arm.r[8], 7 * 4);
        if (nm == M_FIQ) { memcpy(arm.usr8_14, &arm.r[8], 7 * 4); memcpy(&arm.r[8], arm.fiq8_14, 7 * 4); }
        else { arm.r[13] = arm.bank13[nb]; arm.r[14] = arm.bank14[nb]; }
        if (nm == M_FIQ) { /* r13/r14 came with fiq8_14 */ }
        arm.spsr = arm.bankspsr[nb];
    }
    arm.cpsr = newcpsr;
}

static void arm_do_reset(void) {
    memset(&arm, 0, sizeof arm);
    arm.cpsr = M_SVC | F_I | F_F;
}

/* memory as the ARM sees it */
static uint32_t aica_reg_read(uint32_t off, int from_arm);
static void aica_reg_write(uint32_t off, uint32_t v, int size, int from_arm);

static inline uint32_t arm_rd32(uint32_t a) {
    a &= 0x00FFFFFFu;
    if (a < 0x800000u) { a &= 0x1FFFFC; return g_aram[a] | g_aram[a + 1] << 8 | g_aram[a + 2] << 16 | (uint32_t)g_aram[a + 3] << 24; }
    if (a < 0x810000u) return aica_reg_read(a & 0x7FFC, 1);
    return 0;
}
static inline uint32_t arm_rd8(uint32_t a) {
    a &= 0x00FFFFFFu;
    if (a < 0x800000u) return g_aram[a & 0x1FFFFF];
    if (a < 0x810000u) return (aica_reg_read(a & 0x7FFC, 1) >> ((a & 3) * 8)) & 0xFF;
    return 0;
}
static inline uint32_t arm_rd16(uint32_t a) {
    a &= 0x00FFFFFEu;
    if (a < 0x800000u) { a &= 0x1FFFFE; return g_aram[a] | g_aram[a + 1] << 8; }
    if (a < 0x810000u) return (aica_reg_read(a & 0x7FFC, 1) >> ((a & 2) * 8)) & 0xFFFF;
    return 0;
}
static inline void arm_wr32(uint32_t a, uint32_t v) {
    a &= 0x00FFFFFFu;
    if (a < 0x800000u) { a &= 0x1FFFFC; g_aram[a] = (uint8_t)v; g_aram[a + 1] = (uint8_t)(v >> 8); g_aram[a + 2] = (uint8_t)(v >> 16); g_aram[a + 3] = (uint8_t)(v >> 24); return; }
    if (a < 0x810000u) aica_reg_write(a & 0x7FFC, v, 4, 1);
}
static inline void arm_wr8(uint32_t a, uint32_t v) {
    a &= 0x00FFFFFFu;
    if (a < 0x800000u) { g_aram[a & 0x1FFFFF] = (uint8_t)v; return; }
    if (a < 0x810000u) aica_reg_write(a & 0x7FFF, v & 0xFF, 1, 1);
}
static inline void arm_wr16(uint32_t a, uint32_t v) {
    a &= 0x00FFFFFEu;
    if (a < 0x800000u) { a &= 0x1FFFFE; g_aram[a] = (uint8_t)v; g_aram[a + 1] = (uint8_t)(v >> 8); return; }
    if (a < 0x810000u) aica_reg_write(a & 0x7FFE, v & 0xFFFF, 2, 1);
}

static inline int cond_ok(uint32_t c) {
    uint32_t f = arm.cpsr;
    int n = !!(f & F_N), z = !!(f & F_Z), cy = !!(f & F_C), v = !!(f & F_V);
    switch (c) {
    case 0x0: return z;
    case 0x1: return !z;
    case 0x2: return cy;
    case 0x3: return !cy;
    case 0x4: return n;
    case 0x5: return !n;
    case 0x6: return v;
    case 0x7: return !v;
    case 0x8: return cy && !z;
    case 0x9: return !cy || z;
    case 0xA: return n == v;
    case 0xB: return n != v;
    case 0xC: return !z && n == v;
    case 0xD: return z || n != v;
    case 0xE: return 1;
    default: return 0;
    }
}

/* register value as an operand: r15 reads as the instruction's address + 8 (+12 for register shifts) */
static uint32_t pc_now;
static inline uint32_t rv(int n) { return n == 15 ? pc_now + 8 : arm.r[n]; }

/* barrel shifter: returns the operand and the shifter carry */
static uint32_t shifted(uint32_t op, int *carry) {
    uint32_t rm = op & 15, type = (op >> 5) & 3, amt, v;
    int c = !!(arm.cpsr & F_C);
    if (op & 0x10) {                                 /* shift by register */
        amt = arm.r[(op >> 8) & 15] & 0xFF;
        v = rm == 15 ? pc_now + 12 : arm.r[rm];
        if (amt == 0) { *carry = c; return v; }
        switch (type) {
        case 0: if (amt < 32) { *carry = (v >> (32 - amt)) & 1; return v << amt; }
                *carry = amt == 32 ? (v & 1) : 0; return 0;
        case 1: if (amt < 32) { *carry = (v >> (amt - 1)) & 1; return v >> amt; }
                *carry = amt == 32 ? (v >> 31) : 0; return 0;
        case 2: if (amt < 32) { *carry = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt); }
                *carry = v >> 31; return (v >> 31) ? 0xFFFFFFFFu : 0;
        default: amt &= 31; if (amt == 0) { *carry = v >> 31; return v; }
                 *carry = (v >> (amt - 1)) & 1; return (v >> amt) | (v << (32 - amt));
        }
    }
    amt = (op >> 7) & 31;
    v = rv((int)rm);
    switch (type) {
    case 0: if (amt == 0) { *carry = c; return v; } *carry = (v >> (32 - amt)) & 1; return v << amt;
    case 1: if (amt == 0) { *carry = v >> 31; return 0; } *carry = (v >> (amt - 1)) & 1; return v >> amt;
    case 2: if (amt == 0) { *carry = v >> 31; return (v >> 31) ? 0xFFFFFFFFu : 0; }
            *carry = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt);
    default:
        if (amt == 0) { *carry = v & 1; return ((uint32_t)c << 31) | (v >> 1); }       /* RRX */
        *carry = (v >> (amt - 1)) & 1; return (v >> amt) | (v << (32 - amt));
    }
}

static inline void set_nz(uint32_t v) {
    arm.cpsr = (arm.cpsr & ~(F_N | F_Z)) | (v & F_N) | (v ? 0 : F_Z);
}

static void exception(uint32_t mode, uint32_t vec, uint32_t lr, int also_f) {
    uint32_t old = arm.cpsr;
    set_mode((old & ~0x1Fu) | mode | F_I | (also_f ? F_F : 0));
    arm.spsr = old;
    arm.r[14] = lr;
    arm.r[15] = vec;
}

static void data_proc(uint32_t op) {
    int carry = !!(arm.cpsr & F_C);
    uint32_t b;
    if (op & 0x02000000u) {
        uint32_t rot = ((op >> 8) & 15) * 2, imm = op & 0xFF;
        b = rot ? (imm >> rot) | (imm << (32 - rot)) : imm;
        if (rot) carry = b >> 31;
    } else b = shifted(op, &carry);
    uint32_t opc = (op >> 21) & 15, s = (op >> 20) & 1, rn = (op >> 16) & 15, rd = (op >> 12) & 15;
    uint32_t a = (!(op & 0x02000000u) && (op & 0x10) && rn == 15) ? pc_now + 12 : rv((int)rn);
    uint32_t res = 0;
    uint64_t wide;
    int write = 1, logical = 0, cf = carry, vf = !!(arm.cpsr & F_V);
    int cin = !!(arm.cpsr & F_C);
    switch (opc) {
    case 0x0: res = a & b; logical = 1; break;                         /* AND */
    case 0x1: res = a ^ b; logical = 1; break;                         /* EOR */
    case 0x2: res = a - b; cf = a >= b; vf = ((a ^ b) & (a ^ res)) >> 31; break;   /* SUB */
    case 0x3: res = b - a; cf = b >= a; vf = ((b ^ a) & (b ^ res)) >> 31; break;   /* RSB */
    case 0x4: wide = (uint64_t)a + b; res = (uint32_t)wide; cf = (int)(wide >> 32); vf = (~(a ^ b) & (a ^ res)) >> 31; break;
    case 0x5: wide = (uint64_t)a + b + cin; res = (uint32_t)wide; cf = (int)(wide >> 32); vf = (~(a ^ b) & (a ^ res)) >> 31; break;
    case 0x6: wide = (uint64_t)a - b - !cin; res = (uint32_t)wide; cf = !(wide >> 32 & 1); vf = ((a ^ b) & (a ^ res)) >> 31; break;
    case 0x7: wide = (uint64_t)b - a - !cin; res = (uint32_t)wide; cf = !(wide >> 32 & 1); vf = ((b ^ a) & (b ^ res)) >> 31; break;
    case 0x8: res = a & b; logical = 1; write = 0; break;              /* TST */
    case 0x9: res = a ^ b; logical = 1; write = 0; break;              /* TEQ */
    case 0xA: res = a - b; cf = a >= b; vf = ((a ^ b) & (a ^ res)) >> 31; write = 0; break;   /* CMP */
    case 0xB: wide = (uint64_t)a + b; res = (uint32_t)wide; cf = (int)(wide >> 32); vf = (~(a ^ b) & (a ^ res)) >> 31; write = 0; break;
    case 0xC: res = a | b; logical = 1; break;                         /* ORR */
    case 0xD: res = b; logical = 1; break;                             /* MOV */
    case 0xE: res = a & ~b; logical = 1; break;                        /* BIC */
    default:  res = ~b; logical = 1; break;                            /* MVN */
    }
    if (s) {
        if (rd == 15 && write) {                                        /* MOVS pc, lr etc: return from exception */
            uint32_t sp = arm.spsr;
            arm.r[15] = res & ~3u;
            set_mode(sp);
            return;
        }
        set_nz(res);
        arm.cpsr = (arm.cpsr & ~F_C) | (cf ? F_C : 0);
        if (!logical) arm.cpsr = (arm.cpsr & ~F_V) | (vf ? F_V : 0);
    }
    if (write) {
        if (rd == 15) arm.r[15] = res & ~3u;
        else arm.r[rd] = res;
    }
}

static void psr_transfer(uint32_t op) {
    int spsr = (op >> 22) & 1;
    if (!(op & 0x00200000u)) {                                          /* MRS */
        arm.r[(op >> 12) & 15] = spsr ? arm.spsr : arm.cpsr;
        return;
    }
    uint32_t v;                                                         /* MSR */
    if (op & 0x02000000u) { uint32_t rot = ((op >> 8) & 15) * 2, imm = op & 0xFF; v = rot ? (imm >> rot) | (imm << (32 - rot)) : imm; }
    else v = arm.r[op & 15];
    uint32_t mask = 0;
    if (op & (1u << 19)) mask |= 0xFF000000u;
    if (op & (1u << 16)) mask |= 0x000000FFu;
    if (op & (1u << 17)) mask |= 0x0000FF00u;
    if (op & (1u << 18)) mask |= 0x00FF0000u;
    if ((arm.cpsr & 0x1F) == M_USR) mask &= 0xFF000000u;
    if (spsr) arm.spsr = (arm.spsr & ~mask) | (v & mask);
    else set_mode((arm.cpsr & ~mask) | (v & mask) | 0x10);
}

static void single_transfer(uint32_t op) {
    uint32_t rn = (op >> 16) & 15, rd = (op >> 12) & 15, off;
    if (op & 0x02000000u) { int cy; off = shifted(op & ~0x10u, &cy); }
    else off = op & 0xFFF;
    int up = (op >> 23) & 1, pre = (op >> 24) & 1, byte = (op >> 22) & 1, wb = (op >> 21) & 1, load = (op >> 20) & 1;
    uint32_t base = rv((int)rn), addr = pre ? (up ? base + off : base - off) : base;
    uint32_t v = 0;
    if (load) {
        if (byte) v = arm_rd8(addr);
        else { v = arm_rd32(addr); uint32_t rot = (addr & 3) * 8; if (rot) v = (v >> rot) | (v << (32 - rot)); }
    } else {
        uint32_t sv = rd == 15 ? pc_now + 12 : arm.r[rd];
        if (byte) arm_wr8(addr, sv); else arm_wr32(addr, sv);
    }
    if (!pre) { addr = up ? base + off : base - off; arm.r[rn] = addr; }
    else if (wb) arm.r[rn] = addr;
    if (load) { if (rd == 15) arm.r[15] = v & ~3u; else arm.r[rd] = v; }
    arm.cycles += 2;
}

static void half_transfer(uint32_t op) {
    uint32_t rn = (op >> 16) & 15, rd = (op >> 12) & 15, sh = (op >> 5) & 3;
    uint32_t off = (op & 0x00400000u) ? (((op >> 4) & 0xF0) | (op & 15)) : arm.r[op & 15];
    int up = (op >> 23) & 1, pre = (op >> 24) & 1, wb = (op >> 21) & 1, load = (op >> 20) & 1;
    uint32_t base = rv((int)rn), addr = pre ? (up ? base + off : base - off) : base;
    uint32_t v = 0;
    if (load) {
        if (sh == 1) v = arm_rd16(addr);
        else if (sh == 2) v = (uint32_t)(int32_t)(int8_t)arm_rd8(addr);
        else v = (uint32_t)(int32_t)(int16_t)arm_rd16(addr);
    } else arm_wr16(addr, rd == 15 ? pc_now + 12 : arm.r[rd]);
    if (!pre) arm.r[rn] = up ? base + off : base - off;
    else if (wb) arm.r[rn] = addr;
    if (load) { if (rd == 15) arm.r[15] = v & ~3u; else arm.r[rd] = v; }
    arm.cycles += 2;
}

static void block_transfer(uint32_t op) {
    uint32_t rn = (op >> 16) & 15, list = op & 0xFFFF;
    int up = (op >> 23) & 1, pre = (op >> 24) & 1, psr = (op >> 22) & 1, wb = (op >> 21) & 1, load = (op >> 20) & 1;
    int n = __builtin_popcount(list);
    uint32_t base = arm.r[rn], start;
    if (up) start = pre ? base + 4 : base;
    else start = pre ? base - 4 * n : base - 4 * n + 4;
    uint32_t end = up ? base + 4 * n : base - 4 * n;
    int user = psr && !(load && (list & 0x8000));                       /* ^ without pc: user registers */
    uint32_t mode = arm.cpsr;
    if (user) set_mode((arm.cpsr & ~0x1Fu) | M_USR);
    uint32_t a = start;
    if (load && wb) arm.r[rn] = end;
    for (int i = 0; i < 16; i++) {
        if (!(list & (1u << i))) continue;
        if (load) {
            uint32_t v = arm_rd32(a);
            if (i == 15) arm.r[15] = v & ~3u; else arm.r[i] = v;
        } else arm_wr32(a, i == 15 ? pc_now + 12 : arm.r[i]);
        a += 4;
    }
    if (!load && wb) arm.r[rn] = end;
    if (user) set_mode(mode);
    if (psr && load && (list & 0x8000)) set_mode(arm.spsr);
    arm.cycles += n;
}

static void multiply(uint32_t op) {
    uint32_t rd = (op >> 16) & 15, rn = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
    int s = (op >> 20) & 1;
    if (!(op & 0x00800000u)) {                                          /* MUL / MLA */
        uint32_t v = arm.r[rm] * arm.r[rs];
        if (op & 0x00200000u) v += arm.r[rn];
        arm.r[rd] = v;
        if (s) set_nz(v);
    } else {                                                            /* UMULL/UMLAL/SMULL/SMLAL */
        uint64_t v;
        if (op & 0x00400000u) v = (uint64_t)((int64_t)(int32_t)arm.r[rm] * (int32_t)arm.r[rs]);
        else v = (uint64_t)arm.r[rm] * arm.r[rs];
        if (op & 0x00200000u) v += ((uint64_t)arm.r[rd] << 32) | arm.r[rn];
        arm.r[rn] = (uint32_t)v; arm.r[rd] = (uint32_t)(v >> 32);
        if (s) arm.cpsr = (arm.cpsr & ~(F_N | F_Z)) | ((uint32_t)(v >> 32) & F_N) | (v ? 0 : F_Z);
    }
    arm.cycles += 3;
}

static void arm_step(void) {
    if (arm.fiq_line && !(arm.cpsr & F_F)) {
        arm.fiqs++;
        exception(M_FIQ, 0x1C, arm.r[15] + 4, 1);
    }
    uint32_t pc = arm.r[15];
    if (pc == armbp && alog && alog_left > 0) {
        alog_left--;
        fprintf(alog, "%llu ARM at %06X: r0 %08X r1 %08X r2 %08X r3 %08X r4 %08X r5 %08X r10 %08X lr %08X\n",
                (unsigned long long)samples, pc, arm.r[0], arm.r[1], arm.r[2], arm.r[3], arm.r[4], arm.r[5], arm.r[10], arm.r[14]);
    }
    uint32_t op = arm_rd32(pc);
    pc_now = pc;
    arm.r[15] = pc + 4;
    arm.instrs++;
    arm.cycles++;
    if (!cond_ok(op >> 28)) return;
    switch ((op >> 25) & 7) {
    case 0:
        if ((op & 0x0FFFFFF0u) == 0x012FFF10u) { arm.r[15] = arm.r[op & 15] & ~3u; return; }   /* BX (no Thumb) */
        if ((op & 0x0FC000F0u) == 0x00000090u || (op & 0x0F8000F0u) == 0x00800090u) { multiply(op); return; }
        if ((op & 0x0FB00FF0u) == 0x01000090u) {                                           /* SWP / SWPB */
            uint32_t a = arm.r[(op >> 16) & 15], v;
            if (op & 0x00400000u) { v = arm_rd8(a); arm_wr8(a, arm.r[op & 15]); }
            else { v = arm_rd32(a); arm_wr32(a, arm.r[op & 15]); }
            arm.r[(op >> 12) & 15] = v;
            return;
        }
        if ((op & 0x90) == 0x90 && (op & 0x60)) { half_transfer(op); return; }
        if ((op & 0x01900000u) == 0x01000000u) { psr_transfer(op); return; }
        data_proc(op);
        return;
    case 1:
        if ((op & 0x01900000u) == 0x01000000u) { if (op & 0x00200000u) psr_transfer(op); return; }
        data_proc(op);
        return;
    case 2: single_transfer(op); return;
    case 3:
        if (op & 0x10) { arm.undefs++; exception(M_UND, 0x04, pc + 4, 0); return; }
        single_transfer(op);
        return;
    case 4: block_transfer(op); return;
    case 5: {
        int32_t off = (int32_t)(op << 8) >> 6;
        if (op & 0x01000000u) arm.r[14] = pc + 4;
        arm.r[15] = pc + 8 + (uint32_t)off;
        arm.cycles += 2;
        return;
    }
    case 6: return;                                                     /* coprocessor transfers: none */
    default:
        if ((op & 0x0F000000u) == 0x0F000000u) { arm.swis++; exception(M_SVC, 0x08, pc + 4, 0); return; }
        return;                                                         /* coprocessor operations: none */
    }
}

/* ---- interrupts --------------------------------------------------------------------------------- */
static void update_arm_irq(void) {
    uint32_t pend = R16(SCIPD) & R16(SCIEB) & 0x7FF;
    arm.fiq_line = 0;
    if (!pend) return;
    for (int i = 0; i < 11; i++) {
        if (!(pend & (1u << i))) continue;
        int b = i > 7 ? 7 : i;
        uint32_t lvl = ((R16(SCILV0) >> b) & 1) | (((R16(SCILV1) >> b) & 1) << 1) | (((R16(SCILV2) >> b) & 1) << 2);
        W16(INTREQ, lvl);
        arm.fiq_line = 1;
        return;
    }
}

static void update_sh4_irq(void) {
    uint32_t ext = hw_get(0x005F6904);
    int on = (R16(MCIPD) & R16(MCIEB) & 0x7FF) != 0;
    if (on && !(ext & 2)) sh4_irqs++;
    hw_set(0x005F6904, on ? (ext | 2) : (ext & ~2u));
    if (on) g_next_event = 0;                           /* let the SH-4 look at it soon */
}

static void aica_raise(uint32_t bits) {
    W16(SCIPD, R16(SCIPD) | bits);
    W16(MCIPD, R16(MCIPD) | bits);
    update_arm_irq();
    update_sh4_irq();
}

/* ---- voices: only where each one is playing (the position and loop flags drivers watch) ---- */
#define ARMRST_ 0
#define MSLC 0x280C
#define MONEG 0x2810
#define MONCA 0x2814
typedef struct { int on; uint64_t pos; uint32_t step; int looped; int eg; int sgc; } Voice;   /* pos: 10-bit fraction */
static Voice voice[64];
static unsigned long keyons;

static void voice_pitch(int ch) {
    uint32_t r = R16(ch * 0x80 + 0x18);
    int oct = (int)((r >> 11) & 15); if (oct & 8) oct -= 16;
    uint32_t fns = r & 0x3FF;
    uint32_t step = 1024 + fns;                        /* 1.0 at 1024 */
    voice[ch].step = oct >= 0 ? step << oct : step >> -oct;
}

static void key_on_off(void) {
    for (int ch = 0; ch < 64; ch++) {
        uint32_t r0 = R16(ch * 0x80);
        int want = (r0 >> 14) & 1;
        Voice *v = &voice[ch];
        if (want && !v->on) {
            v->on = 1; v->pos = 0; v->looped = 0; v->eg = 0; v->sgc = 0;
            voice_pitch(ch);
            keyons++;
            if (alog && alog_left-- > 0)
                fprintf(alog, "%llu key on  ch %d: SA %06X fmt %u loop %d LSA %04X LEA %04X pitch %04X step %u\n",
                        (unsigned long long)samples, ch, ((r0 & 0x7F) << 16) | R16(ch * 0x80 + 4), (r0 >> 7) & 3,
                        !!(r0 & 0x200), R16(ch * 0x80 + 8), R16(ch * 0x80 + 12), R16(ch * 0x80 + 0x18), v->step);
        } else if (!want && v->on) {
            v->on = 0; v->sgc = 3; v->eg = 0x1FFF;
            if (alog && alog_left-- > 0)
                fprintf(alog, "%llu key off ch %d at %u\n", (unsigned long long)samples, ch, (unsigned)(v->pos >> 10));
        }
    }
}

static void voices_tick(void) {
    for (int ch = 0; ch < 64; ch++) {
        Voice *v = &voice[ch];
        if (!v->on) continue;
        uint32_t base = ch * 0x80, r0 = R16(base);
        uint32_t lsa = R16(base + 0x08), lea = R16(base + 0x0C);
        v->pos += v->step;
        if ((v->pos >> 10) >= lea && lea) {
            v->looped = 1;
            if (r0 & 0x200) {                            /* LPCTL: loop */
                uint32_t len = lea > lsa ? lea - lsa : 1;
                v->pos = ((uint64_t)(lsa + ((v->pos >> 10) - lea) % len) << 10) | (v->pos & 0x3FF);
            } else {
                v->on = 0; v->sgc = 3; v->eg = 0x1FFF; v->pos = (uint64_t)lea << 10;
                if (alog && alog_left-- > 0) fprintf(alog, "%llu ch %d reached its end\n", (unsigned long long)samples, ch);
            }
        }
    }
}

/* one 44.1 kHz sample: timers (each counts at 44.1 kHz >> prescale, interrupt on overflow) */
static void sample_tick(void) {
    samples++;
    voices_tick();
    static const uint32_t tim[3] = {TIMA, TIMB, TIMC};
    for (int t = 0; t < 3; t++) {
        uint32_t v = R16(tim[t]), pre = (v >> 8) & 7;
        if (++tim_div[t] < (1u << pre)) continue;
        tim_div[t] = 0;
        uint32_t cnt = ((v & 0xFF) + 1) & 0xFF;
        W16(tim[t], (v & 0xFF00) | cnt);
        if (cnt == 0) aica_raise(1u << (6 + t));
    }
}

/* ---- register block ------------------------------------------------------------------------------ */
static uint32_t aica_reg_read(uint32_t off, int from_arm) {
    (void)from_arm;
    off &= 0x7FFC;
    switch (off) {
    case INTREQ: return R16(INTREQ);
    case MONEG: {                                       /* LP, SGC, EG of the channel MSLC selects */
        Voice *v = &voice[(R16(MSLC) >> 8) & 63];
        uint32_t r = (v->looped ? 0x8000u : 0) | ((uint32_t)v->sgc << 13) | (v->eg & 0x1FFF);
        v->looped = 0;                                  /* LP clears when read */
        return r;
    }
    case MONCA: return (uint32_t)(voice[(R16(MSLC) >> 8) & 63].pos >> 10) & 0xFFFF;
    default: return R16(off);
    }
}

static void aica_reg_write(uint32_t off, uint32_t v, int size, int from_arm) {
    off &= 0x7FFF;
    if (alog && alog_left > 0 && ((off < 0x2000 && (off & 0x7F) < 2) || (off >= 0x2800 && off < 0x2E00 && off != MSLC))) {
        alog_left--;
        fprintf(alog, "%llu %s W%d %04X = %04X%s\n", (unsigned long long)samples, from_arm ? "ARM" : "SH4", size * 8, off, v,
                off < 0x2000 ? (off & 1 ? " (channel, high byte)" : " (channel)") : "");
    }
    if (size == 1) {                                    /* byte writes go into the 16-bit register */
        uint32_t w = off & ~3u, sh = (off & 1) * 8;
        if (off & 2) return;
        v = (R16(w) & ~(0xFFu << sh)) | ((v & 0xFF) << sh);
        off = w;
    }
    off &= 0x7FFC;
    v &= 0xFFFF;
    switch (off) {
    case SCIPD:                                         /* only bit 5 can be set by hand: SH-4 -> ARM */
        if (v & 0x20) { W16(SCIPD, R16(SCIPD) | 0x20); arm_cmds++; }
        update_arm_irq();
        return;
    case SCIRE: W16(SCIPD, R16(SCIPD) & ~v); update_arm_irq(); return;
    case MCIPD:                                         /* bit 5: ARM -> SH-4 */
        if (v & 0x20) W16(MCIPD, R16(MCIPD) | 0x20);
        update_sh4_irq();
        return;
    case MCIRE: W16(MCIPD, R16(MCIPD) & ~v); update_sh4_irq(); return;
    case SCIEB: case SCILV0: case SCILV1: case SCILV2: W16(off, v); update_arm_irq(); return;
    case MCIEB: W16(off, v); update_sh4_irq(); return;
    case INTCLR:                                        /* the ARM is done with this interrupt */
        if (v & 1) { W16(INTREQ, 0); update_arm_irq(); }
        return;
    case ARMRST:
        W16(off, v);
        if (!from_arm) {
            int now = v & 1;
            if (arm_reset && !now) arm_do_reset();
            arm_reset = now;
        }
        return;
    case TIMA: case TIMB: case TIMC:
        W16(off, v);
        tim_div[(off - TIMA) / 4] = 0;
        return;
    default:
        if (off < 0x2000) {                             /* channel registers */
            uint32_t ch = off >> 7, r = off & 0x7F;
            if (r == 0) {
                W16(off, v & 0x7FFF);                   /* KYONEX is a trigger, not stored */
                if (v & 0x8000) key_on_off();
                return;
            }
            W16(off, v);
            if (r == 0x18) voice_pitch((int)ch);
            return;
        }
        W16(off, v);
        return;
    }
}

/* ---- time ---------------------------------------------------------------------------------------- */
void aica_sync(SH4 *c) {
    if (c->cycles <= sh4_synced) return;
    uint64_t d = c->cycles - sh4_synced;
    sh4_synced = c->cycles;
    if (d > 20000000u) d = 20000000u;                   /* never more than 0.1 s at once */
    arm_debt += (double)d * SH4_PER_ARM_DEN / SH4_PER_ARM_NUM;
    while (arm_debt >= 1.0) {
        uint64_t before = arm.cycles;
        if (!arm_reset) arm_step();
        else arm.cycles++;
        uint32_t used = (uint32_t)(arm.cycles - before);
        arm_debt -= used;
        sample_acc += used;
        while (sample_acc >= ARM_PER_SAMPLE) { sample_acc -= ARM_PER_SAMPLE; sample_tick(); }
    }
}

/* the SH-4's view: registers at 0x00700000, RAM at 0x00800000 */
uint32_t aica_sh4_read(SH4 *c, uint32_t off, int size) {
    aica_sync(c);
    uint32_t v = aica_reg_read(off & ~3u, 0);
    if (size == 1) return (v >> ((off & 1) * 8)) & 0xFF;
    return v;
}

void aica_sh4_write(SH4 *c, uint32_t off, uint32_t v, int size) {
    aica_sync(c);
    aica_reg_write(off, v, size, 0);
}

void aica_init(void) {
    if (getenv("M1_AICALOG") || getenv("M1_ARMBP")) {
        extern char g_dir[];
        char path[1200];
        snprintf(path, sizeof path, "%s/aica.txt", g_dir);
        alog = fopen(path, "w");
        if (alog) setvbuf(alog, NULL, _IOLBF, 0);
        if (getenv("M1_ARMBP")) armbp = (uint32_t)strtoul(getenv("M1_ARMBP"), NULL, 16);
    }
    W16(ARMRST, 1);
    arm_reset = 1;
    arm_do_reset();
}

void aica_report(FILE *out) {
    fprintf(out, "AICA: ARM7 %s, %llu instructions, pc %08X, mode %02X; %llu FIQs, %llu SWIs, %llu undefined; "
            "%llu samples, %lu key-ons; SH-4 -> ARM commands %lu, ARM -> SH-4 interrupts %lu\n",
            arm_reset ? "held in reset" : "running", arm.instrs, arm.r[15], arm.cpsr & 0x1F, arm.fiqs, arm.swis,
            arm.undefs, (unsigned long long)samples, keyons, arm_cmds, sh4_irqs);
    fprintf(out, "  SCIEB %04X SCIPD %04X MCIEB %04X MCIPD %04X TIMA %04X TIMB %04X TIMC %04X\n",
            R16(SCIEB), R16(SCIPD), R16(MCIEB), R16(MCIPD), R16(TIMA), R16(TIMB), R16(TIMC));
    for (int ch = 0; ch < 64; ch++) {
        uint32_t b = ch * 0x80, r0 = R16(b);
        if (!voice[ch].on && !(r0 & 0x4000)) continue;
        fprintf(out, "  voice %2d: %s keyon=%d fmt=%u loop=%d SA %06X LSA %04X LEA %04X pitch %04X pos %u (step %u)\n",
                ch, voice[ch].on ? "playing" : "stopped", !!(r0 & 0x4000), (r0 >> 7) & 3, !!(r0 & 0x200),
                ((r0 & 0x7F) << 16) | R16(b + 4), R16(b + 8), R16(b + 12), R16(b + 0x18),
                (unsigned)(voice[ch].pos >> 10), voice[ch].step);
    }
}
