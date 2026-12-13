/* Dreamcast Studio native runtime: glue between translated code and the runtime. MIT licence. */
#ifndef RT_H
#define RT_H
#include "sh4rt.h"

typedef void (*FnPtr)(SH4 *c);
typedef struct { uint32_t addr; FnPtr fn; } FnEntry;
/* one translated program (the boot program, or one it loads over itself later) */
typedef struct {
    const char *name;           /* file name on the disc */
    const char *image;          /* the bytes that were translated, in the native dir */
    uint32_t base, size;
    const uint32_t *head;       /* its first 256 words: how the runtime recognises it in RAM */
    const FnEntry *fns;
    const unsigned *nfns;
} Program;
extern const Program g_progs[];
extern const unsigned g_nprogs;
extern const FnEntry *g_fns;    /* the program in RAM now */
extern unsigned g_nfns;
extern int g_prog;

#define SPIN_LIMIT 50000000ull
extern uint64_t g_next_event;
void hw_event(SH4 *c);
extern uint32_t g_loop_pc;
#define LOOP(c, pc) do { (c)->cycles += 8; g_loop_pc = (pc); if ((c)->cycles >= g_next_event) hw_event(c); \
                         if (++(c)->loops > SPIN_LIMIT) sh4_spin((c), (pc)); } while (0)

static inline uint32_t canon_(uint32_t a) {
    if (a < 0xE0000000u && (a & 0x1C000000u) == 0x0C000000u) return 0x8C000000u | (a & 0x00FFFFFFu);
    return a;
}
/* tail jump: the target returns straight to our caller (PR is unchanged) */
static inline void sh4_jump(SH4 *c, uint32_t t) { sh4_call(c, t); }

void interp_init(void);
int interp_op(SH4 *c, uint32_t pc, uint32_t op);
void interp_run(SH4 *c, uint32_t pc);
#endif
