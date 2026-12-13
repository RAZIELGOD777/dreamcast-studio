/* Dreamcast Studio native runtime: game threads on host coroutines. MIT licence.
 *
 * Many Dreamcast games switch threads with a setjmp/longjmp pair: "save" stores the registers
 * (stack pointer and return address included) in a context block, "restore" loads a block and
 * returns to where it was saved. Translated code keeps every SH-4 call on the host's C stack, so
 * each game thread gets its own host stack (a ucontext coroutine):
 *   - save(ctx) remembers which coroutine owns ctx, then runs the game's own save code;
 *   - restore(ctx) runs the game's own restore code (the CPU now holds the target's registers),
 *     then switches to the coroutine that owns ctx, or starts a new one for a context that was
 *     never saved (a new thread: it begins at the restored return address).
 * A coroutine that gets switched back to returns from its restore call; the caller sees that the
 * return address is not its own and resumes at the restored pc (sh4_ret_mismatch), which is where
 * the thread's save returned on the hardware.
 *
 * Hooked per game in Projects/<game>/native/hooks.txt:
 *   8c010ac8 thread_save
 *   8c010888 thread_restore */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include "sh4rt.h"
#include "rt.h"
#include "m1.h"

#define NCO 64
#define CO_STACK (4 << 20)
typedef struct { ucontext_t uc; char *stack; int used, depth, in_irq; uint32_t start; } Co;
static Co co[NCO];
static int cur;                                     /* 0 = the boot thread (the host's own stack) */
static struct { uint32_t ctx; int owner; } own[512];
static int nown;
static unsigned long nswitch;

extern int g_depth, g_in_irq;
extern SH4 g_cpu;

static int owner_of(uint32_t ctx) {
    for (int i = 0; i < nown; i++) if (own[i].ctx == ctx) return own[i].owner;
    return -1;
}
static void set_owner(uint32_t ctx, int o) {
    for (int i = 0; i < nown; i++) if (own[i].ctx == ctx) { own[i].owner = o; return; }
    if (nown < 512) { own[nown].ctx = ctx; own[nown].owner = o; nown++; }
}

static void co_main(void) {
    SH4 *c = &g_cpu;
    uint32_t start = co[cur].start;
    sh4_resume(c, start);
    char why[128];
    snprintf(why, sizeof why, "game thread %d (started at %08X) ran off its end", cur, start);
    m1_stop(c, why, c->pc);
}

static void switch_to(int o) {
    int me = cur;
    co[me].depth = g_depth; co[me].in_irq = g_in_irq;
    cur = o;
    g_depth = co[o].depth; g_in_irq = co[o].in_irq;
    nswitch++;
    swapcontext(&co[me].uc, &co[o].uc);
    /* back on this coroutine: the CPU holds our restored registers */
}

void thread_save(SH4 *c, FnPtr orig) {
    co[0].used = 1;
    set_owner(canon_(R(4)), cur);
    orig(c);
}

void thread_restore(SH4 *c, FnPtr orig) {
    uint32_t ctx = canon_(R(4));
    co[0].used = 1;
    orig(c);                                        /* registers now belong to the target */
    int o = owner_of(ctx);
    if (o == cur) return;                           /* same thread: plain longjmp, resumed by the caller */
    if (o < 0) {                                    /* never saved: a new thread */
        for (o = 1; o < NCO && co[o].used; o++) {}
        if (o >= NCO) m1_stop(c, "more than 64 game threads", c->pc);
        Co *n = &co[o];
        n->used = 1;
        if (!n->stack) n->stack = malloc(CO_STACK);
        getcontext(&n->uc);
        n->uc.uc_stack.ss_sp = n->stack;
        n->uc.uc_stack.ss_size = CO_STACK;
        n->uc.uc_link = NULL;
        n->start = c->pc;
        n->depth = 0; n->in_irq = 0;
        makecontext(&n->uc, co_main, 0);
        set_owner(ctx, o);
        hle_note("new game thread %d starts at %08X (context %08X, stack %08X)", o, c->pc, ctx, R(15));
    }
    switch_to(o);
}

/* a new program replaced the old one: its threads are gone; we continue on the host's own stack */
void threads_reset(void) {
    for (int i = 1; i < NCO; i++) co[i].used = 0;
    cur = 0;
    nown = 0;
}

void threads_report(FILE *out) {
    int n = 0;
    for (int i = 0; i < NCO; i++) n += co[i].used;
    fprintf(out, "game threads: %d, switches: %lu, current: %d\n", n, nswitch, cur);
    for (int i = 1; i < NCO; i++) if (co[i].used) fprintf(out, "  thread %d started at %08X\n", i, co[i].start);
}
