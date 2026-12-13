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
/* shared with the stand-ins for the system DLLs (d3d.c ...) */
#define WARG(n) ((n) < 4 ? c->r[4 + (n)] : rd32(c, c->r[15] + 4u * (n)))
uint32_t wce_alloc(uint32_t n);             /* zeroed memory in the program's heap */
void wce_free(uint32_t a);
uint8_t *wce_ptr(uint32_t a);               /* host pointer to program memory (NULL outside it) */
void wce_advance_ms(SH4 *c, uint32_t ms);   /* let virtual time pass (frames, VBlanks) */
uint32_t wce_time_ms(SH4 *c);
uint32_t wince_thunk_fn(const char *dll, const char *name, void (*fn)(SH4 *c), uint32_t ret);
void wce_DirectDrawCreate(SH4 *c);          /* d3d.c */
void d3d_report(FILE *out);
void wce_DirectInputCreateW(SH4 *c);
void wce_event_set(uint32_t handle);
void wce_DirectSoundCreate(SH4 *c);
void wce_DirectSoundEnumerateW(SH4 *c);
void dsound_report(FILE *out);
void dinput_report(FILE *out);
#endif
