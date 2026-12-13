/* Dreamcast Studio native runtime: video output (screenshots, window). MIT licence. */
#ifndef DISPLAY_H
#define DISPLAY_H
#include <stdio.h>
#include <stdint.h>
#include "sh4rt.h"
void display_vblank(SH4 *c);
int display_png(const char *path);
int write_png(const char *path, const uint32_t *argb, int w, int h, int alpha);
void display_report(FILE *out);
#endif
