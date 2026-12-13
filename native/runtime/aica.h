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
#endif
