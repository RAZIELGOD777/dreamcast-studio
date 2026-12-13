/* Dreamcast Studio native runtime: PowerVR2. MIT licence. */
#ifndef PVR_H
#define PVR_H
#include <stdio.h>
#include <stdint.h>
void pvr_ta_write(uint32_t v);
void pvr_list_init(void);
void pvr_list_cont(void);
#include "sh4rt.h"
void pvr_start_render(SH4 *c);
void pvr_report(FILE *out);
void pvr_yuv_setup(uint32_t base, uint32_t ctrl);
void pvr_yuv_write(SH4 *c, uint32_t v);
void pvr_yuv_report(FILE *out);
#endif
