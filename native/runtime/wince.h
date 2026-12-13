/* Dreamcast Studio native runtime: Windows CE games (wince.c). MIT licence. */
#ifndef WINCE_H
#define WINCE_H
#include <stdio.h>
#include "sh4rt.h"
#define THUNK_BASE 0x7E000000u          /* import slots point here: a call lands in wince_api */
#define THUNK_END  0x7E008000u
extern int g_wince;
int wince_init(const char *dir);        /* 1 when the native dir holds a Windows CE program */
void wince_start(SH4 *c);
void wince_api(SH4 *c, uint32_t a);
uint32_t wince_call(SH4 *c, uint32_t fn, int n, const uint32_t *args);
uint32_t wince_thunk(const char *dll, const char *name, int ord);
void wince_report(FILE *out);
int wince_implicit(SH4 *c, uint32_t a);   /* 1 when a was an implicit kernel call (handled) */
#endif
