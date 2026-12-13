/* Dreamcast Studio native runtime: the memory map outside main RAM. MIT licence.
 *
 * M1 keeps this deliberately simple: VRAM, sound RAM, flash and the operand-cache RAM are plain
 * arrays; every hardware register is a stored value (writes kept, reads return them) with a few
 * that must move on their own (the PowerVR beam position, the CPU timers). Every register access
 * is counted for the report, the first accesses are traced to hw_trace.txt, and a register read
 * over and over with nothing written in between stops the run: that is what the game is waiting
 * for. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "sh4rt.h"
#include "rt.h"
#include "m1.h"
#include "maple.h"
#include "pvr.h"
#include "render.h"
#include "display.h"
#include "aica.h"

static uint8_t *vram, *aram, *flash, ocram[0x4000];
static uint32_t sq[2][8];
static void ch2_dma(SH4 *c);
static void g2_dma(SH4 *c, int ch);
static void pvr_dma(SH4 *c);

/* ---- register file with statistics ---------------------------------------------------------- */
typedef struct { uint32_t addr, val, reads, writes, first_fn; uint8_t used; } Reg;
#define NREG 8192
static Reg regs[NREG];
static unsigned nregs_used;

static Reg *reg(uint32_t a) {
    uint32_t h = (a * 2654435761u) >> 19;
    for (unsigned k = 0; k < NREG; k++) {
        Reg *r = &regs[(h + k) & (NREG - 1)];
        if (!r->used) { r->used = 1; r->addr = a; nregs_used++; return r; }
        if (r->addr == a) return r;
    }
    return &regs[0];
}

static const struct { uint32_t a; const char *name; } names[] = {
    {0x005F6800, "SB_C2DSTAT (ch2 DMA dest)"}, {0x005F6804, "SB_C2DLEN"}, {0x005F6808, "SB_C2DST (ch2 DMA start)"},
    {0x005F6810, "SB_SDSTAW"}, {0x005F6884, "SB_LMMODE0"}, {0x005F6888, "SB_LMMODE1"},
    {0x005F688C, "SB_FFST (FIFO status)"}, {0x005F6890, "SB_SFRES (soft reset)"}, {0x005F689C, "SB_SBREV"},
    {0x005F68A0, "SB_RBSPLT"}, {0x005F6900, "SB_ISTNRM (normal interrupt status)"},
    {0x005F6904, "SB_ISTEXT (external interrupt status)"}, {0x005F6908, "SB_ISTERR (error interrupt status)"},
    {0x005F6910, "SB_IML2NRM"}, {0x005F6914, "SB_IML2EXT"}, {0x005F6918, "SB_IML2ERR"},
    {0x005F6920, "SB_IML4NRM"}, {0x005F6924, "SB_IML4EXT"}, {0x005F6928, "SB_IML4ERR"},
    {0x005F6930, "SB_IML6NRM"}, {0x005F6934, "SB_IML6EXT"}, {0x005F6938, "SB_IML6ERR"},
    {0x005F6C04, "SB_MDSTAR (maple DMA address)"}, {0x005F6C10, "SB_MDTSEL"}, {0x005F6C14, "SB_MDEN"},
    {0x005F6C18, "SB_MDST (maple DMA start)"}, {0x005F6C80, "SB_MSYS"}, {0x005F6E8C, "SB_MDAPRO"},
    {0x005F7018, "GD alt status"}, {0x005F709C, "GD status/command"}, {0x005F7404, "SB_GDSTAR"},
    {0x005F7408, "SB_GDLEN"}, {0x005F740C, "SB_GDDIR"}, {0x005F7414, "SB_GDEN"}, {0x005F7418, "SB_GDST"},
    {0x005F74E4, "G1 unlock"}, {0x005F7800, "SB_ADSTAG (AICA DMA)"}, {0x005F7818, "SB_ADST (AICA DMA start)"},
    {0x005F7890, "SB_G2ID"}, {0x005F78A0, "SB_G2DSTO"}, {0x005F78A4, "SB_G2TRTO"},
    {0x005F7C00, "SB_PDSTAP (PVR DMA)"}, {0x005F7C18, "SB_PDST"},
    {0x005F8000, "PVR ID"}, {0x005F8004, "PVR REVISION"}, {0x005F8008, "PVR SOFTRESET"},
    {0x005F8014, "PVR STARTRENDER"}, {0x005F8020, "PVR PARAM_BASE"}, {0x005F8044, "PVR FB_R_CTRL"},
    {0x005F8048, "PVR FB_W_CTRL"}, {0x005F8050, "PVR FB_R_SOF1"}, {0x005F805C, "PVR FB_R_SIZE"},
    {0x005F80C8, "PVR SPG_HBLANK_INT"}, {0x005F80CC, "PVR SPG_VBLANK_INT"}, {0x005F80D0, "PVR SPG_CONTROL"},
    {0x005F80D4, "PVR SPG_HBLANK"}, {0x005F80D8, "PVR SPG_LOAD"}, {0x005F80DC, "PVR SPG_VBLANK"},
    {0x005F80E8, "PVR VO_CONTROL"}, {0x005F8108, "PVR PAL_RAM_CTRL"}, {0x005F810C, "PVR SPG_STATUS (beam)"},
    {0x005F8124, "PVR TA_OL_BASE"}, {0x005F8128, "PVR TA_ISP_BASE"}, {0x005F8140, "PVR TA_ALLOC_CTRL"},
    {0x005F8144, "PVR TA_LIST_INIT"}, {0x005F8160, "PVR TA_LIST_CONT"},
    {0x00702C00, "AICA ARMRST"}, {0x00710000, "RTC high"}, {0x00710004, "RTC low"},
    {0xFF000010, "MMUCR"}, {0xFF00001C, "CCR (cache control)"}, {0xFF000038, "QACR0"}, {0xFF00003C, "QACR1"},
    {0xFF800000, "BCR1"}, {0xFF800004, "BCR2"}, {0xFF80002C, "PCTRA"}, {0xFF800030, "PDTRA (port, cable type)"},
    {0xFFA00040, "DMAOR"}, {0xFFD00000, "ICR"}, {0xFFD00004, "IPRA"}, {0xFFD00008, "IPRB"}, {0xFFD0000C, "IPRC"},
    {0xFFD80000, "TOCR"}, {0xFFD80004, "TSTR (timer start)"}, {0xFFD80008, "TCOR0"}, {0xFFD8000C, "TCNT0"},
    {0xFFD80010, "TCR0"}, {0xFFD80014, "TCOR1"}, {0xFFD80018, "TCNT1"}, {0xFFD8001C, "TCR1"},
    {0xFFD80020, "TCOR2"}, {0xFFD80024, "TCNT2"}, {0xFFD80028, "TCR2"},
    {0xFFE80000, "SCIF SCSMR2"},
};

static const char *reg_name(uint32_t a) {
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) if (names[i].a == a) return names[i].name;
    if (a >= 0x00700000 && a < 0x00708000) return "AICA register";
    if (a >= 0x005F8000 && a < 0x005FA000) return "PowerVR register";
    if (a >= 0x005F7000 && a < 0x005F7100) return "GD-ROM drive register";
    if (a >= 0x005F6800 && a < 0x005F8000) return "system bus register";
    if (a >= 0xFF000000) return "SH-4 on-chip register";
    if (a >= 0x00600000 && a < 0x00700000) return "modem";
    return "";
}

/* ---- trace, polling detection ---------------------------------------------------------------- */
static FILE *trace;
static unsigned long ntrace;
#define TRACE_MAX 20000
static uint32_t poll_addr, poll_val;
static unsigned long poll_count;
static uint64_t vblanks;
static unsigned line;            /* PowerVR beam: 0..524 */
static uint64_t tmu_last[3];                 /* virtual cycle each timer channel was last brought up to date */

static void tr(SH4 *c, char rw, uint32_t a, uint32_t v, int size) {
    if (!trace || ntrace >= TRACE_MAX) return;
    ntrace++;
    fprintf(trace, "%c%d %08X %08X  fn %08X  %s\n", rw, size * 8, a, v, fn_of(c->pc ? c->pc : c->pr), reg_name(a));
}

void hw_init(void) {
    vram = calloc(1, 8 << 20);
    aram = calloc(1, 2 << 20);
    g_aram = aram;
    aica_init();
    flash = malloc(128 << 10);
    memset(flash, 0xFF, 128 << 10);
    char p[1200];
    snprintf(p, sizeof p, "%s/hw_trace.txt", g_dir);
    trace = fopen(p, "w");
    reg(0x005F811C)->val = 0xFF;                      /* PT_ALPHA_REF: only fully opaque texels punch through */
    for (int ch = 0; ch < 3; ch++) {                  /* reset values of the CPU timers */
        reg(0xFFD80008 + 12u * ch)->val = 0xFFFFFFFFu;
        reg(0xFFD8000C + 12u * ch)->val = 0xFFFFFFFFu;
    }
}

uint8_t *hw_flash(void) { return flash; }
uint64_t hw_vblanks(void) { return vblanks; }

uint32_t hw_get(uint32_t a) { return reg(a)->val; }
void hw_set(uint32_t a, uint32_t v) { reg(a)->val = v; }
void hw_raise(uint32_t ist, uint32_t bits) { reg(ist)->val |= bits; }

/* interrupts that real hardware raises some time after the request */
typedef struct { uint64_t at; uint32_t ist, bits; void (*fn)(void); } Later;
static Later later[64];
static int nlater;
extern uint64_t g_next_event;
static uint64_t frame_due;
static SH4 *cpu_for_later;
void hw_later(SH4 *c, uint32_t ist, uint32_t bits, uint32_t delay, void (*fn)(void)) {
    if (nlater >= 64) { if (fn) fn(); hw_raise(ist, bits); return; }
    later[nlater++] = (Later){c->cycles + delay, ist, bits, fn};
    cpu_for_later = c;
    if (c->cycles + delay < g_next_event) g_next_event = c->cycles + delay;
}

/* ---- events: the frame clock ------------------------------------------------------------------ */
#define FRAME_CYCLES 3333333ull         /* 200 MHz / 60 */
uint64_t g_next_event = FRAME_CYCLES;
static int in_vblank;

void hw_event(SH4 *c) {
    aica_sync(c);
    if (!frame_due) frame_due = FRAME_CYCLES;
    for (int i = 0; i < nlater;) {
        if (c->cycles >= later[i].at) {
            if (later[i].fn) later[i].fn();
            if (later[i].bits) hw_raise(later[i].ist, later[i].bits);
            later[i] = later[--nlater];
        } else i++;
    }
    g_next_event = frame_due;
    while (c->cycles >= g_next_event) {
        if (!in_vblank) {               /* VBlank in: bit 3 */
            in_vblank = 1;
            vblanks++;
            m1_frame(c);
            line = 480;
            hw_raise(0x005F6900, 1u << 3);
            g_next_event += FRAME_CYCLES / 10;
            frame_due = g_next_event;
        } else {                        /* VBlank out: bit 4 */
            in_vblank = 0;
            line = 0;
            hw_raise(0x005F6900, 1u << 4);
            g_next_event += FRAME_CYCLES - FRAME_CYCLES / 10;
            frame_due = g_next_event;
        }
    }
    for (int i = 0; i < nlater; i++) if (later[i].at < g_next_event) g_next_event = later[i].at;
    if (c->cycles + 200000 < g_next_event) g_next_event = c->cycles + 200000;   /* the AICA every 1 ms */
    sh4_check_irq(c);
}

void hw_tick(SH4 *c, uint32_t cycles) { (void)cycles; if (c->cycles >= g_next_event) hw_event(c); }

/* the beam moves one line per status read: enough for "wait until vblank" loops */
static uint32_t spg_status(void) {
    line = (line + 1) % 525;
    uint32_t v = line & 0x3FF;
    if (line >= 480) v |= 1u << 13;         /* vsync */
    if (line >= 480 || line < 20) v |= 1u << 11; /* blank */
    return v;
}

/* CPU timers count down with the virtual clock (peripheral clock = CPU / 4, prescaler from TCR). After a
 * reset TCOR and TCNT hold 0xFFFFFFFF, so a timer the game starts without loading counts down from there. */
static const unsigned tmu_div[8] = {4, 16, 64, 256, 1024, 1024, 1024, 1024};
static uint32_t tmu_read(SH4 *c, uint32_t a) {
    int ch = (int)((a - 0xFFD8000C) / 12);
    Reg *cnt = reg(a);
    if (reg(0xFFD80004)->val & (1u << ch)) {
        uint64_t period = 4ull * tmu_div[reg(0xFFD80010 + 12 * ch)->val & 7];
        uint64_t ticks = (c->cycles - tmu_last[ch]) / period;
        tmu_last[ch] += ticks * period;           /* keep the remainder for the next read */
        uint32_t cor = reg(0xFFD80008 + 12 * ch)->val;
        if (ticks > cnt->val) {
            uint64_t past = ticks - cnt->val - 1;   /* ticks after the first underflow */
            cnt->val = cor - (uint32_t)(past % (cor + 1ull));
            reg(0xFFD80010 + 12 * ch)->val |= 0x100;     /* underflow flag */
        } else cnt->val -= (uint32_t)ticks;
    }
    return cnt->val;
}

/* writes that restart a timer's clock: TSTR starting a channel, or a new count */
static void tmu_write(SH4 *c, uint32_t a, uint32_t old, uint32_t v) {
    if (a == 0xFFD80004) {
        for (int ch = 0; ch < 3; ch++)
            if ((v & ~old) & (1u << ch)) tmu_last[ch] = c->cycles;
    } else if (a >= 0xFFD8000C && a <= 0xFFD80024 && (a - 0xFFD8000C) % 12 == 0) {
        tmu_last[(a - 0xFFD8000C) / 12] = c->cycles;
    }
}

/* write generations of VRAM, per 4 KB page, and of the palette: the renderer's texture cache checks them */
static uint32_t page_gen[2048], vram_gen_clock = 1, pal_gen = 1;
uint8_t *hw_vram(void) { return vram; }
void hw_vram_touch(uint32_t lo, uint32_t hi) {
    vram_gen_clock++;
    for (uint32_t p = lo >> 12; p <= ((hi - 1) >> 12) && p < 2048; p++) page_gen[p] = vram_gen_clock;
}
uint32_t hw_vram_gen(uint32_t lo64, uint32_t hi64) {        /* a 64-bit area range lies in both banks */
    uint32_t g = 0, a = (lo64 & 0x7FFFFF) >> 1, b = ((hi64 & 0x7FFFFF) >> 1) + 4;
    if (hi64 - lo64 >= 0x800000u || b < a) { a = 0; b = 0x400000; }
    for (uint32_t p = a >> 12; p <= ((b - 1) >> 12) && p < 1024; p++) {
        if (page_gen[p] > g) g = page_gen[p];
        if (page_gen[p + 1024] > g) g = page_gen[p + 1024];
    }
    return g;
}
uint32_t hw_pal_gen(void) { return pal_gen; }

static uint32_t vram64(uint32_t o) {
    o &= 0x7FFFFF;
    return ((o >> 1) & 0x3FFFFC) | (o & 3) | ((o & 4) ? 0x400000 : 0);
}

static uint32_t arr_rd(const uint8_t *p, int size) {
    if (size == 1) return p[0];
    if (size == 2) { uint16_t v; memcpy(&v, p, 2); return v; }
    uint32_t v; memcpy(&v, p, 4); return v;
}
static void arr_wr(uint8_t *p, uint32_t v, int size) {
    if (size == 1) p[0] = (uint8_t)v;
    else if (size == 2) { uint16_t w = (uint16_t)v; memcpy(p, &w, 2); }
    else memcpy(p, &v, 4);
}

static unsigned long ta_bytes, tex_bytes;

static void poll_check(SH4 *c, uint32_t a, uint32_t v) {
    if (a == poll_addr && v == poll_val) {
        if (++poll_count > 200000) {
            char why[256];
            snprintf(why, sizeof why, "polling hardware register %08X (%s) for a change: it keeps reading %08X",
                     a, reg_name(a), v);
            m1_stop(c, why, c->pc);
        }
    } else { poll_addr = a; poll_val = v; poll_count = 0; }
}

uint32_t hw_rd(SH4 *c, uint32_t a, int size) {
    c->cycles += 20;
    if (a >= 0xE4000000u) {                                              /* SH-4 on-chip registers */
        Reg *r = reg(a);
        uint32_t v = r->val;
        if (a >= 0xFFD8000C && a <= 0xFFD80024 && (a - 0xFFD8000C) % 12 == 0) v = tmu_read(c, a);
        else if (a == 0xFF800030) v = (v & ~0x300u) | 0x300;             /* PDTRA: composite cable */
        r->reads++;
        if (!r->first_fn) r->first_fn = fn_of(c->pc);
        tr(c, 'R', a, v, size);
        if (!(a >= 0xFFD8000C && a <= 0xFFD80024)) poll_check(c, a, v);
        return v;
    }
    if (a >= 0xE0000000u) return sq[(a >> 5) & 1][(a >> 2) & 7];        /* store queues */
    if ((a & 0xFC000000u) == 0x7C000000u) return arr_rd(ocram + (a & 0x3FFF), size);
    uint32_t e = a & 0x1FFFFFFFu;
    if (e < 0x00200000u) return 0;                                       /* BIOS ROM (font) */
    if (e < 0x00220000u) return arr_rd(flash + (e & 0x1FFFF), size);    /* flash */
    if (e >= 0x00800000u && e < 0x01000000u) { aica_sync(c); return arr_rd(aram + (e & 0x1FFFFF), size); }
    if (e >= 0x00700000u && e < 0x00708000u) {
        uint32_t v = aica_sh4_read(c, e & 0x7FFF, size);
        Reg *r = reg(e); r->reads++; r->val = v;
        if (!r->first_fn) r->first_fn = fn_of(c->pc);
        tr(c, 'R', e, v, size);
        poll_check(c, e, v);
        return v;
    }
    if (e >= 0x04000000u && e < 0x08000000u) {
        if (e & 0x01000000u) return arr_rd(vram + (e & 0x7FFFFF), size);
        return arr_rd(vram + vram64(e), size);
    }
    Reg *r = reg(e);
    uint32_t v = r->val;
    switch (e) {
    case 0x005F8000: v = 0x17FD11DB; break;             /* PowerVR2 id */
    case 0x005F8004: v = 0x11; break;
    case 0x005F810C: v = spg_status(); break;
    case 0x005F689C: v = 0x0B; break;
    case 0x005F6900: v = (v & 0x3FFFFFFFu) | (reg(0x005F6904)->val ? 1u << 30 : 0) | (reg(0x005F6908)->val ? 1u << 31 : 0); break;
    case 0x005F688C: v = 0; break;                       /* FIFOs empty */
    case 0x005F7018: case 0x005F709C: v = 0x50; break;   /* GD drive ready, not busy */
    case 0x00710000: case 0x00710004: {                  /* RTC: seconds since 1950-01-01 */
        uint32_t s = (uint32_t)(time(NULL) + 631152000u);
        v = (e == 0x00710000) ? (s >> 16) : (s & 0xFFFF);
        break;
    }
    default: break;
    }
    r->reads++;
    if (!r->first_fn) r->first_fn = fn_of(c->pc);
    tr(c, 'R', e, v, size);
    if (e != 0x005F810C) poll_check(c, e, v);           /* the beam moves: never a stuck poll */
    return v;
}

static void sq_flush(SH4 *c, uint32_t a) {
    int n = (a >> 5) & 1;
    uint32_t qacr = reg(n ? 0xFF00003C : 0xFF000038)->val;
    uint32_t dst = ((qacr & 0x1C) << 24) | (a & 0x03FFFFE0u);
    for (int i = 0; i < 8; i++) wr32(c, dst + 4 * i, sq[n][i]);
}

void sh4_pref(SH4 *c, uint32_t a) {
    if (a >= 0xE0000000u && a < 0xE4000000u) sq_flush(c, a);
}

void hw_wr(SH4 *c, uint32_t a, uint32_t v, int size) {
    c->cycles += 20;
    poll_count = 0;
    if (a >= 0xE0000000u) {
        if (a < 0xE4000000u) { sq[(a >> 5) & 1][(a >> 2) & 7] = v; return; }
        Reg *r = reg(a);
        if (a >= 0xFFD80004u && a <= 0xFFD80024u) tmu_write(c, a, r->val, v);
        r->val = v; r->writes++;
        if (!r->first_fn) r->first_fn = fn_of(c->pc);
        tr(c, 'W', a, v, size);
        return;
    }
    if ((a & 0xFC000000u) == 0x7C000000u) { arr_wr(ocram + (a & 0x3FFF), v, size); return; }
    uint32_t e = a & 0x1FFFFFFFu;
    if (e < 0x00200000u) return;
    if (e < 0x00220000u) return;                                   /* flash writes go through the BIOS */
    if (e >= 0x00800000u && e < 0x01000000u) { aica_sync(c); arr_wr(aram + (e & 0x1FFFFF), v, size); return; }
    if (e >= 0x00700000u && e < 0x00708000u) {
        Reg *r = reg(e); r->writes++; r->val = v;
        if (!r->first_fn) r->first_fn = fn_of(c->pc);
        tr(c, 'W', e, v, size);
        aica_sh4_write(c, e & 0x7FFF, v, size);
        return;
    }
    if (e >= 0x04000000u && e < 0x08000000u) {
        uint32_t o = (e & 0x01000000u) ? (e & 0x7FFFFF) : vram64(e);
        arr_wr(vram + o, v, size);
        page_gen[o >> 12] = ++vram_gen_clock;
        return;
    }
    if (e >= 0x10000000u && e < 0x14000000u) {                    /* TA FIFO and texture paths */
        if (e < 0x10800000u) { ta_bytes += (unsigned)size; if (size == 4) pvr_ta_write(v); }
        else if (e < 0x11000000u) { if (size == 4) pvr_yuv_write(c, v); }             /* YUV converter */
        else if (e >= 0x11000000u && e < 0x12000000u) {
            uint32_t o = vram64(e);
            arr_wr(vram + o, v, size); tex_bytes += (unsigned)size;
            page_gen[o >> 12] = ++vram_gen_clock;
        }
        return;
    }
    Reg *r = reg(e);
    if (e == 0x005F6900 || e == 0x005F6908) r->val &= ~v;         /* interrupt status: write 1 to clear */
    else r->val = v;
    if (e == 0x005F8014) { r->writes++; pvr_start_render(c); return; }         /* STARTRENDER */
    if (e == 0x005F8144 && (v & 0x80000000u)) pvr_list_init();               /* TA_LIST_INIT */
    if (e == 0x005F8160 && (v & 0x80000000u)) pvr_list_cont();               /* TA_LIST_CONT */
    if ((e >= 0x005F9000 && e < 0x005FA000) || e == 0x005F8108) pal_gen++;    /* palette RAM, PAL_RAM_CTRL */
    if (e == 0x005F8148) pvr_yuv_setup(v, reg(0x005F814C)->val);               /* TA_YUV_TEX_BASE */
    if (e == 0x005F814C) pvr_yuv_setup(reg(0x005F8148)->val, v);               /* TA_YUV_TEX_CTRL */
    if (e == 0x005F7C18 && (v & 1)) { r->writes++; r->val = 1; pvr_dma(c); return; }   /* SB_PDST */
    if (e == 0x005F6808 && (v & 1)) { r->writes++; ch2_dma(c); return; }      /* SB_C2DST */
    if (e >= 0x005F7800 && e < 0x005F7880 && (e & 0x1F) == 0x18 && (v & 1)) {   /* SB_ADST/E1ST/E2ST/DDST */
        r->writes++; r->val = 1;
        g2_dma(c, (int)((e - 0x005F7800) >> 5));
        return;
    }
    if (e == 0x005F6C18 && (v & 1) && (reg(0x005F6C14)->val & 1)) {  /* SB_MDST: start maple DMA */
        r->writes++;
        maple_dma(c);
        return;
    }
    r->writes++;
    if (!r->first_fn) r->first_fn = fn_of(c->pc);
    tr(c, 'W', e, v, size);
}

/* PVR DMA: system RAM (PDSTAR) <-> PowerVR memory (PDSTAP), PDLEN bytes, PDDIR 1 = to RAM; end: ISTNRM bit 11 */
static unsigned long n_pvrdma, pvrdma_bytes;
static void pvr_dma_done(void) { reg(0x005F7C18)->val = 0; }
static void pvr_dma(SH4 *c) {
    if (!(reg(0x005F7C14)->val & 1)) { reg(0x005F7C18)->val = 0; return; }
    uint32_t pv = reg(0x005F7C00)->val & 0x1FFFFFE0u, ram = reg(0x005F7C04)->val & 0x1FFFFFE0u;
    uint32_t len = reg(0x005F7C08)->val & 0x00FFFFE0u, dir = reg(0x005F7C0C)->val & 1;
    for (uint32_t i = 0; i < len; i += 4) {
        if (dir) wr32(c, 0xA0000000u | (ram + i), rd32(c, 0xA0000000u | (pv + i)));
        else wr32(c, 0xA0000000u | (pv + i), rd32(c, 0xA0000000u | (ram + i)));
    }
    n_pvrdma++; pvrdma_bytes += len;
    reg(0x005F7C00)->val = pv + len;
    reg(0x005F7C04)->val = ram + len;
    hw_later(c, 0x005F6900, 1u << 11, 2000 + len / 4, pvr_dma_done);
}

/* G2 DMA, channels 0-3 (AICA, ext 1, ext 2, dev) at 005F7800 + 0x20 * ch: STAG (G2 address), STAR (system
 * RAM), LEN (bit 31: switch off when done), DIR (1: G2 -> RAM), TSEL, EN, ST, SUSP. Copies at once, signals
 * the end (ISTNRM bit 15 + ch) about as late as the 25 MB/s bus would */
static unsigned long n_g2[4], g2_bytes[4];
static void g2_done0(void) { reg(0x005F7818)->val = 0; }
static void g2_done1(void) { reg(0x005F7838)->val = 0; }
static void g2_done2(void) { reg(0x005F7858)->val = 0; }
static void g2_done3(void) { reg(0x005F7878)->val = 0; }
static void g2_dma(SH4 *c, int ch) {
    static void (*const done[4])(void) = {g2_done0, g2_done1, g2_done2, g2_done3};
    uint32_t b = 0x005F7800 + 0x20u * (uint32_t)ch;
    if (!(reg(b + 0x14)->val & 1)) { reg(b + 0x18)->val = 0; return; }     /* not enabled */
    uint32_t g2 = reg(b)->val & 0x1FFFFFE0u, ram = reg(b + 4)->val & 0x1FFFFFE0u;
    uint32_t lenr = reg(b + 8)->val, len = lenr & 0x7FFFFFE0u, dir = reg(b + 12)->val & 1;
    for (uint32_t i = 0; i < len; i += 4) {
        if (dir) wr32(c, 0xA0000000u | (ram + i), rd32(c, 0xA0000000u | (g2 + i)));
        else wr32(c, 0xA0000000u | (g2 + i), rd32(c, 0xA0000000u | (ram + i)));
    }
    n_g2[ch]++; g2_bytes[ch] += len;
    static FILE *g2log; static int g2log_init;                /* M1_G2DUMP=file: AICA-bound bytes, for checking audio */
    if (!g2log_init) { g2log_init = 1; const char *f = getenv("M1_G2DUMP"); if (f) g2log = fopen(f, "wb"); }
    if (g2log && !dir && ch == 0) {
        fprintf(g2log, "%08X %08X ", g2, len);
        for (uint32_t i = 0; i < len; i += 4) { uint32_t w = rd32(c, 0xA0000000u | (ram + i)); fwrite(&w, 4, 1, g2log); }
        fputc('\n', g2log);
    }
    reg(b)->val = g2 + len;
    reg(b + 4)->val = ram + len;
    if (lenr & 0x80000000u) reg(b + 0x14)->val = 0;
    hw_later(c, 0x005F6900, 1u << (15 + ch), 2000 + len * 8, done[ch]);
}

/* channel 2 DMA: RAM (DMAC SAR2, DMATCR2 x 32 bytes) to the TA, texture memory or VRAM */
static unsigned long n_ch2, ch2_bytes;
static void ch2_dma(SH4 *c) {
    uint32_t src = reg(0xFFA00020)->val, n = reg(0xFFA00028)->val * 32;
    uint32_t dst = reg(0x005F6800)->val, len = reg(0x005F6804)->val;
    if (!n) n = len;
    n_ch2++; ch2_bytes += n;
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t w = rd32(c, src + i);
        if ((dst & 0x1F800000u) == 0x10000000u) pvr_ta_write(w);        /* TA polygon path */
        else wr32(c, dst + i, w);                                        /* texture / VRAM paths */
    }
    reg(0x005F6800)->val = dst + n;
    reg(0x005F6804)->val = 0;
    reg(0x005F6808)->val = 0;
    reg(0xFFA00028)->val = 0;
    reg(0xFFA0002C)->val |= 2;                                           /* CHCR2: transfer end */
    hw_later(c, 0x005F6900, 1u << 19, 4000 + n / 8, NULL);               /* ch2 DMA end */
}

static int cmp_reg(const void *x, const void *y) {
    const Reg *a = x, *b = y;
    return (a->addr > b->addr) - (a->addr < b->addr);
}

void hw_report(FILE *out) {
    Reg *list = malloc(sizeof(Reg) * (nregs_used ? nregs_used : 1));
    unsigned k = 0;
    for (unsigned i = 0; i < NREG; i++) if (regs[i].used) list[k++] = regs[i];
    qsort(list, k, sizeof(Reg), cmp_reg);
    maple_report(out);
    pvr_report(out);
    pvr_yuv_report(out);
    display_report(out);
    fprintf(out, "PVR DMA: %lu transfers, %lu bytes\n", n_pvrdma, pvrdma_bytes);
    aica_report(out);
    fprintf(out, "ch2 DMA: %lu transfers, %lu bytes; G2 DMA: AICA %lu (%lu bytes), ext1 %lu, ext2 %lu, dev %lu\n",
            n_ch2, ch2_bytes, n_g2[0], g2_bytes[0], n_g2[1], n_g2[2], n_g2[3]);
    fprintf(out, "\n");
    fprintf(out, "registers the game keeps reading (more than 1000 reads, few writes):\n");
    for (unsigned i = 0; i < k; i++)
        if (list[i].reads > 1000 && list[i].writes * 100 < list[i].reads)
            fprintf(out, "  %08X  %u reads  last %08X  %s\n", list[i].addr, list[i].reads, list[i].val, reg_name(list[i].addr));
    fprintf(out, "\n");
    fprintf(out, "hardware registers touched: %u   (TA FIFO bytes %lu, texture path bytes %lu)\n", k, ta_bytes, tex_bytes);
    fprintf(out, "  address   reads    writes   last      first function  name\n");
    for (unsigned i = 0; i < k; i++)
        fprintf(out, "  %08X %8u %8u  %08X  %08X        %s\n", list[i].addr, list[i].reads, list[i].writes,
                list[i].val, list[i].first_fn, reg_name(list[i].addr));
    free(list);
    if (trace) fflush(trace);
}

uint32_t hw_vram64(uint32_t off) { return vram64(off); }
