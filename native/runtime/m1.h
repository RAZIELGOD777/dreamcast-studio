/* Dreamcast Studio native runtime: shared declarations. MIT licence. */
#ifndef M1_H
#define M1_H
#include <stdio.h>
#include "sh4rt.h"

#define HLE_BASE  0x8C001000u   /* syscall stubs: vector 8C0000xx points at HLE_BASE + (xx - 0xB0) */
#define STOP_ADDR 0x8C00FFF0u   /* return address given to the boot program */

extern char g_dir[];
uint32_t fn_of(uint32_t pc);
__attribute__((noreturn)) void m1_stop(SH4 *c, const char *why, uint32_t at);

/* hw.c */
void hw_init(void);
void hw_tick(SH4 *c, uint32_t cycles);
uint64_t hw_vblanks(void);
void hw_report(FILE *out);
uint8_t *hw_flash(void);

uint32_t hw_get(uint32_t a);
void hle_cdda_sample(int16_t out[2]);   /* CD audio, one stereo sample at 44.1 kHz */
/* CD audio for Windows CE's CD-ROM driver: the disc's tracks and playing by track number */
int hle_cd_track(int i, int *num, uint32_t *lba, uint32_t *sectors, int *data);   /* i-th track; 0 past the end */
void hle_cd_play_tracks(int first, int last, int repeat);    /* repeat >= 15: for ever */
void hle_cd_stop(void);
int hle_cd_playing(void);
void hw_set(uint32_t a, uint32_t v);
void hw_raise(uint32_t ist, uint32_t bits);   /* ist: 0x005F6900 normal, 0x005F6904 external */
void sh4_check_irq(SH4 *c);
void threads_reset(void);
void hw_later(SH4 *c, uint32_t ist, uint32_t bits, uint32_t delay, void (*fn)(void));
void m1_frame(SH4 *c);           /* once per VBlank */
extern uint64_t g_irqs;

void threads_report(FILE *out);

/* hle.c */
void hle_init(const char *dir);
void hle_install_vectors(void);
void hle_syscall(SH4 *c, uint32_t addr);
void hle_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void hle_report(FILE *out);
#endif
