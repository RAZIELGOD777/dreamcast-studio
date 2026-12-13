/* Dreamcast Studio native runtime: maple bus. MIT licence. */
#ifndef MAPLE_H
#define MAPLE_H
#include <stdio.h>
#include <stdint.h>
#include "sh4rt.h"
typedef struct { uint16_t buttons; uint8_t rt, lt, jx, jy; } Pad;   /* buttons: 1 = pressed */
void maple_init(void);
void maple_dma(SH4 *c);
void maple_set_pad(int port, const Pad *p);
void maple_get_pad(int port, Pad *out);   /* with M1_PRESS presses applied */
void maple_report(FILE *out);
#endif
