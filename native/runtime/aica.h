/* Dreamcast Studio native runtime: AICA (ARM7 and registers). MIT licence. */
#ifndef AICA_H
#define AICA_H
#include <stdio.h>
#include <stdint.h>
#include "sh4rt.h"
extern uint8_t *g_aram;
void aica_init(void);
void aica_sync(SH4 *c);
uint32_t aica_sh4_read(SH4 *c, uint32_t off, int size);
void aica_sh4_write(SH4 *c, uint32_t off, uint32_t v, int size);
void aica_report(FILE *out);
void aica_audio_enable(int on);
int aica_audio_take(int16_t *out, int max_frames);
/* called once per 44.1 kHz output sample after the AICA's own mix; adds to it (16-bit sample units).
 * mixing = 0 when nobody listens: only the play positions need to move. */
extern void (*aica_extra_mix)(float *l, float *r, int mixing);
/* levels a sound driver would set when the game has none of its own (Windows CE games): master
 * volume full, CD audio inputs full, left and right */
void aica_default_levels(void);
#endif
