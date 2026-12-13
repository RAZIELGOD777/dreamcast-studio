/* Dreamcast Studio native runtime: SH-4 CPU state, memory access and FPU helpers.
 * Shared by the translated game code and the fallback interpreter. MIT licence. */
#ifndef SH4RT_H
#define SH4RT_H
#include <stdint.h>
#include <string.h>
#include <math.h>

typedef struct SH4 {
    uint32_t r[16];
    uint32_t rbank[8];          /* the other register bank (R0_BANK..R7_BANK) */
    uint32_t t, s, q, m;        /* SR bits kept apart for speed */
    uint32_t sr;                /* SR without T/S/Q/M */
    uint32_t gbr, vbr, ssr, spc, sgr, dbr, mach, macl, pr, pc;
    uint32_t fpscr, fpul;
    uint32_t fr[16], xf[16];    /* current and other float bank, as raw bits */
    /* runtime bookkeeping */
    uint64_t cycles;            /* virtual clock */
    uint64_t calls;
    uint64_t loops;             /* backward branches since the last call (spin detection) */
} SH4;

#define R(x) (c->r[(x)])

#define SR_MD 0x40000000u
#define SR_RB 0x20000000u
#define SR_BL 0x10000000u
#define FPSCR_PR 0x00080000u
#define FPSCR_SZ 0x00100000u
#define FPSCR_FR 0x00200000u

extern uint8_t *g_ram;          /* 16 MB main RAM */
extern uint8_t *g_vm;           /* Windows CE games: the program's memory, 0x00000000-0x01FFFFFF (else NULL) */
#define VM_SIZE 0x02000000u
#define IS_VM(a) (g_vm && (a) < VM_SIZE)

/* ---- memory --------------------------------------------------------------------------- */
uint32_t hw_rd(SH4 *c, uint32_t a, int size);
void hw_wr(SH4 *c, uint32_t a, uint32_t v, int size);

/* main RAM is area 3 (0x0C000000-0x0FFFFFFF, 16 MB mirrored) in P0-P3 */
#define IS_RAM(a) ((a) < 0xE0000000u && ((a) & 0x1C000000u) == 0x0C000000u)
#define RAM_OFF(a) ((a) & 0x00FFFFFFu)

static inline uint32_t rd8(SH4 *c, uint32_t a) {
    if (IS_RAM(a)) return g_ram[RAM_OFF(a)];
    if (IS_VM(a)) return g_vm[a];
    return hw_rd(c, a, 1);
}
static inline uint32_t rd16(SH4 *c, uint32_t a) {
    if (IS_RAM(a)) { uint16_t v; memcpy(&v, g_ram + RAM_OFF(a), 2); return v; }
    if (IS_VM(a)) { uint16_t v; memcpy(&v, g_vm + a, 2); return v; }
    return hw_rd(c, a, 2);
}
static inline uint32_t rd32(SH4 *c, uint32_t a) {
    if (IS_RAM(a)) { uint32_t v; memcpy(&v, g_ram + RAM_OFF(a), 4); return v; }
    if (IS_VM(a)) { uint32_t v; memcpy(&v, g_vm + a, 4); return v; }
    return hw_rd(c, a, 4);
}
static inline void wr8(SH4 *c, uint32_t a, uint32_t v) {
    if (IS_RAM(a)) { g_ram[RAM_OFF(a)] = (uint8_t)v; return; }
    if (IS_VM(a)) { g_vm[a] = (uint8_t)v; return; }
    hw_wr(c, a, v & 0xFF, 1);
}
static inline void wr16(SH4 *c, uint32_t a, uint32_t v) {
    if (IS_RAM(a)) { uint16_t w = (uint16_t)v; memcpy(g_ram + RAM_OFF(a), &w, 2); return; }
    if (IS_VM(a)) { uint16_t w = (uint16_t)v; memcpy(g_vm + a, &w, 2); return; }
    hw_wr(c, a, v & 0xFFFF, 2);
}
static inline void wr32(SH4 *c, uint32_t a, uint32_t v) {
    if (IS_RAM(a)) { memcpy(g_ram + RAM_OFF(a), &v, 4); return; }
    if (IS_VM(a)) { memcpy(g_vm + a, &v, 4); return; }
    hw_wr(c, a, v, 4);
}

/* ---- control flow (runtime/main.c) ------------------------------------------------------ */
void sh4_call(SH4 *c, uint32_t target);            /* call: callee sets c->pc to where it returns */
void sh4_resume(SH4 *c, uint32_t pc);              /* continue at pc (any address) until its return */
void sh4_ret_mismatch(SH4 *c, uint32_t expected);  /* a call came back somewhere else */
void sh4_spin(SH4 *c, uint32_t pc);                /* a loop ran very long without calls */
void sh4_unimpl(SH4 *c, uint32_t pc, uint32_t op);

/* ---- system ------------------------------------------------------------------------------ */
void sh4_set_sr(SH4 *c, uint32_t v);
void sh4_set_fpscr(SH4 *c, uint32_t v);
void sh4_sleep(SH4 *c, uint32_t pc);
void sh4_trapa(SH4 *c, uint32_t imm, uint32_t pc);
void sh4_pref(SH4 *c, uint32_t a);

static inline uint32_t sh4_get_sr(SH4 *c) {
    return c->sr | (c->t & 1) | ((c->s & 1) << 1) | ((c->q & 1) << 8) | ((c->m & 1) << 9);
}

static inline void sh4_div1(SH4 *c, int n, int m) {
    uint32_t old_q = c->q, tmp0, tmp1, tmp2 = R(m);
    c->q = R(n) >> 31;
    R(n) = (R(n) << 1) | c->t;
    if (old_q == c->m) {          /* subtract */
        tmp0 = R(n); R(n) -= tmp2; tmp1 = R(n) > tmp0;
    } else {                      /* add */
        tmp0 = R(n); R(n) += tmp2; tmp1 = R(n) < tmp0;
    }
    /* new Q: per the manual's case table this is Q ^ M ^ old_q-dependent carry */
    if (old_q == 0) {
        if (c->m == 0) c->q = c->q ? (tmp1 == 0) : tmp1;
        else           c->q = c->q ? tmp1 : (tmp1 == 0);
    } else {
        if (c->m == 0) c->q = c->q ? (tmp1 == 0) : tmp1;
        else           c->q = c->q ? tmp1 : (tmp1 == 0);
    }
    c->t = (c->q == c->m);
}

static inline void sh4_macl(SH4 *c, int n, int m) {
    int32_t a = (int32_t)rd32(c, R(n)); R(n) += 4;
    int32_t b = (int32_t)rd32(c, R(m)); R(m) += 4;
    int64_t mac = (int64_t)(((uint64_t)c->mach << 32) | c->macl);
    int64_t r = mac + (int64_t)a * b;
    if (c->s) {                   /* saturate to 48 bits */
        const int64_t hi = 0x00007FFFFFFFFFFFLL, lo = -0x0000800000000000LL;
        if (r > hi) r = hi; else if (r < lo) r = lo;
    }
    c->mach = (uint32_t)((uint64_t)r >> 32); c->macl = (uint32_t)r;
}

static inline void sh4_macw(SH4 *c, int n, int m) {
    int16_t a = (int16_t)rd16(c, R(n)); R(n) += 2;
    int16_t b = (int16_t)rd16(c, R(m)); R(m) += 2;
    int64_t p = (int64_t)a * b;
    if (c->s) {                   /* 32-bit saturating on MACL */
        int64_t r = (int64_t)(int32_t)c->macl + p;
        if (r > 0x7FFFFFFFLL) { r = 0x7FFFFFFFLL; c->mach |= 1; }
        else if (r < -0x80000000LL) { r = -0x80000000LL; c->mach |= 1; }
        c->macl = (uint32_t)r;
    } else {
        int64_t mac = (int64_t)(((uint64_t)c->mach << 32) | c->macl) + p;
        c->mach = (uint32_t)((uint64_t)mac >> 32); c->macl = (uint32_t)mac;
    }
}

/* ---- FPU ------------------------------------------------------------------------------------ */
static inline float F(SH4 *c, int n) { float f; memcpy(&f, &c->fr[n], 4); return f; }
static inline void setF(SH4 *c, int n, float f) { memcpy(&c->fr[n], &f, 4); }
static inline double D(SH4 *c, int n) {
    uint64_t v = ((uint64_t)c->fr[n] << 32) | c->fr[n + 1]; double d; memcpy(&d, &v, 8); return d;
}
static inline void setD(SH4 *c, int n, double d) {
    uint64_t v; memcpy(&v, &d, 8); c->fr[n] = (uint32_t)(v >> 32); c->fr[n + 1] = (uint32_t)v;
}
#define PR_ON (c->fpscr & FPSCR_PR)
#define SZ_ON (c->fpscr & FPSCR_SZ)

static inline uint32_t fp_sz(SH4 *c) { return SZ_ON ? 8 : 4; }
/* with SZ=1 an odd register number means the XD pair of the other bank */
static inline uint32_t *fp_pair(SH4 *c, int n) { return (n & 1) ? &c->xf[n & 14] : &c->fr[n & 14]; }

static inline void fp_ld(SH4 *c, int n, uint32_t a) {
    if (SZ_ON) { uint32_t *p = fp_pair(c, n); p[0] = rd32(c, a); p[1] = rd32(c, a + 4); }
    else c->fr[n] = rd32(c, a);
}
static inline void fp_st(SH4 *c, uint32_t a, int m) {
    if (SZ_ON) { uint32_t *p = fp_pair(c, m); wr32(c, a, p[0]); wr32(c, a + 4, p[1]); }
    else wr32(c, a, c->fr[m]);
}
static inline void fp_mov(SH4 *c, int n, int m) {
    if (SZ_ON) { uint32_t *d = fp_pair(c, n), *s = fp_pair(c, m); d[0] = s[0]; d[1] = s[1]; }
    else c->fr[n] = c->fr[m];
}
#define FP_BIN(name, op) \
static inline void fp_##name(SH4 *c, int n, int m) { \
    if (PR_ON) setD(c, n & 14, D(c, n & 14) op D(c, m & 14)); \
    else setF(c, n, F(c, n) op F(c, m)); }
FP_BIN(fadd, +)
FP_BIN(fsub, -)
FP_BIN(fmul, *)
FP_BIN(fdiv, /)
static inline void fp_fcmpeq(SH4 *c, int n, int m) {
    c->t = PR_ON ? (D(c, n & 14) == D(c, m & 14)) : (F(c, n) == F(c, m));
}
static inline void fp_fcmpgt(SH4 *c, int n, int m) {
    c->t = PR_ON ? (D(c, n & 14) > D(c, m & 14)) : (F(c, n) > F(c, m));
}
static inline void fp_fmac(SH4 *c, int n, int m) {
    float r = F(c, 0) * F(c, m);   /* separate rounding: built with -ffp-contract=off */
    setF(c, n, r + F(c, n));
}
static inline void fp_float(SH4 *c, int n) {
    if (PR_ON) setD(c, n & 14, (double)(int32_t)c->fpul);
    else setF(c, n, (float)(int32_t)c->fpul);
}
static inline uint32_t fp_sat(double v) {
    if (v != v) return 0x80000000u;
    if (v >= 2147483647.0) return 0x7FFFFFFFu;
    if (v <= -2147483648.0) return 0x80000000u;
    return (uint32_t)(int32_t)v;
}
static inline void fp_ftrc(SH4 *c, int n) {
    c->fpul = PR_ON ? fp_sat(D(c, n & 14)) : fp_sat((double)F(c, n));
}
static inline void fp_fsqrt(SH4 *c, int n) {
    if (PR_ON) setD(c, n & 14, sqrt(D(c, n & 14)));
    else setF(c, n, sqrtf(F(c, n)));
}
static inline void fp_fsrra(SH4 *c, int n) { setF(c, n, 1.0f / sqrtf(F(c, n))); }
static inline void fp_fcnvds(SH4 *c, int m) { float f = (float)D(c, m); memcpy(&c->fpul, &f, 4); }
static inline void fp_fcnvsd(SH4 *c, int n) { float f; memcpy(&f, &c->fpul, 4); setD(c, n, (double)f); }
static inline void fp_fipr(SH4 *c, int n, int m) {
    float s = F(c, n) * F(c, m) + F(c, n + 1) * F(c, m + 1) + F(c, n + 2) * F(c, m + 2) + F(c, n + 3) * F(c, m + 3);
    setF(c, n + 3, s);
}
static inline void fp_fsca(SH4 *c, int n) {
    double a = (double)(c->fpul & 0xFFFF) * (6.283185307179586 / 65536.0);
    setF(c, n, (float)sin(a));
    setF(c, n + 1, (float)cos(a));
}
static inline float XF(SH4 *c, int i) { float f; memcpy(&f, &c->xf[i], 4); return f; }
static inline void fp_ftrv(SH4 *c, int n) {
    float v0 = F(c, n), v1 = F(c, n + 1), v2 = F(c, n + 2), v3 = F(c, n + 3);
    for (int i = 0; i < 4; i++)
        setF(c, n + i, XF(c, i) * v0 + XF(c, 4 + i) * v1 + XF(c, 8 + i) * v2 + XF(c, 12 + i) * v3);
}

#endif
