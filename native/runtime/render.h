/* Dreamcast Studio native runtime: the PowerVR2 renderer (software). MIT licence. */
#ifndef RENDER_H
#define RENDER_H
#include <stdint.h>

/* a vertex as the Tile Accelerator hands it over: screen x, y in pixels, z = 1/w (bigger is nearer),
 * texture u, v (0..1 across the texture), base and offset colours as floats 0..1 (A, R, G, B) */
typedef struct { float x, y, z, u, v; float base[4], offs[4]; } RVtx;

/* polygon state from a header: the TA's parameter control word and the ISP/TSP, TSP and texture
 * control words, plus a user clip rectangle (pixels) when the header asks for one */
typedef struct {
    uint32_t pcw, isp, tsp, tcw;
    int clip;                 /* 0 none, 2 draw inside the rectangle, 3 draw outside */
    int cx0, cy0, cx1, cy1;
} RPoly;

/* a triangle strip: nv vertices from v0, drawn with poly */
typedef struct { int poly, v0, nv; } RStrip;

/* everything one STARTRENDER draws: strips per list type (0 opaque, 2 translucent, 4 punch-through;
 * the two modifier-volume lists are not drawn yet) */
typedef struct {
    RPoly *polys; int npolys, cpolys;
    RVtx *verts; int nverts, cverts;
    RStrip *strips[5]; int nstrips[5], cstrips[5];
} RList;

void render_list(const RList *l);
/* Windows CE games (d3d.c): the clear colour and depth to start the next render with, instead of the
 * background polygon in parameter memory (on = 0: back to the hardware's way) */
void render_set_background(int on, uint32_t argb, float depth);
void render_stats(char *buf, int n);

/* VRAM access for the renderer and the display (hw.c) */
uint8_t *hw_vram(void);
uint32_t hw_vram64(uint32_t off);                     /* 64-bit area offset -> offset in hw_vram() */
uint32_t hw_vram_gen(uint32_t phys_lo, uint32_t phys_hi);   /* newest write generation in a range */
uint32_t hw_pal_gen(void);
#endif
