/* Dreamcast Studio native runtime: the AICA: its ARM7, registers and voices. MIT licence.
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
 *   - the 64 voices (PCM, ADPCM, noise; envelopes, level, pan) mixed to 44.1 kHz stereo for the
 *     window (SDL audio) and M1_WAV, and the effects DSP (reverb, echo) the driver programs. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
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

/* ---- voices ----------------------------------------------------------------------------------------
 * Per channel (registers at ch*0x80):
 *   +00 KYONEX 15, KYONB 14, SSCTL 10 (noise), LPCTL 9 (loop), PCMS 8-7 (16-bit, 8-bit, ADPCM, ADPCM
 *       stream), SA bits 22-16 in 6-0;  +04 SA 15-0;  +08 LSA;  +0C LEA (sample numbers)
 *   +10 D2R 15-11, D1R 10-6, AR 4-0;  +14 LPSLNK 14, KRS 13-10, DL 9-5, RR 4-0
 *   +18 OCT 14-11 (signed), FNS 9-0;  +24 DISDL 11-8, DIPAN 4-0;  +28 TL 15-8, VOFF 6
 *   +20 IMXL 7-4, ISEL 3-0 (the send to the effects DSP)
 * The envelope counts attenuation from 0 (full) to 0x3FF (silent) in four states: attack, decay 1,
 * decay 2, release. A voice keeps sounding after key off until its release reaches silence. */
#define ARMRST_ 0
#define MSLC 0x280C
#define MONEG 0x2810
#define MONCA 0x2814
#define MVOL_REG 0x2800
enum { EG_ATTACK, EG_DECAY1, EG_DECAY2, EG_RELEASE };
typedef struct {
    int on;                 /* producing samples (keyed, or releasing) */
    int keyed;
    uint64_t pos;           /* sample position, 10-bit fraction */
    uint32_t step;
    int looped;             /* LP flag drivers read through MONEG */
    int sgc;                /* envelope state */
    float att;              /* envelope attenuation, 0..1023 */
    /* ADPCM decoder: next sample to decode, the last two decoded, the step size; saved at the loop start */
    uint32_t dec_idx; int dec_cur, dec_prev, dec_q;
    int loop_saved, loop_cur, loop_prev, loop_q;
    uint32_t noise;
} Voice;
static Voice voice[64];
static unsigned long keyons, keyons_dry, keyons_fx_only;
static uint32_t sh4_pc, sh4_pr;
static SH4 *sh4_cpu;           /* where the last SH-4 register write came from (for the log) */

static float gain_att[1024];          /* envelope attenuation -> linear (0.09375 dB steps) */
static float gain_tl[256];            /* total level -> linear (0.375 dB steps) */
static float gain_send[16];           /* DISDL/EFSDL/MVOL -> linear (3 dB steps, 0 = off) */
static float gain_pan[16];            /* DIPAN magnitude -> attenuation of one side (3 dB steps, 15 = off) */
static float eg_rate[64];             /* attenuation units per sample, by effective rate */
static int tables_done;

static void make_tables(void) {
    for (int i = 0; i < 1024; i++) gain_att[i] = i >= 1023 ? 0.0f : powf(10.0f, -(i * 0.09375f) / 20.0f);
    for (int i = 0; i < 256; i++) gain_tl[i] = powf(10.0f, -(i * 0.375f) / 20.0f);
    for (int i = 0; i < 16; i++) {
        gain_send[i] = i ? powf(10.0f, -((15 - i) * 3.0f) / 20.0f) : 0.0f;
        gain_pan[i] = i == 15 ? 0.0f : powf(10.0f, -(i * 3.0f) / 20.0f);
    }
    /* a full 96 dB decay takes about 8 ms at rate 60 and doubles every 4 rates below that */
    for (int r = 0; r < 64; r++) eg_rate[r] = r < 2 ? 0.0f : 1023.0f / (0.008f * 44100.0f * powf(2.0f, (60 - r) / 4.0f));
    tables_done = 1;
}

static void voice_pitch(int ch) {
    uint32_t r = R16(ch * 0x80 + 0x18);
    int oct = (int)((r >> 11) & 15); if (oct & 8) oct -= 16;
    uint32_t fns = r & 0x3FF;
    uint32_t step = 1024 + fns;                        /* 1.0 at 1024 */
    voice[ch].step = oct >= 0 ? step << oct : step >> -oct;
}

static int eff_rate(int ch, int r) {
    if (!r) return 0;
    uint32_t r14 = R16(ch * 0x80 + 0x14), krs = (r14 >> 10) & 15;
    int e = 2 * r;
    if (krs != 15) {
        int oct = (int)((R16(ch * 0x80 + 0x18) >> 11) & 15); if (oct & 8) oct -= 16;
        int k = (int)krs + oct;
        if (k > 0) e += k;
    }
    return e > 63 ? 63 : e;
}

static void key_on_off(void) {
    for (int ch = 0; ch < 64; ch++) {
        uint32_t b = ch * 0x80, r0 = R16(b);
        int want = (r0 >> 14) & 1;
        Voice *v = &voice[ch];
        if (want && !v->keyed) {
            v->on = 1; v->keyed = 1; v->pos = 0; v->looped = 0;
            v->sgc = EG_ATTACK; v->att = 0x3FF;
            if ((R16(b + 0x10) & 0x1F) == 0x1F) { v->att = 0; v->sgc = EG_DECAY1; }
            v->dec_idx = 0; v->dec_cur = v->dec_prev = 0; v->dec_q = 0x7F; v->loop_saved = 0;
            v->noise = 0x12345u + (uint32_t)ch;
            voice_pitch(ch);
            keyons++;
            uint32_t disdl = (R16(b + 0x24) >> 8) & 15, imxl = (R16(b + 0x20) >> 4) & 15;
            if (disdl) keyons_dry++; else if (imxl) keyons_fx_only++;
            if (alog && alog_left-- > 0)
                fprintf(alog, "%llu key on  ch %d: SA %06X fmt %u loop %d LSA %04X LEA %04X pitch %04X step %u "
                        "env %04X %04X TL %02X DISDL %u DIPAN %02X IMXL %u ISEL %u (SH-4 pc %08X pr %08X)\n",
                        (unsigned long long)samples, ch, ((r0 & 0x7F) << 16) | R16(b + 4), (r0 >> 7) & 3,
                        !!(r0 & 0x200), R16(b + 8), R16(b + 12), R16(b + 0x18), v->step, R16(b + 0x10),
                        R16(b + 0x14), R16(b + 0x28) >> 8, disdl, R16(b + 0x24) & 0x1F, imxl, R16(b + 0x20) & 15, sh4_pc, sh4_pr);
        } else if (!want && v->keyed) {
            v->keyed = 0;
            if (v->on) v->sgc = EG_RELEASE;
            if (alog && alog_left-- > 0)
                fprintf(alog, "%llu key off ch %d at %u (SH-4 pc %08X pr %08X)\n", (unsigned long long)samples, ch,
                        (unsigned)(v->pos >> 10), sh4_pc, sh4_pr);
            static int stop_ch = -2;                 /* M1_KEYOFF_STOP=<ch>: stop the run there, for its call stack */
            if (stop_ch == -2) stop_ch = getenv("M1_KEYOFF_STOP") ? atoi(getenv("M1_KEYOFF_STOP")) : -1;
            if (ch == stop_ch && sh4_cpu && samples > 44100 * 30)
                m1_stop(sh4_cpu, "M1_KEYOFF_STOP: the watched channel was keyed off", sh4_pc);
        }
    }
}

static void envelope(int ch, Voice *v) {
    uint32_t b = ch * 0x80, r10 = R16(b + 0x10), r14 = R16(b + 0x14);
    switch (v->sgc) {
    case EG_ATTACK: {
        int r = eff_rate(ch, r10 & 0x1F);
        if (r >= 62) v->att = 0;
        else v->att -= eg_rate[r] * 8.0f * (1.0f + v->att / 128.0f);   /* attack: faster, curved */
        int linked = (r14 >> 14) & 1;                                  /* LPSLNK: attack until the loop start */
        if (v->att <= 0) { v->att = 0; if (!linked) v->sgc = EG_DECAY1; }
        if (linked && (v->pos >> 10) >= R16(b + 8)) v->sgc = EG_DECAY1;
        break;
    }
    case EG_DECAY1: {
        v->att += eg_rate[eff_rate(ch, (r10 >> 6) & 0x1F)];
        float dl = (float)(((r14 >> 5) & 0x1F) << 5);
        if (v->att >= dl) v->sgc = EG_DECAY2;
        break;
    }
    case EG_DECAY2: v->att += eg_rate[eff_rate(ch, (r10 >> 11) & 0x1F)]; break;
    case EG_RELEASE: v->att += eg_rate[eff_rate(ch, r14 & 0x1F)]; break;
    }
    if (v->att >= 1023.0f) {
        v->att = 1023.0f;
        if (v->sgc == EG_RELEASE) v->on = 0;
    }
}

/* Yamaha 4-bit ADPCM, as the AICA decodes it: low nibble first */
static const int adpcm_scale[8] = {230, 230, 230, 230, 307, 409, 512, 614};
static void adpcm_step(Voice *v, uint32_t sa) {
    uint8_t byte = g_aram[(sa + (v->dec_idx >> 1)) & 0x1FFFFF];
    int nib = (v->dec_idx & 1) ? byte >> 4 : byte & 15;
    int d = ((nib & 7) * 2 + 1) * v->dec_q / 8;
    int x = v->dec_cur + ((nib & 8) ? -d : d);
    if (x > 32767) x = 32767;
    if (x < -32768) x = -32768;
    v->dec_prev = v->dec_cur; v->dec_cur = x;
    int q = v->dec_q * adpcm_scale[nib & 7] >> 8;
    v->dec_q = q < 0x7F ? 0x7F : q > 0x6000 ? 0x6000 : q;
    v->dec_idx++;
}

static inline int pcm_at(uint32_t fmt, uint32_t sa, uint32_t i) {
    if (fmt == 0) { uint32_t a = (sa + i * 2) & 0x1FFFFE; return (int16_t)(g_aram[a] | g_aram[a + 1] << 8); }
    return (int8_t)g_aram[(sa + i) & 0x1FFFFF] * 256;
}

/* the current sample of a voice, interpolated */
static float voice_sample(int ch, Voice *v) {
    uint32_t b = ch * 0x80, r0 = R16(b), fmt = (r0 >> 7) & 3;
    uint32_t sa = ((r0 & 0x7F) << 16) | R16(b + 4);
    uint32_t idx = (uint32_t)(v->pos >> 10), frac = (uint32_t)(v->pos & 0x3FF);
    if (r0 & 0x400) {                                 /* SSCTL: the noise generator */
        v->noise = v->noise * 1103515245u + 12345u;
        return (float)(int16_t)(v->noise >> 16);
    }
    if (fmt < 2) {
        uint32_t lea = R16(b + 12), lsa = R16(b + 8), nx = idx + 1;
        if (nx >= lea && lea) nx = (r0 & 0x200) ? lsa : idx;
        int s0 = pcm_at(fmt, sa, idx), s1 = pcm_at(fmt, sa, nx);
        return (float)s0 + (float)(s1 - s0) * (float)frac * (1.0f / 1024.0f);
    }
    uint32_t lsa = R16(b + 8);
    while (v->dec_idx <= idx) {
        if (v->dec_idx == lsa && !v->loop_saved) {
            v->loop_saved = 1; v->loop_cur = v->dec_cur; v->loop_prev = v->dec_prev; v->loop_q = v->dec_q;
        }
        adpcm_step(v, sa);
    }
    /* one sample behind, so there is always a next sample to blend towards */
    return (float)v->dec_prev + (float)(v->dec_cur - v->dec_prev) * (float)frac * (1.0f / 1024.0f);
}

static void voice_advance(int ch, Voice *v) {
    uint32_t b = ch * 0x80, r0 = R16(b);
    uint32_t lsa = R16(b + 0x08), lea = R16(b + 0x0C);
    v->pos += v->step;
    if ((v->pos >> 10) >= lea && lea) {
        v->looped = 1;
        if (r0 & 0x200) {                            /* LPCTL: loop */
            uint32_t len = lea > lsa ? lea - lsa : 1;
            v->pos = ((uint64_t)(lsa + ((v->pos >> 10) - lea) % len) << 10) | (v->pos & 0x3FF);
            uint32_t fmt = (r0 >> 7) & 3;
            if (fmt == 2 && v->loop_saved) {         /* ADPCM restarts from its state at the loop start */
                v->dec_idx = lsa; v->dec_cur = v->loop_cur; v->dec_prev = v->loop_prev; v->dec_q = v->loop_q;
            } else if (fmt >= 2) {                   /* the stream format carries on: a ring the driver refills */
                v->dec_idx = v->dec_idx >= lea ? lsa + (v->dec_idx - lea) : lsa;
            }
        } else {
            v->on = 0; v->keyed = (r0 >> 14) & 1; v->sgc = EG_RELEASE; v->att = 1023.0f;
            v->pos = (uint64_t)lea << 10;
            if (alog && alog_left-- > 0) fprintf(alog, "%llu ch %d reached its end\n", (unsigned long long)samples, ch);
        }
    }
}

/* ---- output: 44.1 kHz stereo, to a ring the window drains and/or to a WAV file (M1_WAV) ------------ */
#define RING 32768
static int16_t ring[RING * 2];
static uint32_t ring_w, ring_r;
static int audio_wanted;
static FILE *wav;
static uint32_t wav_frames;
static double peak;

void aica_audio_enable(int on) { audio_wanted = on; }
void (*aica_extra_mix)(float *l, float *r, int mixing);
void aica_default_levels(void) {
    W16(MVOL_REG, 15);
    W16(0x2000 + 16 * 4, 15u << 8 | 0x0F);
    W16(0x2000 + 17 * 4, 15u << 8 | 0x1F);
}

int aica_audio_take(int16_t *out, int max) {
    int n = 0;
    while (ring_r != ring_w && n < max) {
        out[n * 2] = ring[(ring_r % RING) * 2]; out[n * 2 + 1] = ring[(ring_r % RING) * 2 + 1];
        ring_r++; n++;
    }
    return n;
}

/* ---- the effects DSP --------------------------------------------------------------------------------
 * Runs its program of up to 128 steps once per sample. Registers (offsets in the AICA block):
 *   3000 COEF[128] (13-bit, in bits 15-3)   3200 MADRS[64] (ring offsets, in words)
 *   3400 MPRO[128] (64-bit steps, four 16-bit words each in its own 32-bit slot)
 *   2804 RBL 14-13 (ring 8K/16K/32K/64K words), RBP 11-0 (ring base, 2 KB units)
 *   2000+4*n EFSDL 11-8 / EFPAN 4-0: how loud each of the 16 outputs (EFREG) is in the mix.
 * Inputs: MIXS[16], the voices' sends (IMXL level to the ISEL slot), and MEMS[32], values read
 * back from the ring. Working values are 24-bit; TEMP is a 128-entry ring that moves with DEC, the
 * ring position, which drops by one each sample. Ring words are 16-bit floats unless NOFL. */
static int32_t d_temp[128], d_mems[32], d_mixs[16], d_efreg[16];
static int32_t d_memval[4];
static int32_t d_exts[2];                 /* the CD audio inputs this sample */
static int32_t d_frc, d_yreg, d_adrs;
static uint32_t d_dec;
static int d_last = -1;               /* last step with any bits set (-1: no program) */
static int d_dirty = 1;
static unsigned long dsp_samples;

static inline int32_t sx24(int32_t v) { return (int32_t)((uint32_t)v << 8) >> 8; }
static inline int32_t clamp24(int64_t v) { return v > 0x7FFFFF ? 0x7FFFFF : v < -0x800000 ? -0x800000 : (int32_t)v; }

/* 24-bit value <-> the 16-bit ring format: sign 15, exponent 14-11 (leading sign-bit run), mantissa 10-0 */
static uint16_t to_float16(int32_t v) {
    uint32_t sign = ((uint32_t)v >> 23) & 1, e = 0;
    uint32_t u = (uint32_t)v & 0xFFFFFF;
    uint32_t t = (u ^ (u << 1)) & 0xFFFFFF;          /* where the bit below the sign first differs */
    while (e < 12 && !(t & 0x800000)) { t <<= 1; e++; }
    u = e < 12 ? (u << e) & 0x3FFFFF : (u << 11) & 0x3FFFFF;
    return (uint16_t)(sign << 15 | e << 11 | ((u >> 11) & 0x7FF));
}
static int32_t from_float16(uint16_t f) {
    uint32_t sign = (f >> 15) & 1, e = (f >> 11) & 15, m = f & 0x7FF;
    uint32_t u = m << 11;
    if (e > 11) { e = 11; u |= sign << 22; }
    else u |= (sign ^ 1) << 22;
    u |= sign << 23;
    return sx24((int32_t)u) >> e;
}

static void dsp_scan(void) {
    d_last = -1;
    for (int st = 127; st >= 0; st--) {
        uint32_t b = 0x3400 + st * 16;
        if (R16(b) | R16(b + 4) | R16(b + 8) | R16(b + 12)) { d_last = st; break; }
    }
    d_dirty = 0;
}

static void dsp_run(void) {
    memset(d_efreg, 0, sizeof d_efreg);
    if (d_dirty) dsp_scan();
    if (d_last < 0) return;
    dsp_samples++;
    uint32_t r2804 = R16(0x2804);
    uint32_t ring_mask = (0x2000u << ((r2804 >> 13) & 3)) - 1;  /* in words */
    uint32_t ring_base = (r2804 & 0xFFF) << 11;                 /* in bytes */
    int64_t acc = 0;
    int32_t shifted = 0;
    for (int st = 0; st <= d_last; st++) {
        uint32_t b = 0x3400 + st * 16;
        uint32_t w0 = R16(b), w1 = R16(b + 4), w2 = R16(b + 8), w3 = R16(b + 12);
        uint32_t tra = (w0 >> 9) & 0x7F, twt = (w0 >> 8) & 1, twa = (w0 >> 1) & 0x7F;
        uint32_t xsel = (w1 >> 15) & 1, ysel = (w1 >> 13) & 3, ira = (w1 >> 7) & 0x3F;
        uint32_t iwt = (w1 >> 6) & 1, iwa = (w1 >> 1) & 0x1F;
        uint32_t table = (w2 >> 15) & 1, mwt = (w2 >> 14) & 1, mrd = (w2 >> 13) & 1, ewt = (w2 >> 12) & 1;
        uint32_t ewa = (w2 >> 8) & 15, adrl = (w2 >> 7) & 1, frcl = (w2 >> 6) & 1, shift = (w2 >> 4) & 3;
        uint32_t yrl = (w2 >> 3) & 1, negb = (w2 >> 2) & 1, zero = (w2 >> 1) & 1, bsel = w2 & 1;
        uint32_t nofl = (w3 >> 15) & 1, masa = (w3 >> 9) & 0x3F, adreb = (w3 >> 8) & 1, nxadr = (w3 >> 7) & 1;

        /* the input this step reads */
        int32_t in;
        if (ira < 0x20) in = d_mems[ira];
        else if (ira < 0x30) in = d_mixs[ira - 0x20] << 4;           /* 20-bit sends -> 24-bit */
        else if (ira < 0x32) in = d_exts[ira - 0x30] << 8;           /* EXTS: CD audio, 16-bit */
        else in = 0;
        in = sx24(in);
        /* a ring read two steps ago lands in MEMS now */
        if (iwt) { d_mems[iwa] = d_memval[st & 3]; if (ira == iwa) in = d_memval[st & 3]; }

        int32_t tmp = d_temp[(tra + d_dec) & 0x7F];
        int64_t B = 0;
        if (!zero) { B = bsel ? acc : sx24(tmp); if (negb) B = -B; }
        int64_t X = xsel ? in : sx24(tmp);
        int32_t Y;
        switch (ysel) {
        case 0: Y = d_frc; break;
        case 1: Y = (int16_t)R16(0x3000 + st * 4) >> 3; break;    /* COEF of this step, 13-bit */
        case 2: Y = (d_yreg >> 11) & 0x1FFF; break;
        default: Y = (d_yreg >> 4) & 0xFFF; break;
        }
        if (ysel >= 2) Y = (int32_t)((uint32_t)Y << 19) >> 19;    /* 13-bit signed */
        if (yrl) d_yreg = in;

        /* the accumulator of the step before, scaled, is what this step stores */
        switch (shift) {
        case 0: shifted = clamp24(acc); break;
        case 1: shifted = clamp24(acc * 2); break;
        case 2: shifted = sx24((int32_t)(acc * 2)); break;
        default: shifted = sx24((int32_t)acc); break;
        }
        acc = ((X * Y) >> 12) + B;
        acc = sx24((int32_t)acc);

        if (twt) d_temp[(twa + d_dec) & 0x7F] = shifted;
        if (frcl) d_frc = shift == 3 ? (shifted & 0xFFF) : ((shifted >> 11) & 0x1FFF);
        if ((mrd || mwt) && (st & 1)) {                              /* the ring is reached on odd steps */
            uint32_t addr = R16(0x3200 + masa * 4);
            if (!table) addr += d_dec;
            if (adreb) addr += (uint32_t)d_adrs & 0xFFF;
            if (nxadr) addr++;
            addr &= table ? 0xFFFF : ring_mask;
            uint32_t at = (ring_base + addr * 2) & 0x1FFFFE;
            if (mrd) {
                uint16_t w = (uint16_t)(g_aram[at] | g_aram[at + 1] << 8);
                d_memval[(st + 2) & 3] = nofl ? sx24((int32_t)w << 8) : from_float16(w);
            }
            if (mwt) {
                uint16_t w = nofl ? (uint16_t)(shifted >> 8) : to_float16(shifted);
                g_aram[at] = (uint8_t)w; g_aram[at + 1] = (uint8_t)(w >> 8);
            }
        }
        if (adrl) d_adrs = shift == 3 ? (shifted >> 12) & 0xFFF : (in >> 16);
        if (ewt) d_efreg[ewa] += shifted >> 8;
    }
    d_dec--;
    memset(d_mixs, 0, sizeof d_mixs);
}

/* the mix to 16 bits: untouched up to 3/4 of full scale, then rounded off towards full scale instead of
 * clipped hard, so loud moments (music at full level plus gunfire) don't crackle */
static int soft_limit(float x) {
    const float knee = 24576.0f, room = 32767.0f - 24576.0f;
    float a = fabsf(x);
    if (a > knee) a = knee + room * tanhf((a - knee) / room);
    return (int)(x < 0 ? -a : a);
}

static void voices_tick(void) {
    float L = 0, R = 0;
    int contrib_ch[8], n_contrib = 0;
    float contrib_x[8];
    int mixing = audio_wanted || wav;
    for (int ch = 0; ch < 64; ch++) {
        Voice *v = &voice[ch];
        if (!v->on) continue;
        envelope(ch, v);
        if (!v->on) continue;
        if (mixing) {
            uint32_t b = ch * 0x80, r24 = R16(b + 0x24), r28 = R16(b + 0x28), r20 = R16(b + 0x20);
            uint32_t disdl = (r24 >> 8) & 15, pan = r24 & 0x1F, imxl = (r20 >> 4) & 15;
            if (disdl || (imxl && d_last >= 0)) {
                float g = (r28 & 0x40) ? 1.0f : gain_att[(int)v->att] * gain_tl[r28 >> 8];   /* VOFF bypasses both */
                if (g > 0.00002f) {
                    float x = voice_sample(ch, v) * g;
                    if (n_contrib < 8) { contrib_ch[n_contrib] = ch; contrib_x[n_contrib++] = x; }
                    if (disdl) {
                        float pl = 1, pr = 1, a = gain_pan[pan & 15], d = x * gain_send[disdl];
                        if (pan & 0x10) pl = a; else pr = a;
                        L += d * pl; R += d * pr;
                    }
                    if (imxl && d_last >= 0) {                /* the send to the DSP, 20-bit */
                        int32_t m = d_mixs[r20 & 15] + (int32_t)(x * gain_send[imxl] * 16.0f);
                        d_mixs[r20 & 15] = m > 0x7FFFF ? 0x7FFFF : m < -0x80000 ? -0x80000 : m;
                    }
                }
            }
        }
        voice_advance(ch, v);
    }
    /* CD audio comes in as EXTS 0/1 (left, right): to the DSP, and mixed by EFSDL/EFPAN 16 and 17 */
    int16_t cd[2];
    hle_cdda_sample(cd);
    if (!mixing) return;
    d_exts[0] = cd[0]; d_exts[1] = cd[1];
    for (int i = 0; i < 2; i++) {
        if (!cd[i]) continue;
        uint32_t ef = R16(0x2000 + (16 + i) * 4), lvl = (ef >> 8) & 15, pan = ef & 0x1F;
        static int forced = -1;                      /* M1_CDPLAY: a driver that keeps CD muted gets it at full level */
        if (forced < 0) forced = getenv("M1_CDPLAY") != NULL;
        if (!lvl && forced) { lvl = 15; if (!ef) pan = i ? 0x1F : 0x0F; }
        if (!lvl) continue;
        float x = (float)cd[i] * gain_send[lvl], pl = 1, pr = 1, a = gain_pan[pan & 15];
        if (pan & 0x10) pl = a; else pr = a;
        L += x * pl; R += x * pr;
    }
    static int no_dsp = -1;                          /* M1_NODSP=1: leave the effects DSP out (debugging) */
    if (no_dsp < 0) no_dsp = getenv("M1_NODSP") != NULL;
    if (!no_dsp && (d_last >= 0 || d_dirty)) {
        dsp_run();
        for (int i = 0; i < 16; i++) {
            if (!d_efreg[i]) continue;
            uint32_t ef = R16(0x2000 + i * 4), lvl = (ef >> 8) & 15, pan = ef & 0x1F;
            if (!lvl) continue;
            float x = (float)d_efreg[i] * gain_send[lvl], pl = 1, pr = 1, a = gain_pan[pan & 15];
            if (pan & 0x10) pl = a; else pr = a;
            L += x * pl; R += x * pr;
        }
    }
    {
        static long long dbg = -2;
        if (dbg == -2) dbg = getenv("M1_VOICEDBG") ? atoll(getenv("M1_VOICEDBG")) : -1;
        static int shown;                            /* M1_VOICEDBG=<sample>: the first loud samples after it */
        if (dbg >= 0 && (long long)samples >= dbg && shown < 4 && fabsf(L) + fabsf(R) > 2000) {
            shown++;
            fprintf(stderr, "sample %llu: mix L %.0f R %.0f cd %d %d efreg0 %d efreg1 %d MVOL %04X; voices:",
                    (unsigned long long)samples, L, R, cd[0], cd[1], d_efreg[0], d_efreg[1], R16(MVOL_REG));
            for (int k = 0; k < n_contrib; k++) {
                int ch = contrib_ch[k]; Voice *v = &voice[ch]; uint32_t b = ch * 0x80;
                fprintf(stderr, " [ch %d x %.0f on %d keyed %d sgc %d att %.0f fmt %u SA %06X pos %u LSA %04X LEA %04X loop %d]",
                        ch, contrib_x[k], v->on, v->keyed, v->sgc, v->att, (R16(b) >> 7) & 3,
                        ((R16(b) & 0x7F) << 16) | R16(b + 4), (unsigned)(v->pos >> 10), R16(b + 8), R16(b + 12),
                        !!(R16(b) & 0x200));
            }
            fprintf(stderr, "\n");
        }
    }
    uint32_t mv = R16(MVOL_REG) & 15;
    float m = gain_send[mv];
    L *= m; R *= m;
    if (R16(MVOL_REG) & 0x8000) L = R = (L + R) * 0.5f;           /* MONO */
    if (aica_extra_mix) aica_extra_mix(&L, &R, mixing);           /* Windows CE DirectSound buffers */
    if (fabs(L) > peak) peak = fabs(L);
    if (fabs(R) > peak) peak = fabs(R);
    int l = soft_limit(L), r = soft_limit(R);
    if (audio_wanted) {
        if (ring_w - ring_r >= RING) ring_r++;        /* nobody drained: drop the oldest */
        ring[(ring_w % RING) * 2] = (int16_t)l; ring[(ring_w % RING) * 2 + 1] = (int16_t)r;
        ring_w++;
    }
    if (wav) {
        int16_t f[2] = {(int16_t)l, (int16_t)r};
        fwrite(f, 2, 2, wav);
        wav_frames++;
    }
}

static void wav_header(FILE *f, uint32_t frames) {
    uint32_t data = frames * 4;
    uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0,
                     0x44, 0xAC, 0, 0, 0x10, 0xB1, 2, 0, 4, 0, 16, 0, 'd', 'a', 't', 'a', 0, 0, 0, 0};
    uint32_t riff = 36 + data;
    for (int i = 0; i < 4; i++) { h[4 + i] = (uint8_t)(riff >> (8 * i)); h[40 + i] = (uint8_t)(data >> (8 * i)); }
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, 44, f);
    fseek(f, 0, SEEK_END);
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
        uint32_t att = (uint32_t)v->att, eg = att >= 1023 ? 0x1FFF : att << 3;
        uint32_t r = (v->looped ? 0x8000u : 0) | ((uint32_t)v->sgc << 13) | eg;
        v->looped = 0;                                  /* LP clears when read */
        return r;
    }
    case MONCA: return (uint32_t)(voice[(R16(MSLC) >> 8) & 63].pos >> 10) & 0xFFFF;
    default: return R16(off);
    }
}

static void aica_reg_write(uint32_t off, uint32_t v, int size, int from_arm) {
    off &= 0x7FFF;
    if (alog && alog_left > 0 && ((off < 0x2000 && (off & 0x7F) < 2) || (off >= 0x2800 && off < 0x2E00 && (off & ~1u) != MSLC && off != INTCLR && off != SCIRE && off != TIMA))) {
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
        if (off >= 0x3000 && off < 0x3C00) {
            if (off >= 0x3400) d_dirty = 1;              /* the DSP program changed */
            if (alog && alog_left > 0 && getenv("M1_DSPLOG")) {
                alog_left--;
                fprintf(alog, "%llu %s DSP %04X = %04X\n", (unsigned long long)samples, from_arm ? "ARM" : "SH4", off, v);
            }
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
    sh4_pc = c->pc; sh4_pr = c->pr; sh4_cpu = c;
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
    if (!tables_done) make_tables();
    if (getenv("M1_WAV")) {
        extern char g_dir[];
        char path[1200];
        snprintf(path, sizeof path, "%s/%s", g_dir, getenv("M1_WAV"));
        wav = fopen(path, "wb");
        if (wav) wav_header(wav, 0);
    }
    W16(ARMRST, 1);
    arm_reset = 1;
    arm_do_reset();
}

void aica_report(FILE *out) {
    fprintf(out, "AICA: ARM7 %s, %llu instructions, pc %08X, mode %02X; %llu FIQs, %llu SWIs, %llu undefined; "
            "%llu samples, %lu key-ons, DSP %d steps (ran %lu samples); SH-4 -> ARM commands %lu, ARM -> SH-4 interrupts %lu\n",
            arm_reset ? "held in reset" : "running", arm.instrs, arm.r[15], arm.cpsr & 0x1F, arm.fiqs, arm.swis,
            arm.undefs, (unsigned long long)samples, keyons, d_last + 1, dsp_samples, arm_cmds, sh4_irqs);
    fprintf(out, "  DSP outputs EFSDL/EFPAN:");
    for (int i = 0; i < 18; i++) fprintf(out, " %04X", R16(0x2000 + i * 4));
    fprintf(out, " (16, 17: CD)\n");
    fprintf(out, "  key-ons with a direct level %lu, sent only to the DSP %lu; MVOL %04X; output peak %.0f%s\n",
            keyons_dry, keyons_fx_only, R16(MVOL_REG), peak, wav ? ", written to the WAV file" : "");
    if (wav) { wav_header(wav, wav_frames); fflush(wav); }
    fprintf(out, "  SCIEB %04X SCIPD %04X MCIEB %04X MCIPD %04X TIMA %04X TIMB %04X TIMC %04X\n",
            R16(SCIEB), R16(SCIPD), R16(MCIEB), R16(MCIPD), R16(TIMA), R16(TIMB), R16(TIMC));
    for (int ch = 0; ch < 64; ch++) {
        uint32_t b = ch * 0x80, r0 = R16(b);
        if (!voice[ch].on && !(r0 & 0x4000)) continue;
        fprintf(out, "  voice %2d: %s keyon=%d fmt=%u loop=%d SA %06X LSA %04X LEA %04X pitch %04X pos %u (step %u) "
                "TL %02X DISDL %u DIPAN %02X IMXL %u ISEL %u env %s %.0f VOFF %d\n",
                ch, voice[ch].on ? "playing" : "stopped", !!(r0 & 0x4000), (r0 >> 7) & 3, !!(r0 & 0x200),
                ((r0 & 0x7F) << 16) | R16(b + 4), R16(b + 8), R16(b + 12), R16(b + 0x18),
                (unsigned)(voice[ch].pos >> 10), voice[ch].step, R16(b + 0x28) >> 8, (R16(b + 0x24) >> 8) & 15,
                R16(b + 0x24) & 0x1F, (R16(b + 0x20) >> 4) & 15, R16(b + 0x20) & 15,
                (const char *[]){"attack", "decay1", "decay2", "release"}[voice[ch].sgc], voice[ch].att,
                !!(R16(b + 0x28) & 0x40));
        (void)0;
    }
}
