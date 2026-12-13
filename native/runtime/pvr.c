/* Dreamcast Studio native runtime: PowerVR2 signalling (no drawing yet). MIT licence.
 *
 * The game feeds the Tile Accelerator (TA) through store queues or ch2 DMA. Each 32-byte block
 * starts with a parameter control word (PCW): bits 31-29 the parameter type (0 end of list,
 * 1 user tile clip, 2 object list set, 4 polygon, 5 sprite, 6 modifier volume, 7 vertex),
 * bits 26-24 the list type (0 opaque, 1 opaque modifier, 2 translucent, 3 translucent modifier,
 * 4 punch-through). Some polygon headers and vertices are 64 bytes; which ones follows from the
 * last header's colour type, texture and volume bits. An end of list raises that list's
 * end-of-transfer interrupt; STARTRENDER raises the three render-done interrupts. M3 adds the
 * drawing itself on top of this parser. */
#include <stdio.h>
#include <string.h>
#include "sh4rt.h"
#include "rt.h"
#include "m1.h"
#include "pvr.h"

extern SH4 g_cpu;
#define g_ta_cpu (&g_cpu)
static uint32_t blk[16];
static int nw, need = 8;
static int list = -1;          /* list type of the current list, -1 between lists */
static int vert64;             /* vertices of the current header are 64 bytes */
static unsigned long n_lists[5], n_polys, n_verts, n_renders;
static const uint32_t list_end_bit[5] = {1u << 7, 1u << 8, 1u << 9, 1u << 10, 1u << 21};

static void param(void) {
    uint32_t pcw = blk[0], type = pcw >> 29;
    switch (type) {
    case 0:                                         /* end of list */
        if (list >= 0) { hw_later(g_ta_cpu, 0x005F6900, list_end_bit[list], 2000, NULL); n_lists[list]++; }
        list = -1;
        break;
    case 4: case 5: case 6: {                       /* global parameters */
        if (list < 0) list = (int)((pcw >> 24) & 7) % 5;
        uint32_t col = (pcw >> 4) & 3, tex = (pcw >> 3) & 1, vol = (pcw >> 6) & 1;
        if (type == 4) vert64 = (tex && col == 1) || (tex && vol);
        else vert64 = 1;                            /* sprites and modifier volumes */
        n_polys++;
        break;
    }
    case 7: n_verts++; break;
    default: break;
    }
}

/* size of the parameter that starts with this word */
static int param_words(uint32_t pcw) {
    uint32_t type = pcw >> 29, col = (pcw >> 4) & 3, off = (pcw >> 2) & 1, vol = (pcw >> 6) & 1;
    if (type == 4) return (col == 2 && (off || vol)) ? 16 : 8;
    if (type == 7) return vert64 ? 16 : 8;
    return 8;
}

void pvr_ta_write(uint32_t v) {
    if (nw == 0) need = param_words(v);
    blk[nw++] = v;
    if (nw >= need) { param(); nw = 0; }
}

void pvr_list_init(void) { nw = 0; list = -1; }

/* a render takes a few milliseconds on the hardware: about 1.5 ms here */
void pvr_start_render(SH4 *c) {
    n_renders++;
    hw_later(c, 0x005F6900, (1u << 0) | (1u << 1) | (1u << 2), 300000, NULL);
}

void pvr_report(FILE *out) {
    fprintf(out, "PowerVR: renders %lu; lists ended: opaque %lu, opaque mod %lu, translucent %lu, trans mod %lu, punch-through %lu; "
            "polygon headers %lu, vertices %lu\n", n_renders, n_lists[0], n_lists[1], n_lists[2], n_lists[3], n_lists[4], n_polys, n_verts);
}
