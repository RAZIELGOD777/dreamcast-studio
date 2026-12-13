/* Dreamcast Studio native runtime: loader, dispatcher and the M1 boot report. MIT licence.
 *
 * usage: game_m1 <native dir> [seconds]
 *   <native dir> holds ip.bin, 1st_read.bin, disc.img and toc.txt (written by build_native.py).
 * Runs the translated boot program headless and writes m1_report.txt there: where the boot got
 * to, which hardware it touched and what it is waiting for. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <setjmp.h>
#include "sh4rt.h"
#include "rt.h"
#include "m1.h"
#include "wince.h"
#include "maple.h"
#include "display.h"

uint8_t *g_ram;
SH4 g_cpu;
char g_dir[1024];
static volatile sig_atomic_t g_timeout;

/* ---- call bookkeeping ----------------------------------------------------------------------- */
#define RING 64
static uint32_t ring[RING];
static unsigned ring_pos;
#define STACK_MAX 4096
static uint32_t shadow[STACK_MAX];
int g_depth;
#define depth g_depth
#define MISS_MAX 512
static uint32_t misses[MISS_MAX], miss_pr[MISS_MAX];
static int miss_prog[MISS_MAX];
static unsigned nmiss;
static unsigned nmismatch;
static uint8_t *visited;        /* functions entered at least once, by index into g_fns */

/* ---- programs: the boot program may load another one over itself (a loader that copies the game to
 * 8C010000 and jumps there); each is translated separately and recognised by its first words ---- */
#define PROG_BASE 0x8C010000u
#define PROG_MAX 16
const FnEntry *g_fns;
unsigned g_nfns;
int g_prog = -1;
static uint8_t *visited_of[PROG_MAX];
static jmp_buf restart;
static unsigned nswitches;

static void select_prog(int p) {
    g_prog = p;
    g_fns = g_progs[p].fns;
    g_nfns = *g_progs[p].nfns;
    if (!visited_of[p]) visited_of[p] = calloc(g_nfns ? g_nfns : 1, 1);
    visited = visited_of[p];
}

static int prog_in_ram(SH4 *c) {
    int best = -1;
    unsigned best_n = 0;
    for (unsigned p = 0; p < g_nprogs; p++) {
        unsigned same = 0;
        for (unsigned i = 0; i < 256; i++) same += rd32(c, g_progs[p].base + 4 * i) == g_progs[p].head[i];
        if (same > best_n) { best_n = same; best = (int)p; }
    }
    return best_n >= 240 ? best : -1;           /* a loader may patch a few words */
}

/* a few loaders patch the program after copying it: keep what is in RAM, so the next build translates that */
static void check_image(SH4 *c, int p) {
    const Program *g = &g_progs[p];
    char path[1200];
    snprintf(path, sizeof path, "%s/%s", g_dir, g->image);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint8_t *img = malloc(g->size);
    size_t n = fread(img, 1, g->size, f);
    fclose(f);
    unsigned diff = 0;
    for (size_t i = 0; i < n; i++) diff += img[i] != g_ram[RAM_OFF(g->base) + i];
    free(img);
    if (!diff) return;
    snprintf(path, sizeof path, "%s/snap_%s", g_dir, g->name);
    if ((f = fopen(path, "wb"))) { fwrite(g_ram + RAM_OFF(g->base), 1, g->size, f); fclose(f); }
    hle_note("%s differs from its file in %u bytes after loading (patched by its loader): RAM written to snap_%s "
             "for the next build", g->name, diff, g->name);
}

static void check_program(SH4 *c, uint32_t a) {
    if (a != PROG_BASE) return;
    int p = prog_in_ram(c);
    if (p == g_prog) return;
    if (p < 0) {
        char path[1200];
        snprintf(path, sizeof path, "%s/snap_unknown.bin", g_dir);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(g_ram + RAM_OFF(PROG_BASE), 1, 0x00DD0000u, f); fclose(f); }
        m1_stop(c, "the game loaded a program this build has not translated at 8C010000 and jumped to it "
                "(RAM written to snap_unknown.bin; find its file on the disc and add it to native/progs)", a);
    }
    hle_note("program switch: %s -> %s", g_prog >= 0 ? g_progs[g_prog].name : "-", g_progs[p].name);
    int first = g_prog < 0;
    select_prog(p);
    check_image(c, p);
    if (first) return;
    nswitches++;
    longjmp(restart, 1);        /* the old program's call stack and threads are gone */
}

uint32_t g_loop_pc;
#define IRQ_RET 0x8C00FFE0u          /* SPC of an interrupt: returning there ends it */
extern int g_in_irq;

/* where the time goes: the function of the last backward branch, sampled every frame */
#define HOT 4096
static struct { uint32_t fn; uint32_t n; } hot[HOT];
static unsigned last_seen, stall_frames;
static unsigned count_seen(void);

static int fn_index(uint32_t a) {
    int lo = 0, hi = (int)g_nfns - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_fns[mid].addr == a) return mid;
        if (g_fns[mid].addr < a) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}

/* the function a pc belongs to (last entry at or below it) */
uint32_t fn_of(uint32_t pc) {
    pc = canon_(pc);
    int lo = 0, hi = (int)g_nfns - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_fns[mid].addr <= pc) { best = mid; lo = mid + 1; } else hi = mid - 1;
    }
    return best < 0 ? 0 : g_fns[best].addr;
}

static void note_miss(uint32_t a, uint32_t pr) {
    for (unsigned i = 0; i < nmiss; i++) if (misses[i] == a && miss_prog[i] == g_prog) return;
    if (nmiss < MISS_MAX) { miss_pr[nmiss] = pr; miss_prog[nmiss] = g_prog; misses[nmiss++] = a; }
}

/* M1_TREE=<addr>[,<max lines>]: log every call made under that function (arguments r4-r7, result r0)
 * to tree.txt in the native dir, for finding which step of a library call fails */
static uint32_t tree_fn;
static int tree_base = -1;
static long tree_left;
static FILE *tree_out;
static unsigned long long tree_after;       /* M1_TREE_AFTER=<frames>: start tracing only then */
/* M1_WATCH=<addr>,<addr>,...: log each call to these functions (frame, arguments, result) to watch.txt */
#define WATCH_MAX 64
static uint32_t watch[WATCH_MAX];
static int nwatch;
static FILE *watch_out;
static void watch_init(void) {
    const char *w = getenv("M1_WATCH");
    if (!w) return;
    while (*w && nwatch < WATCH_MAX) {
        char *e;
        watch[nwatch++] = canon_((uint32_t)strtoul(w, &e, 16));
        w = *e == ',' ? e + 1 : e;
        if (e == w && *w) break;
    }
    char path[1200];
    snprintf(path, sizeof path, "%s/watch.txt", g_dir);
    watch_out = fopen(path, "w");
}
static int watched(uint32_t a) {
    for (int i = 0; i < nwatch; i++) if (watch[i] == a) return 1;
    return 0;
}

static void tree_init(void) {
    watch_init();
    if (getenv("M1_TREE_AFTER")) tree_after = strtoull(getenv("M1_TREE_AFTER"), NULL, 10);
    const char *t = getenv("M1_TREE");
    if (!t) return;
    char *e;
    tree_fn = canon_((uint32_t)strtoul(t, &e, 16));
    tree_left = *e == ',' ? strtol(e + 1, NULL, 10) : 20000;
    char path[1200];
    snprintf(path, sizeof path, "%s/tree.txt", g_dir);
    tree_out = fopen(path, "w");
}

void sh4_call(SH4 *c, uint32_t target) {
    uint32_t a = canon_(target);
    c->calls++;
    c->loops = 0;
    c->cycles += 100;
    ring[ring_pos++ % RING] = a;
    if (g_timeout) m1_stop(c, "time limit reached", a);
    if (c->cycles >= g_next_event) hw_event(c);
    if (a >= THUNK_BASE && a < THUNK_END) {          /* Windows CE games: a system function */
        wince_api(c, a);
        c->pc = c->pr;
        return;
    }
    if (a >= 0xF0000000u && wince_implicit(c, a)) return;
    if (a >= HLE_BASE && a < HLE_BASE + 0x100) {      /* BIOS syscall vectors */
        hle_syscall(c, a);
        c->pc = c->pr;
        return;
    }
    if (a == STOP_ADDR) m1_stop(c, "the boot program returned", a);
    if (a >= 0x8C000000u && a < 0x8C008000u) {        /* BIOS RAM (below IP.BIN): treated as a plain return */
        hle_note("call into BIOS RAM %08X treated as a return", a);
        c->pc = c->pr;
        return;
    }
    check_program(c, a);
    if (depth >= STACK_MAX) m1_stop(c, "call stack overflow (runaway recursion)", a);
    shadow[depth++] = a;
    int tracing = 0;
    if (tree_out && tree_left > 0 && !g_in_irq && hw_vblanks() >= tree_after) {
        if (tree_base < 0 && a == tree_fn) tree_base = depth - 1;
        if (tree_base >= 0) {
            tracing = 1;
            tree_left--;
            fprintf(tree_out, "%*s%08X(%08X, %08X, %08X, %08X) from %08X\n", 2 * (depth - 1 - tree_base), "",
                    a, c->r[4], c->r[5], c->r[6], c->r[7], c->pr);
        }
    }
    int w = watch_out && watched(a);
    if (w) fprintf(watch_out, "frame %llu%s: %08X(%08X, %08X, %08X, %08X) from %08X\n", (unsigned long long)hw_vblanks(),
                   g_in_irq ? " (irq)" : "", a, c->r[4], c->r[5], c->r[6], c->r[7], c->pr);
    int k = fn_index(a);
    if (k >= 0) {
        visited[k] = 1;
        g_fns[k].fn(c);
    } else {
        note_miss(a, c->pr);
        interp_run(c, a);
    }
    depth--;
    if (w) fprintf(watch_out, "    %08X -> %08X\n", a, c->r[0]);
    if (tracing) {
        fprintf(tree_out, "%*s-> %08X\n", 2 * (depth - tree_base) + 2, "", c->r[0]);
        if (depth == tree_base) { tree_base = -1; fflush(tree_out); }
    }
}

/* M1_PEEK=<addr>,...: log each change of these 32-bit words, with the frame, to peek.txt */
static uint32_t peek_addr[16], peek_last[16];
static int npeek = -1;
static FILE *peek_out;
static void peek_frame(SH4 *c) {
    if (npeek < 0) {
        npeek = 0;
        const char *s = getenv("M1_PEEK");
        while (s && *s && npeek < 16) {
            char *e; peek_addr[npeek] = (uint32_t)strtoul(s, &e, 16);
            if (e == s) break;
            peek_last[npeek] = ~rd32(c, peek_addr[npeek]); npeek++;
            s = *e == ',' ? e + 1 : e;
        }
        if (npeek) peek_out = fopen("peek.txt", "w");
    }
    for (int i = 0; i < npeek; i++) {
        uint32_t v = rd32(c, peek_addr[i]);
        if (v != peek_last[i] && peek_out) {
            fprintf(peek_out, "frame %llu: %08X = %08X\n", (unsigned long long)hw_vblanks(), peek_addr[i], v);
            fflush(peek_out);
        }
        peek_last[i] = v;
    }
}

void m1_frame(SH4 *c) {
    peek_frame(c);
    display_vblank(c);
    uint32_t f = fn_of(g_loop_pc);
    for (unsigned i = 0; i < HOT; i++) {
        if (hot[i].fn == f) { hot[i].n++; break; }
        if (!hot[i].fn) { hot[i].fn = f; hot[i].n = 1; break; }
    }
    unsigned seen = count_seen();
    static long stall_limit = -1;
    if (stall_limit < 0) stall_limit = getenv("M1_STALL") ? atol(getenv("M1_STALL"))
                                     : getenv("M1_WINDOW") ? 0 : 600;   /* 0: never; a window never stops by itself */
    if (seen != last_seen) { last_seen = seen; stall_frames = 0; }
    else if (stall_limit && ++stall_frames >= (unsigned)stall_limit) {
        char why[200];
        snprintf(why, sizeof why, "no new code has run for %ld frames (%ld s of game time): the game is "
                 "waiting in %08X (see the hot spots and polled registers below)", stall_limit, stall_limit / 60, f);
        m1_stop(c, why, g_loop_pc);
    }
}

void sh4_resume(SH4 *c, uint32_t pc) {
    uint32_t a = canon_(pc);
    if (a == IRQ_RET) return;       /* an exception return reached from deeper down: unwind to sh4_check_irq */
    if (a >= THUNK_BASE && a < THUNK_END) { wince_api(c, a); c->pc = c->pr; return; }
    if (a >= 0xF0000000u && wince_implicit(c, a)) return;
    check_program(c, a);
    int k = fn_index(a);
    if (k >= 0) { g_fns[k].fn(c); return; }
    interp_run(c, a);
}

void sh4_ret_mismatch(SH4 *c, uint32_t expected) {
    if (nmismatch++ < 32)
        hle_note("return to %08X where %08X was expected (in %08X)", c->pc, expected, fn_of(expected - 4));
    sh4_resume(c, c->pc);
}

void sh4_spin(SH4 *c, uint32_t pc) {
    char why[256];
    snprintf(why, sizeof why, "a loop in %08X (at %08X) ran %llu times without calling anything: "
             "it is waiting for memory that hardware or an interrupt would change",
             fn_of(pc), pc, (unsigned long long)SPIN_LIMIT);
    m1_stop(c, why, pc);
}

void sh4_unimpl(SH4 *c, uint32_t pc, uint32_t op) {
    char why[128];
    snprintf(why, sizeof why, "undefined or misplaced instruction %04X at %08X", op, pc);
    m1_stop(c, why, pc);
}

void sh4_trapa(SH4 *c, uint32_t imm, uint32_t pc) {
    (void)c;
    hle_note("trapa #%u at %08X ignored", imm, pc);
}

void sh4_sleep(SH4 *c, uint32_t pc) {
    (void)pc;
    c->cycles += 2000;
    hw_tick(c, 2000);
}

static uint32_t imask_fn, imask_caller, imask_pr;          /* who last masked all interrupts (IMASK 15) */
static unsigned long long imask_frame;
static struct mh { uint32_t fn, pr; unsigned long long frame; uint32_t from; } mhist[8];
static unsigned nmhist;
void sh4_set_sr(SH4 *c, uint32_t v) {
    uint32_t old = c->sr;
    if (((v >> 4) & 15) == 15 && ((old >> 4) & 15) != 15 && !(v & SR_BL)) {
        imask_fn = depth ? shadow[depth - 1] : 0;
        imask_caller = depth > 1 ? shadow[depth - 2] : 0;
        imask_frame = hw_vblanks();
        imask_pr = c->pr;
        if (!nmhist || mhist[(nmhist - 1) % 8].pr != c->pr)
            mhist[nmhist++ % 8] = (struct mh){imask_fn, c->pr, imask_frame, (old >> 4) & 15};
    }
    c->t = v & 1; c->s = (v >> 1) & 1; c->q = (v >> 8) & 1; c->m = (v >> 9) & 1;
    c->sr = v & ~0x303u;
    /* lowering IMASK or clearing BL lets a pending interrupt in at once: check at the next call or loop */
    if ((((c->sr >> 4) & 15) < ((old >> 4) & 15)) || ((old & SR_BL) && !(c->sr & SR_BL))) g_next_event = 0;
    if ((old ^ c->sr) & SR_RB) {                      /* swap register banks */
        for (int i = 0; i < 8; i++) { uint32_t x = c->r[i]; c->r[i] = c->rbank[i]; c->rbank[i] = x; }
    }
}

/* ---- interrupts ---------------------------------------------------------------------------- */
uint64_t g_irqs;
int g_in_irq;
#define in_irq g_in_irq

/* Holly routes its interrupt status to IRL levels 6, 4 and 2 through the IML masks */
static int holly_level(uint32_t *intevt) {
    static const struct { int level; uint32_t evt, nrm, ext, err; } lv[3] = {
        {6, 0x320, 0x005F6930, 0x005F6934, 0x005F6938},
        {4, 0x360, 0x005F6920, 0x005F6924, 0x005F6928},
        {2, 0x3A0, 0x005F6910, 0x005F6914, 0x005F6918}};
    uint32_t nrm = hw_get(0x005F6900), ext = hw_get(0x005F6904), err = hw_get(0x005F6908);
    for (int i = 0; i < 3; i++)
        if ((nrm & hw_get(lv[i].nrm)) || (ext & hw_get(lv[i].ext)) || (err & hw_get(lv[i].err))) {
            *intevt = lv[i].evt;
            return lv[i].level;
        }
    return 0;
}

/* take a pending interrupt the way the SH-4 does: SSR/SPC/SGR saved, BL/MD/RB set, INTEVT
 * written, execution at VBR + 0x600; the handler's rte comes back here */
static unsigned long long g_last_irq_frame;
static unsigned n_deferred;
static int holly_level(uint32_t *intevt);
static void irq_report(FILE *out, SH4 *c) {
    uint32_t evt = 0;
    for (unsigned i = nmhist > 8 ? nmhist - 8 : 0; i < nmhist; i++)
        fprintf(out, "  IMASK %u -> 15 in %08X (pr %08X), frame %llu\n", mhist[i % 8].from, mhist[i % 8].fn,
                mhist[i % 8].pr, mhist[i % 8].frame);
    int level = holly_level(&evt);
    fprintf(out, "interrupts: last taken in frame %llu; now in_irq %d, SR.BL %d, IMASK %u, pending Holly level %d (INTEVT %03X); "
            "ISTNRM %08X ISTEXT %08X; IMASK last set to 15 in %08X (called from %08X, pr %08X), frame %llu\n", g_last_irq_frame, in_irq, !!(c->sr & SR_BL), (c->sr >> 4) & 15, level, evt,
            hw_get(0x005F6900), hw_get(0x005F6904), imask_fn, imask_caller, imask_pr, imask_frame);
}

void sh4_check_irq(SH4 *c) {
    if (in_irq || (c->sr & SR_BL) || g_wince) return;     /* Windows CE games: no kernel to take interrupts */
    uint32_t evt;
    int level = holly_level(&evt);
    if (!level || level <= (int)((c->sr >> 4) & 15)) return;
    in_irq = 1;
    g_irqs++;
    g_last_irq_frame = hw_vblanks();
    uint32_t saved_pc = c->pc;
    c->ssr = sh4_get_sr(c);
    c->spc = IRQ_RET;
    c->sgr = c->r[15];
    sh4_set_sr(c, sh4_get_sr(c) | SR_MD | SR_BL | SR_RB);
    hw_set(0xFF000028, evt);                 /* INTEVT */
    sh4_resume(c, c->vbr + 0x600);
    /* a kernel may rte somewhere else first (a deferred reschedule that re-enters its dispatcher with the
     * saved SSR/SPC): follow it until the exception really returns */
    for (int hops = 0; c->pc != IRQ_RET; hops++) {
        if (hops == 64) { hle_note("interrupt %03X handler never returned (at %08X)", evt, c->pc); break; }
        if (hops == 0 && n_deferred++ < 8) hle_note("interrupt %03X handler continued at %08X before returning", evt, c->pc);
        in_irq = 0;                 /* the rte left exception mode: this is ordinary code, interrupts may come */
        sh4_resume(c, c->pc);
    }
    c->pc = saved_pc;
    c->loops = 0;
    in_irq = 0;
}

void sh4_set_fpscr(SH4 *c, uint32_t v) {
    if ((c->fpscr ^ v) & FPSCR_FR) {
        for (int i = 0; i < 16; i++) { uint32_t x = c->fr[i]; c->fr[i] = c->xf[i]; c->xf[i] = x; }
    }
    c->fpscr = v & 0x003FFFFFu;
}

/* ---- the report ------------------------------------------------------------------------------ */
static unsigned count_seen(void) {
    unsigned seen = 0;
    for (unsigned i = 0; i < g_nfns; i++) seen += visited[i];
    return seen;
}

void m1_stop(SH4 *c, const char *why, uint32_t at) {
    char path[1200];
    snprintf(path, sizeof path, "%s/m1_report.txt", g_dir);
    FILE *f = fopen(path, "w");
    FILE *outs[2] = {stderr, f};
    for (int o = 0; o < 2; o++) {
        FILE *out = outs[o];
        if (!out) continue;
        fprintf(out, "== Dreamcast Studio M1 boot report ==\n");
        fprintf(out, "stopped: %s\n", why);
        fprintf(out, "program: %s (%u program switches)\n", g_prog >= 0 ? g_progs[g_prog].name : "-", nswitches);
        fprintf(out, "at %08X (function %08X)\n", at, fn_of(at));
        unsigned seen = 0;
        for (unsigned i = 0; i < g_nfns; i++) seen += visited[i];
        fprintf(out, "calls: %llu   functions run: %u of %u translated   virtual cycles: %llu   frames (vblanks): %llu   interrupts taken: %llu\n",
                (unsigned long long)c->calls, seen, g_nfns, (unsigned long long)c->cycles,
                (unsigned long long)hw_vblanks(), (unsigned long long)g_irqs);
        fprintf(out, "\nhot spots (function of the running loop, sampled once per frame):\n");
        for (int pass = 0; pass < 5; pass++) {
            int best = -1;
            for (int i = 0; i < HOT && hot[i].fn; i++)
                if (hot[i].n && (best < 0 || hot[i].n > hot[best].n)) best = i;
            if (best < 0) break;
            fprintf(out, "  %08X  %u frames\n", hot[best].fn, hot[best].n);
            hot[best].n = 0;
        }
        fprintf(out, "\ncall stack (outermost first):\n");
        for (int i = 0; i < depth; i++) fprintf(out, "  %08X\n", shadow[i]);
        fprintf(out, "\nlast calls (oldest first):\n ");
        for (unsigned i = 0; i < RING; i++) {
            uint32_t a = ring[(ring_pos + i) % RING];
            if (a) fprintf(out, " %08X", a);
        }
        fprintf(out, "\n\nregisters: pc %08X pr %08X sr %08X fpscr %08X gbr %08X vbr %08X\n",
                c->pc, c->pr, sh4_get_sr(c), c->fpscr, c->gbr, c->vbr);
        for (int i = 0; i < 16; i++) fprintf(out, " r%-2d %08X%s", i, c->r[i], (i % 4 == 3) ? "\n" : "");
        fprintf(out, "\ncode run by the interpreter (not found statically; add to extra_entries.txt): %u\n", nmiss);
        for (unsigned i = 0; i < nmiss; i++)
            fprintf(out, "  %08X  in %s (called with pr %08X)\n", misses[i],
                    miss_prog[i] >= 0 ? g_progs[miss_prog[i]].name : "IP.BIN", miss_pr[i]);
        fprintf(out, "\n");
        {   /* M1_DUMP="addr:words[,addr:words]": RAM words for investigations */
            const char *d = getenv("M1_DUMP");
            while (d && *d) {
                unsigned long a = strtoul(d, (char **)&d, 16), n = 16;
                if (*d == ':') n = strtoul(d + 1, (char **)&d, 10);
                fprintf(out, "dump %08lX:", a);
                for (unsigned long i = 0; i < n; i++) fprintf(out, "%s%08X", i % 8 ? " " : "\n  ", rd32(c, (uint32_t)(a + 4 * i)));
                fprintf(out, "\n\n");
                if (*d == ',') d++; else break;
            }
        }
        irq_report(out, c);
        threads_report(out);
        fprintf(out, "\n");
        hle_report(out);
        wince_report(out);
        fprintf(out, "\n");
        hw_report(out);
    }
    if (f) fclose(f);
    if (tree_out) fclose(tree_out);
    if (watch_out) fclose(watch_out);
    /* suggestions for the next translation */
    snprintf(path, sizeof path, "%s/m1_misses.txt", g_dir);
    if ((f = fopen(path, "w"))) {
        for (unsigned i = 0; i < nmiss; i++)
            fprintf(f, "%s %08x\n", g_progs[miss_prog[i] >= 0 ? miss_prog[i] : 0].name, misses[i]);
        fclose(f);
    }
    fflush(stderr);
    _exit(0);
}

static void on_alarm(int sig) { (void)sig; g_timeout = 1; }

static long load(const char *name, uint32_t addr, long max) {
    char path[1200];
    snprintf(path, sizeof path, "%s/%s", g_dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "missing %s\n", path); exit(1); }
    long n = (long)fread(g_ram + RAM_OFF(addr), 1, (size_t)max, f);
    fclose(f);
    return n;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <native dir> [seconds]\n", argv[0]); return 1; }
    snprintf(g_dir, sizeof g_dir, "%s", argv[1]);
    int seconds = argc > 2 ? atoi(argv[2]) : 30;
    g_ram = calloc(1, 16 << 20);
    select_prog(0);
    g_prog = -1;                    /* recognised for real when the bootstrap jumps to 8C010000 */
    interp_init();
    tree_init();
    hw_init();
    maple_init();
    hle_init(g_dir);

    if (wince_init(g_dir)) {
        /* a Windows CE game: no BIOS boot; the runtime loads the program and stands in for the system */
        SH4 *c = &g_cpu;
        memset(c, 0, sizeof *c);
        select_prog(0);
        signal(SIGALRM, on_alarm);
        if (seconds > 0) alarm((unsigned)seconds);
        fprintf(stderr, "M1: %u functions translated; running %d s\n", g_nfns, seconds);
        wince_start(c);
        m1_stop(c, "the program returned", c->pc);
    }

    /* RAM as the BIOS leaves it: IP.BIN at 8C008000, the boot program at 8C010000, syscall vectors */
    load("ip.bin", 0x8C008000u, 0x8000);
    long n = load("1st_read.bin", 0x8C010000u, (16 << 20) - 0x10000);
    hle_install_vectors();

    SH4 *c = &g_cpu;
    memset(c, 0, sizeof *c);
    c->r[15] = 0x8D000000u;
    sh4_set_sr(c, 0x400000F0u);
    c->fpscr = 0x00040001u;
    c->vbr = 0x8C000000u;
    c->pr = STOP_ADDR;
    /* the BIOS hands over to IP.BIN's system bootstrap at 8C00E000 (stack, VBR, SR, FPSCR), which
     * jumps to the boot program at 8C010000; run it as it is, in the interpreter */
    fprintf(stderr, "M1: %ld byte boot program, %u programs translated (%u functions in the first); running %d s\n",
            n, g_nprogs, g_nfns, seconds);
    signal(SIGALRM, on_alarm);
    if (seconds > 0) alarm((unsigned)seconds);              /* 0: run until stopped */
    if (setjmp(restart)) {
        /* a program switch: start the new program where its loader sent it */
        g_depth = 0;
        g_in_irq = 0;
        stall_frames = 0;
        threads_reset();
        sh4_resume(c, PROG_BASE);
        m1_stop(c, "the program returned", c->pc);
    }
    sh4_call(c, 0x8C00E000u);
    m1_stop(c, "the boot program returned", c->pc);
    return 0;
}
