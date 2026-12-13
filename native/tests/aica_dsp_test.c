/* Dreamcast Studio: a check of the AICA effects DSP. MIT licence.
 * Loads an echo program (input -> ring -> read back 1000 samples later -> output) and checks the delay
 * and level, plus the 16-bit ring float format. Build and run:
 *   gcc -O2 -I native/runtime native/tests/aica_dsp_test.c -lm -o /tmp/aica_dsp_test && /tmp/aica_dsp_test */
#include "aica.c"
#include <math.h>
char g_dir[1024] = ".";
uint64_t g_next_event;
uint32_t hw_get(uint32_t a) { (void)a; return 0; }
void hw_set(uint32_t a, uint32_t v) { (void)a; (void)v; }
void hle_cdda_sample(int16_t out[2]) { out[0] = out[1] = 0; }
/* one program step from its fields */
static void step(int st, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
    uint32_t b = 0x3400 + st * 16; W16(b, w0); W16(b + 4, w1); W16(b + 8, w2); W16(b + 12, w3);
}
int main(void) {
    static uint8_t ram[0x200000]; g_aram = ram;
    make_tables();
    /* float16 round trip */
    double worst = 0;
    for (int32_t v = -0x800000; v < 0x800000; v += 977) {
        int32_t r = from_float16(to_float16(v));
        double rel = fabs((double)(r - v)) / (fabs((double)v) + 2048.0);
        if (rel > worst) worst = rel;
    }
    printf("float16 round trip: worst error %.5f of the value\n", worst);
    /* echo: step 0 acc = MIXS0 * 1.0; step 1 write ring[MADRS0 + DEC]; step 3 read ring[MADRS1 + DEC];
       step 5 MEMS0 <- that read; step 6 acc = MEMS0 * 1.0; step 7 EFREG0 += acc of step 6 */
    W16(0x2804, 0x0020);                        /* ring 8K words at 0x10000 */
    W16(0x3200, 0); W16(0x3204, 1000);          /* MADRS */
    W16(0x3000 + 0 * 4, 0x7FF8); W16(0x3000 + 6 * 4, 0x7FF8);    /* COEF 4095/4096 */
    step(0, 0, 1u << 15 | 1u << 13 | 0x20 << 7, 1u << 1, 0);        /* X = MIXS0, Y = coef, no B */
    step(1, 0, 0, 1u << 14 | 1u << 1, 0u << 9);                 /* MWT, MASA 0 */
    step(3, 0, 0, 1u << 13 | 1u << 1, 1u << 9);                 /* MRD, MASA 1 */
    step(5, 0, 1u << 6 | 0 << 1, 1u << 1, 0);                   /* IWT -> MEMS0 */
    step(6, 0, 1u << 15 | 1u << 13 | 0 << 7, 1u << 1, 0);       /* X = MEMS0, Y = coef */
    step(7, 0, 0, 1u << 12 | 0 << 8 | 1u << 1, 0);              /* EWT EFREG0 */
    d_dirty = 1;
    static int32_t in[5000], out[5000];
    for (int t = 0; t < 5000; t++) {
        in[t] = (int32_t)(20000 * sin(t * 0.05) * (t < 2500));   /* 16-bit scale */
        d_mixs[0] = in[t] << 4;                                  /* 20-bit send */
        dsp_run();
        out[t] = d_efreg[0];
    }
    int best = -1; double best_err = 1e18;
    for (int lag = 990; lag <= 1010; lag++) {
        double e = 0; for (int t = 1100; t < 3000; t++) e += fabs((double)out[t] - in[t - lag]);
        if (e < best_err) { best_err = e; best = lag; }
    }
    double peak = 0; for (int t = 1100; t < 3000; t++) if (fabs((double)out[t]) > peak) peak = fabs((double)out[t]);
    printf("echo: delay %d samples, mean error %.1f, output peak %.0f (input peak 20000), %d steps\n",
           best, best_err / 1900, peak, d_last + 1);
    return best == 1000 && peak > 19900 ? 0 : 1;
}
