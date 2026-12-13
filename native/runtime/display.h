/* Dreamcast Studio native runtime: video output (screenshots, window). MIT licence. */
#ifndef DISPLAY_H
#define DISPLAY_H
#include <stdio.h>
#include "sh4rt.h"
void display_vblank(SH4 *c);
int display_png(const char *path);
void display_report(FILE *out);
#endif
