/* Dreamcast Studio native runtime: PowerVR2 Tile Accelerator input and render start. MIT licence.
 *
 * The game feeds the Tile Accelerator (TA) through store queues or ch2 DMA. Each 32-byte block
 * starts with a parameter control word (PCW): bits 31-29 the parameter type (0 end of list,
 * 1 user tile clip, 2 object list set, 4 polygon, 5 sprite, 6 modifier volume, 7 vertex),
 * bits 26-24 the list type (0 opaque, 1 opaque modifier, 2 translucent, 3 translucent modifier,
 * 4 punch-through), bit 28 on a vertex ends a strip, bits 6-0 on a header: two volumes, colour type
 * (0 packed, 1 float, 2 intensity, 3 intensity with the previous face colour), texture, offset
 * colour, Gouraud, 16-bit UV. Some headers and vertices are 64 bytes; which ones follows from those
 * bits. Headers and vertices are collected into a display list per parameter buffer (TA_ISP_BASE);
 * STARTRENDER draws the one at PARAM_BASE (render.c). An end of list raises that list's
 * end-of-transfer interrupt; the render raises the three render-done interrupts. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sh4rt.h"
#include "rt.h"
#include "m1.h"
#include "pvr.h"
#include "render.h"

extern SH4 g_cpu;
#define g_ta_cpu (&g_cpu)
static uint32_t blk[16];
static int nw, need = 8;
static int list = -1;          /* list type of the current list, -1 between lists */
static int vert64;             /* vertices of the current header are 64 bytes */
static unsigned long n_lists[5], n_polys, n_verts, n_renders, n_unmatched, n_modvol, n_shadowbit, n_twovol;
static const uint32_t list_end_bit[5] = {1u << 7, 1u << 8, 1u << 9, 1u << 10, 1u << 21};

/* display lists, one per parameter buffer */
#define NDL 4
static RList dl[NDL];
static uint32_t dl_key[NDL];
static unsigned long dl_age[NDL], dl_clock;
static int cur = -1;           /* list being filled */

/* state of the current header */
static int h_col, h_tex, h_uv16, h_vol, h_sprite, h_poly = -1, strip_v0 = -1;
static float face_base[4] = {1, 1, 1, 1}, face_offs[4];
static int uclip, ucx0, ucy0, ucx1, ucy1;

static float f32(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static void unpack(uint32_t c, float out[4]) {
    out[0] = (float)(c >> 24) / 255.f; out[1] = (float)((c >> 16) & 255) / 255.f;
    out[2] = (float)((c >> 8) & 255) / 255.f; out[3] = (float)(c & 255) / 255.f;
}
static void uv16(uint32_t w, float *u, float *v) { *u = f32(w & 0xFFFF0000u); *v = f32(w << 16); }

#define GROW(arr, n, cap) do { if ((n) >= (cap)) { (cap) = (cap) ? (cap) * 2 : 1024; \
    (arr) = realloc((arr), (size_t)(cap) * sizeof *(arr)); } } while (0)

static RList *cl(void) { return cur >= 0 ? &dl[cur] : NULL; }

static void close_strip(void) {
    RList *l = cl();
    if (!l || strip_v0 < 0 || list < 0 || h_poly < 0) { strip_v0 = -1; return; }
    int nv = l->nverts - strip_v0;
    if (nv >= 3) {
        GROW(l->strips[list], l->nstrips[list], l->cstrips[list]);
        l->strips[list][l->nstrips[list]++] = (RStrip){h_poly, strip_v0, nv};
    }
    strip_v0 = -1;
}

static RVtx *new_vert(void) {
    RList *l = cl();
    if (l->nverts > 4000000) return NULL;                      /* a list that never ends: stop growing */
    GROW(l->verts, l->nverts, l->cverts);
    if (strip_v0 < 0) strip_v0 = l->nverts;
    RVtx *v = &l->verts[l->nverts++];
    memset(v, 0, sizeof *v);
    return v;
}

static void intensity(RVtx *v, float bi, float oi) {
    v->base[0] = face_base[0];
    for (int k = 1; k < 4; k++) v->base[k] = face_base[k] * bi;
    v->offs[0] = face_offs[0];
    for (int k = 1; k < 4; k++) v->offs[k] = face_offs[k] * oi;
}

static void header(uint32_t type) {
    RList *l = cl();
    close_strip();
    uint32_t pcw = blk[0];
    h_sprite = type == 5;
    h_col = (int)((pcw >> 4) & 3); h_tex = (pcw >> 3) & 1; h_uv16 = pcw & 1; h_vol = (pcw >> 6) & 1;
    if (type == 6 || !l) { h_poly = -1; return; }              /* modifier volumes: not drawn yet */
    GROW(l->polys, l->npolys, l->cpolys);
    RPoly *p = &l->polys[l->npolys];
    p->pcw = pcw; p->isp = blk[1]; p->tsp = blk[2]; p->tcw = blk[3];
    p->clip = (int)((pcw >> 16) & 3);
    p->cx0 = ucx0; p->cy0 = ucy0; p->cx1 = ucx1; p->cy1 = ucy1;
    if (p->clip < 2) p->clip = 0;
    if (h_sprite) {
        unpack(blk[4], face_base);
        unpack(blk[5], face_offs);
        p->pcw |= 1u << 1;                                     /* sprites: one colour, drawn as Gouraud */
    } else if (h_col == 2) {
        int big = (h_tex && h_vol) || ((pcw >> 2) & 1);        /* 64-byte header */
        if (big && !h_vol) {
            for (int k = 0; k < 4; k++) face_base[k] = f32(blk[8 + k]);
            for (int k = 0; k < 4; k++) face_offs[k] = f32(blk[12 + k]);
        } else {
            for (int k = 0; k < 4; k++) face_base[k] = f32(blk[4 + k]);
        }
    }
    h_poly = l->npolys++;
}

static void sprite_vertex(void) {
    RList *l = cl();
    if (!l || h_poly < 0) return;
    float ax = f32(blk[1]), ay = f32(blk[2]), az = f32(blk[3]);
    float bx = f32(blk[4]), by = f32(blk[5]), bz = f32(blk[6]);
    float cx = f32(blk[7]), cy = f32(blk[8]), cz = f32(blk[9]);
    float dx = f32(blk[10]), dy = f32(blk[11]), dz = az + cz - bz;
    float au = 0, av = 0, bu = 0, bv = 0, cu = 0, cv = 0;
    if (h_tex) { uv16(blk[13], &au, &av); uv16(blk[14], &bu, &bv); uv16(blk[15], &cu, &cv); }
    float du = au + cu - bu, dv = av + cv - bv;
    /* A B D C as a strip: triangles ABD and BDC cover the quad ABCD */
    const float P[4][5] = {{ax, ay, az, au, av}, {bx, by, bz, bu, bv}, {dx, dy, dz, du, dv}, {cx, cy, cz, cu, cv}};
    close_strip();
    for (int i = 0; i < 4; i++) {
        RVtx *v = new_vert();
        if (!v) return;
        v->x = P[i][0]; v->y = P[i][1]; v->z = P[i][2]; v->u = P[i][3]; v->v = P[i][4];
        memcpy(v->base, face_base, sizeof face_base);
        memcpy(v->offs, face_offs, sizeof face_offs);
    }
    close_strip();
}

static void vertex(void) {
    RList *l = cl();
    if (!l || h_poly < 0 || list < 0) return;
    if (h_sprite) { sprite_vertex(); return; }
    RVtx *v = new_vert();
    if (!v) return;
    const uint32_t *w = blk;
    v->x = f32(w[1]); v->y = f32(w[2]); v->z = f32(w[3]);
    if (!h_tex) {
        if (h_col == 0) { unpack(w[h_vol ? 4 : 6], v->base); }
        else if (h_col == 1) { for (int k = 0; k < 4; k++) v->base[k] = f32(w[4 + k]); }
        else intensity(v, f32(w[h_vol ? 4 : 6]), 0);
    } else {
        if (h_uv16) uv16(w[4], &v->u, &v->v);
        else { v->u = f32(w[4]); v->v = f32(w[5]); }
        if (h_col == 0) { unpack(w[6], v->base); unpack(w[7], v->offs); }
        else if (h_col == 1 && !h_vol) {
            for (int k = 0; k < 4; k++) v->base[k] = f32(w[8 + k]);
            for (int k = 0; k < 4; k++) v->offs[k] = f32(w[12 + k]);
        } else intensity(v, f32(w[6]), f32(w[7]));
    }
    n_verts++;
    if ((w[0] >> 28) & 1) close_strip();
}

static void param(void) {
    uint32_t pcw = blk[0], type = pcw >> 29;
    switch (type) {
    case 0:                                         /* end of list */
        close_strip();
        if (list >= 0) { hw_later(g_ta_cpu, 0x005F6900, list_end_bit[list], 2000, NULL); n_lists[list]++; }
        list = -1;
        break;
    case 1:                                         /* user tile clip, in 32-pixel tiles */
        ucx0 = (int)(blk[4] & 0x3F) * 32; ucy0 = (int)(blk[5] & 0xF) * 32;
        ucx1 = (int)((blk[6] & 0x3F) + 1) * 32 - 1; ucy1 = (int)((blk[7] & 0xF) + 1) * 32 - 1;
        uclip = 1;
        break;
    case 4: case 5: case 6: {                       /* global parameters */
        if (list < 0) list = (int)((pcw >> 24) & 7) % 5;
        uint32_t col = (pcw >> 4) & 3, tex = (pcw >> 3) & 1, vol = (pcw >> 6) & 1;
        if (type == 4) vert64 = (tex && col == 1) || (tex && vol);
        else vert64 = 1;                            /* sprites and modifier volumes */
        n_polys++;
        if (type == 6) n_modvol++;
        else { if ((pcw >> 7) & 1) n_shadowbit++; if (vol) n_twovol++; }
        header(type);
        break;
    }
    case 7: vertex(); break;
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

static int find_list(uint32_t key) {
    for (int i = 0; i < NDL; i++) if (dl_age[i] && dl_key[i] == key) return i;
    return -1;
}

/* TA_LIST_INIT: start a new display list in the parameter buffer at TA_ISP_BASE */
void pvr_list_init(void) {
    nw = 0; list = -1; strip_v0 = -1; h_poly = -1; uclip = 0;
    uint32_t key = hw_get(0x005F8128) & 0x00FFFFFC;
    int i = find_list(key);
    if (i < 0) {                                    /* reuse the oldest */
        i = 0;
        for (int k = 1; k < NDL; k++) if (dl_age[k] < dl_age[i]) i = k;
    }
    RList *l = &dl[i];
    l->npolys = l->nverts = 0;
    for (int k = 0; k < 5; k++) l->nstrips[k] = 0;
    dl_key[i] = key;
    dl_age[i] = ++dl_clock;
    cur = i;
}

/* TA_LIST_CONT: more lists into the same buffer */
void pvr_list_cont(void) { nw = 0; list = -1; strip_v0 = -1; }

/* M1_DLDUMP=<frame>: the first display list drawn from that frame on, as text, to dl.txt */
static void dump_list(const RList *l) {
    char path[1200];
    snprintf(path, sizeof path, "%s/dl.txt", g_dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    static const char *names[5] = {"opaque", "opaque modifier", "translucent", "translucent modifier", "punch-through"};
    for (int k = 0; k < 5; k++) {
        fprintf(f, "== %s: %d strips\n", names[k], l->nstrips[k]);
        for (int i = 0; i < l->nstrips[k]; i++) {
            const RStrip *st = &l->strips[k][i];
            const RPoly *p = &l->polys[st->poly];
            fprintf(f, "strip %d poly %d: pcw %08X isp %08X tsp %08X tcw %08X clip %d (%d,%d)-(%d,%d)\n", i, st->poly,
                    p->pcw, p->isp, p->tsp, p->tcw, p->clip, p->cx0, p->cy0, p->cx1, p->cy1);
            for (int v = 0; v < st->nv; v++) {
                const RVtx *x = &l->verts[st->v0 + v];
                fprintf(f, "   %8.2f %8.2f z %-10.6g uv %.4f %.4f  base %.2f %.2f %.2f %.2f  offs %.2f %.2f %.2f %.2f\n",
                        x->x, x->y, x->z, x->u, x->v, x->base[0], x->base[1], x->base[2], x->base[3],
                        x->offs[0], x->offs[1], x->offs[2], x->offs[3]);
            }
        }
    }
    fclose(f);
}

/* a render takes a few milliseconds on the hardware: about 1.5 ms here */
void pvr_start_render(SH4 *c) {
    n_renders++;
    int i = find_list(hw_get(0x005F8020) & 0x00FFFFFC);
    if (i < 0) { n_unmatched++; i = cur; }
    if (i >= 0) {
        static long dump_at = -2;
        if (dump_at == -2) dump_at = getenv("M1_DLDUMP") ? atol(getenv("M1_DLDUMP")) : -1;
        if (dump_at >= 0 && (long)hw_vblanks() >= dump_at) { dump_list(&dl[i]); dump_at = -1; }
        render_list(&dl[i]);
    }
    hw_later(c, 0x005F6900, (1u << 0) | (1u << 1) | (1u << 2), 300000, NULL);
}

void pvr_report(FILE *out) {
    char rs[200];
    render_stats(rs, sizeof rs);
    fprintf(out, "PowerVR: renders %lu (%lu without a matching list); lists ended: opaque %lu, opaque mod %lu, translucent %lu, "
            "trans mod %lu, punch-through %lu; polygon headers %lu, vertices %lu; modifier volume headers %lu, "
            "polygons with the shadow bit %lu, with two volumes %lu; FPU_SHAD_SCALE %08X\n%s\n", n_renders, n_unmatched,
            n_lists[0], n_lists[1], n_lists[2], n_lists[3], n_lists[4], n_polys, n_verts, n_modvol, n_shadowbit, n_twovol,
            hw_get(0x005F8074), rs);
}

/* ---- the YUV converter ------------------------------------------------------------------------------
 * Video players send YUV420 macroblocks (384 bytes: U 8x8, V 8x8, then Y as four 8x8 blocks: top left, top
 * right, bottom left, bottom right) to 0x10800000. The converter writes them as a YUV422 texture (U Y0 V Y1
 * per pixel pair) at TA_YUV_TEX_BASE, (ctrl & 63) + 1 macroblocks across and ((ctrl >> 8) & 63) + 1 down,
 * and raises "YUV done" (ISTNRM bit 6) when the last one is in. Rows are written linearly: games use the
 * result as a non-twiddled texture with a stride (Sofdec: 1024x512, stride 640). */
static uint32_t yuv_base, yuv_w, yuv_h, yuv_mb, yuv_fill;
static uint8_t yuv_buf[384];
static unsigned long n_yuv_frames;

void pvr_yuv_setup(uint32_t base, uint32_t ctrl) {
    yuv_base = base & 0x00FFFFF8u;
    yuv_w = (ctrl & 63) + 1;
    yuv_h = ((ctrl >> 8) & 63) + 1;
    yuv_mb = 0;
    yuv_fill = 0;
}

static void yuv_macroblock(SH4 *c) {
    uint32_t mx = yuv_mb % yuv_w, my = yuv_mb / yuv_w, stride = yuv_w * 16 * 2;
    const uint8_t *u = yuv_buf, *v = yuv_buf + 64, *y = yuv_buf + 128;
    for (int py = 0; py < 16; py++) {
        for (int px = 0; px < 16; px += 2) {
            int blk = (py >= 8) * 2 + (px >= 8);
            const uint8_t *yb = y + blk * 64 + (py & 7) * 8 + (px & 7);
            uint8_t cu = u[(py >> 1) * 8 + (px >> 1)], cv = v[(py >> 1) * 8 + (px >> 1)];
            uint32_t word = cu | (uint32_t)yb[0] << 8 | (uint32_t)cv << 16 | (uint32_t)yb[1] << 24;
            uint32_t off = yuv_base + (my * 16 + (uint32_t)py) * stride + (mx * 16 + (uint32_t)px) * 2;
            wr32(c, 0xA4000000u | off, word);
        }
    }
    if (++yuv_mb >= yuv_w * yuv_h) {
        yuv_mb = 0;
        n_yuv_frames++;
        hw_later(c, 0x005F6900, 1u << 6, 2000, NULL);       /* YUV done */
    }
}

void pvr_yuv_write(SH4 *c, uint32_t v) {
    memcpy(yuv_buf + yuv_fill, &v, 4);
    yuv_fill += 4;
    if (yuv_fill == 384) { yuv_fill = 0; yuv_macroblock(c); }
}

void pvr_yuv_report(FILE *out) {
    fprintf(out, "YUV converter: %lu frames (%ux%u macroblocks, texture at %06X); now %u macroblocks + %u bytes in\n",
            n_yuv_frames, yuv_w, yuv_h, yuv_base, yuv_mb, yuv_fill);
}
