/* Dreamcast Studio native runtime: the PowerVR2 renderer, in software. MIT licence.
 *
 * Written from the PowerVR2 (CLX2) hardware description: the Tile Accelerator's parameter formats,
 * the ISP/TSP instruction words, texture formats and the framebuffer registers. At STARTRENDER the
 * display list captured from the TA (pvr.c) is drawn into a colour and depth buffer the size of the
 * tile area, in the hardware's order: opaque, punch-through, translucent. The result is written to
 * VRAM at FB_W_SOF1 in the FB_W_CTRL pixel format, where the display (display.c) reads it back
 * through FB_R_SOF1 the way the video output does, and where a game can also use it as a texture.
 *
 * Not drawn yet: modifier volumes (shadows), fog, the secondary accumulation buffer, mipmap level
 * selection (the top level is always used). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "rt.h"
#include "m1.h"
#include "render.h"
#include "display.h"
#include <sys/stat.h>

/* registers used here */
#define FB_W_CTRL       0x005F8048
#define FB_W_LINESTRIDE 0x005F804C
#define FB_W_SOF1       0x005F8060
#define FB_X_CLIP       0x005F8068
#define FB_Y_CLIP       0x005F806C
#define FPU_CULL_VAL    0x005F8078
#define ISP_BACKGND_D   0x005F8088
#define ISP_BACKGND_T   0x005F808C
#define ISP_FEED_CFG    0x005F8098
#define TEXT_CONTROL    0x005F80E4
#define PAL_RAM_CTRL    0x005F8108
#define PT_ALPHA_REF    0x005F811C
#define GLOB_TILE_CLIP  0x005F813C
#define PARAM_BASE      0x005F8020

static float f32(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

/* ---- textures ------------------------------------------------------------------------------------ */
static unsigned long n_frames;        /* frames drawn */
static uint32_t spread[1024];          /* bit i of n moved to bit 2i */

static uint32_t twiddle(uint32_t u, uint32_t v, uint32_t w, uint32_t h) {
    if (w == h) return spread[v & 1023] | spread[u & 1023] << 1;
    if (w > h) return (u / h) * h * h + (spread[v & 1023] | spread[(u % h) & 1023] << 1);
    return (v / w) * w * w + (spread[(v % w) & 1023] | spread[u & 1023] << 1);
}

static uint8_t *vram;
static uint32_t rd16_64(uint32_t a) { uint16_t x; memcpy(&x, vram + hw_vram64(a & 0x7FFFFE), 2); return x; }
static uint32_t rd8_64(uint32_t a) { return vram[hw_vram64(a & 0x7FFFFF)]; }

static uint32_t argb1555(uint32_t p) {
    uint32_t r = (p >> 10) & 31, g = (p >> 5) & 31, b = p & 31;
    return (p & 0x8000 ? 0xFF000000u : 0) | (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2);
}
static uint32_t argb565(uint32_t p) {
    uint32_t r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
    return 0xFF000000u | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}
static uint32_t argb4444(uint32_t p) {
    uint32_t a = (p >> 12) & 15, r = (p >> 8) & 15, g = (p >> 4) & 15, b = p & 15;
    return (a * 17) << 24 | (r * 17) << 16 | (g * 17) << 8 | (b * 17);
}
static uint32_t yuv_rgb(int y, int u, int v) {
    float fy = (float)y, fu = (float)(u - 128), fv = (float)(v - 128);
    int r = (int)(fy + 1.402f * fv), g = (int)(fy - 0.344f * fu - 0.714f * fv), b = (int)(fy + 1.772f * fu);
    r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
    return 0xFF000000u | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

typedef struct {
    uint32_t key_tcw, key_size, key_stride;
    uint32_t gen, palgen;
    uint32_t lo, hi;                   /* 64-bit area byte range the texture reads */
    unsigned long checked;             /* frame it was last checked against VRAM */
    int w, h;
    uint32_t *px;                      /* ARGB */
} Tex;
#define TEXCACHE 1024
static Tex texcache[TEXCACHE];
#define OVERFLOW 64
static Tex overflow[OVERFLOW];
static int n_overflow;
static unsigned long n_tex_decoded, n_tex_frame;
static uint32_t palette[1024];
static uint32_t palette_gen = ~0u;

static void load_palette(void) {
    uint32_t g = hw_pal_gen();
    if (g == palette_gen) return;
    palette_gen = g;
    uint32_t fmt = hw_get(PAL_RAM_CTRL) & 3;
    for (int i = 0; i < 1024; i++) {
        uint32_t p = hw_get(0x005F9000u + 4u * (uint32_t)i);
        palette[i] = fmt == 0 ? argb1555(p) : fmt == 1 ? argb565(p) : fmt == 2 ? argb4444(p) : p;
    }
}

/* byte offset of the largest level in a mipmapped texture, counted in texels of the 16-bit layout */
static uint32_t mip_texels(int log2w) {
    uint32_t off = 3;                  /* the 1x1 level sits 3 texels in */
    for (int k = 0; k < log2w; k++) off += k == 0 ? 1 : (1u << (k - 1)) * (1u << (k - 1)) * 4;
    return off;                        /* 1x1: 3, 2x2: 4, 4x4: 8, 8x8: 24, 16x16: 88 ... */
}
static uint32_t mip_vq(int log2w) {
    uint32_t off = 0;
    for (int k = 1; k <= log2w; k++) off += k == 1 ? 1 : (1u << (k - 2)) * (1u << (k - 2));
    return off;                        /* 2x2: 1, 4x4: 2, 8x8: 6, 16x16: 22 ... */
}

static Tex *dump_pending;             /* M1_TEXDUMP=1: each decoded texture as textures/<tcw>_<tsp>.png */
static Tex *decode_texture(uint32_t tcw, uint32_t tsp);
static Tex *get_texture(uint32_t tcw, uint32_t tsp) {
    Tex *t = decode_texture(tcw, tsp);
    if (dump_pending && t) {
        char path[1300];
        snprintf(path, sizeof path, "%s/textures", g_dir);
        mkdir(path, 0755);
        snprintf(path, sizeof path, "%s/textures/%08X_%08X.png", g_dir, tcw, tsp);
        write_png(path, t->px, t->w, t->h, 1);
    }
    dump_pending = NULL;
    return t;
}
static Tex *decode_texture(uint32_t tcw, uint32_t tsp) {
    int lu = (int)((tsp >> 3) & 7), lv = (int)(tsp & 7);
    int w = 8 << lu, h = 8 << lv;
    uint32_t fmt = (tcw >> 27) & 7, mip = tcw >> 31, vq = (tcw >> 30) & 1;
    int pal = fmt == 5 || fmt == 6;
    int twiddled = pal || vq || !((tcw >> 26) & 1);
    int stride_sel = !pal && !twiddled && ((tcw >> 25) & 1);
    uint32_t stride = stride_sel ? (hw_get(TEXT_CONTROL) & 31) * 32 : (uint32_t)w;
    if (mip) h = w;
    uint32_t base = (tcw & 0x1FFFFF) << 3;
    int log2w = 3 + lu;

    /* the byte range read, for the change check */
    uint32_t bytes;
    if (vq) bytes = 2048 + (mip ? mip_vq(log2w) : 0) + (uint32_t)(w * h / 4);
    else if (fmt == 6) bytes = (mip ? mip_texels(log2w) : 0) + (uint32_t)(w * h);
    else if (fmt == 5) bytes = (mip ? mip_texels(log2w) / 2 : 0) + (uint32_t)(w * h / 2);
    else bytes = (mip ? mip_texels(log2w) * 2 : 0) + (stride_sel ? stride : (uint32_t)w) * (uint32_t)h * 2;

    uint32_t key_size = tsp & 0x3F, key_stride = stride_sel ? stride : 0;
    uint32_t hsh = (tcw * 2654435761u ^ key_size * 40503u ^ key_stride) % TEXCACHE;
    if (pal) load_palette();
    Tex *t = NULL, *spare = NULL;
    for (int k = 0; k < 16; k++) {                    /* probe; never evict a texture drawn with this frame */
        Tex *e = &texcache[(hsh + (uint32_t)k) % TEXCACHE];
        if (e->px && e->key_tcw == tcw && e->key_size == key_size && e->key_stride == key_stride) { t = e; break; }
        if (!spare && (!e->px || e->checked != n_frames + 1)) spare = e;
    }
    if (t) {
        if (t->checked == n_frames + 1) return t;
        if (hw_vram_gen(t->lo, t->hi) == t->gen && (!pal || t->palgen == palette_gen)) { t->checked = n_frames + 1; return t; }
    } else if (spare) {
        t = spare;
    } else {                                          /* all busy: a texture just for this frame */
        if (n_overflow == OVERFLOW) return NULL;
        t = &overflow[n_overflow++];
    }
    if (!t->px || t->w * t->h < w * h) { free(t->px); t->px = malloc((size_t)w * (size_t)h * 4); }
    t->key_tcw = tcw; t->key_size = key_size; t->key_stride = key_stride;
    t->w = w; t->h = h;
    t->lo = base; t->hi = base + bytes;
    t->gen = hw_vram_gen(t->lo, t->hi);
    t->palgen = palette_gen;
    t->checked = n_frames + 1;
    n_tex_decoded++; n_tex_frame++;
    static FILE *texlog; static int texlog_init;
    if (!texlog_init) { texlog_init = 1; if (getenv("M1_TEXLOG")) { char pth[1200]; snprintf(pth, sizeof pth, "%s/textures.txt", g_dir); texlog = fopen(pth, "w"); } }
    static int texdump = -1;
    if (texdump < 0) texdump = getenv("M1_TEXDUMP") != NULL;
    if (texdump) dump_pending = t;
    if (texlog) fprintf(texlog, "frame %lu: tcw %08X tsp %08X -> %dx%d fmt %u%s%s%s%s stride %u at %06X\n", n_frames, tcw, tsp, w, h, fmt,
                        vq ? " vq" : "", mip ? " mip" : "", twiddled ? " twiddled" : " linear", stride_sel ? " stride" : "", stride, base);

    if (vq) {
        uint32_t idx_base = base + 2048 + (mip ? mip_vq(log2w) : 0);
        for (int v = 0; v < h; v++)
            for (int u = 0; u < w; u++) {
                uint32_t code = rd8_64(idx_base + twiddle((uint32_t)u >> 1, (uint32_t)v >> 1, (uint32_t)w >> 1, (uint32_t)h >> 1));
                uint32_t p = rd16_64(base + code * 8 + (((uint32_t)u & 1) << 1 | ((uint32_t)v & 1)) * 2);
                uint32_t c;
                if (fmt == 0) c = argb1555(p);
                else if (fmt == 1) c = argb565(p);
                else if (fmt == 2) c = argb4444(p);
                else c = 0xFF000000u | (p >> 8) * 0x010101u;        /* YUV and bump in VQ: luma only */
                t->px[v * w + u] = c;
            }
        return t;
    }
    if (pal) {
        uint32_t sel = fmt == 5 ? ((tcw >> 21) & 63) << 4 : ((tcw >> 25) & 3) << 8;
        uint32_t start = base + (mip ? (fmt == 6 ? mip_texels(log2w) : mip_texels(log2w) / 2) : 0);
        for (int v = 0; v < h; v++)
            for (int u = 0; u < w; u++) {
                uint32_t i = twiddle((uint32_t)u, (uint32_t)v, (uint32_t)w, (uint32_t)h), ci;
                if (fmt == 6) ci = rd8_64(start + i);
                else { uint32_t b = rd8_64(start + i / 2); ci = (i & 1) ? b >> 4 : b & 15; }
                t->px[v * w + u] = palette[(sel + ci) & 1023];
            }
        return t;
    }
    uint32_t start = base + (mip ? mip_texels(log2w) * 2 : 0);
    if (!twiddled) {                                          /* rows: whole words, only up to the stride */
        int span = stride_sel && (int)stride < w ? (int)stride : w;
        if (span < w) for (int v = 0; v < h; v++) memset(t->px + v * w + span, 0, (size_t)(w - span) * 4);
        for (int v = 0; v < h; v++) {
            uint32_t row = start + (uint32_t)v * stride * 2;
            uint32_t *out = t->px + v * w;
            for (int u = 0; u + 1 < span; u += 2) {
                uint32_t wd;
                memcpy(&wd, vram + hw_vram64((row + (uint32_t)u * 2) & 0x7FFFFC), 4);
                uint32_t p0 = wd & 0xFFFF, p1 = wd >> 16;
                if (fmt == 3) {
                    int U = (int)(p0 & 0xFF), V = (int)(p1 & 0xFF);
                    out[u] = yuv_rgb((int)(p0 >> 8), U, V); out[u + 1] = yuv_rgb((int)(p1 >> 8), U, V);
                } else if (fmt == 0) { out[u] = argb1555(p0); out[u + 1] = argb1555(p1); }
                else if (fmt == 1) { out[u] = argb565(p0); out[u + 1] = argb565(p1); }
                else if (fmt == 2) { out[u] = argb4444(p0); out[u + 1] = argb4444(p1); }
                else { out[u] = 0xFF000000u | (p0 >> 8) * 0x010101u; out[u + 1] = 0xFF000000u | (p1 >> 8) * 0x010101u; }
            }
        }
        return t;
    }
    for (int v = 0; v < h; v++)
        for (int u = 0; u < w; u++) {
            uint32_t i = twiddled ? twiddle((uint32_t)u, (uint32_t)v, (uint32_t)w, (uint32_t)h) : (uint32_t)v * stride + (uint32_t)u;
            uint32_t c;
            if (fmt == 3) {                                   /* YUV422: U Y0 V Y1 over a pixel pair */
                uint32_t i0 = twiddled ? twiddle((uint32_t)u & ~1u, (uint32_t)v, (uint32_t)w, (uint32_t)h) : i & ~1u;
                uint32_t i1 = twiddled ? twiddle((uint32_t)u | 1u, (uint32_t)v, (uint32_t)w, (uint32_t)h) : i | 1u;
                uint32_t p0 = rd16_64(start + i0 * 2), p1 = rd16_64(start + i1 * 2);
                int y = (int)((u & 1) ? p1 >> 8 : p0 >> 8);
                c = yuv_rgb(y, (int)(p0 & 0xFF), (int)(p1 & 0xFF));
            } else {
                uint32_t p = rd16_64(start + i * 2);
                c = fmt == 0 ? argb1555(p) : fmt == 1 ? argb565(p) : fmt == 2 ? argb4444(p)
                  : 0xFF000000u | (p >> 8) * 0x010101u;        /* bump map: shown as its height */
            }
            t->px[v * w + u] = c;
        }
    return t;
}

/* ---- the frame being drawn ------------------------------------------------------------------------- */
static uint32_t *cbuf;     /* ARGB */
static float *zbuf;
static int bw, bh, bcap;
static int clip_x0, clip_y0, clip_x1, clip_y1;     /* inclusive */
static unsigned long n_tris;
static int cull_flip = -1;

typedef struct {
    const RPoly *p;
    Tex *tex;
    int list;
    int shade, use_alpha, ignore_ta, filter, clampu, clampv, flipu, flipv, src, dst;
    int zmode, zwrite, gouraud, offset, textured;
    float pt_ref;
} State;
static int autosort;
static int pix_x = -1, pix_y = -1;     /* M1_PIXDBG=x,y: report every depth test at that pixel */                   /* translucent list sorted per pixel by the hardware */
static float cull_val;

static int zpass(int mode, float nz, float oz) {
    switch (mode) {
    case 0: return 0;
    case 1: return nz < oz;
    case 2: return nz == oz;
    case 3: return nz <= oz;
    case 4: return nz > oz;
    case 5: return nz != oz;
    case 6: return nz >= oz;
    default: return 1;
    }
}

/* ---- pixels, in 8-bit integer colour ---------------------------------------------------------------- */
static inline int mul255(int a, int b) { int t = a * b + 128; return (t + (t >> 8)) >> 8; }
static inline int clamp255(int x) { return x < 0 ? 0 : x > 255 ? 255 : x; }

static inline int wrap(int x, int n, int cl, int fl) {
    if (cl) return x < 0 ? 0 : x >= n ? n - 1 : x;
    if (fl) { int m = x & (2 * n - 1); return m < n ? m : 2 * n - 1 - m; }   /* sizes are powers of two */
    return x & (n - 1);
}

/* packed ARGB lerp, f in 0..256 */
static inline uint32_t lerp_argb(uint32_t c0, uint32_t c1, uint32_t f) {
    uint32_t rb0 = c0 & 0x00FF00FFu, ag0 = (c0 >> 8) & 0x00FF00FFu;
    uint32_t rb1 = c1 & 0x00FF00FFu, ag1 = (c1 >> 8) & 0x00FF00FFu;
    uint32_t rb = ((rb0 * (256 - f) + rb1 * f) >> 8) & 0x00FF00FFu;
    uint32_t ag = ((ag0 * (256 - f) + ag1 * f) >> 8) & 0x00FF00FFu;
    return rb | ag << 8;
}

static inline uint32_t tex_sample(const State *s, float u, float v) {
    const Tex *t = s->tex;
    int w = t->w, h = t->h;
    if (s->filter == 0) {
        int x = (int)floorf(u * (float)w), y = (int)floorf(v * (float)h);
        x = wrap(x, w, s->clampu, s->flipu); y = wrap(y, h, s->clampv, s->flipv);
        return t->px[y * w + x];
    }
    int fu = (int)floorf(u * (float)w * 256.f) - 128, fv = (int)floorf(v * (float)h * 256.f) - 128;
    int x0 = fu >> 8, y0 = fv >> 8;
    uint32_t ax = (uint32_t)(fu & 255), ay = (uint32_t)(fv & 255);
    int x1 = wrap(x0 + 1, w, s->clampu, s->flipu), y1 = wrap(y0 + 1, h, s->clampv, s->flipv);
    x0 = wrap(x0, w, s->clampu, s->flipu); y0 = wrap(y0, h, s->clampv, s->flipv);
    const uint32_t *r0 = t->px + y0 * w, *r1 = t->px + y1 * w;
    return lerp_argb(lerp_argb(r0[x0], r0[x1], ax), lerp_argb(r1[x0], r1[x1], ax), ay);
}

/* a blend factor for one channel; S and D are A, R, G, B in 0..255 */
static inline int factor(int instr, int is_src, const int S[4], const int D[4], int k) {
    switch (instr) {
    case 0: return 0;
    case 1: return 255;
    case 2: return is_src ? D[k] : S[k];
    case 3: return 255 - (is_src ? D[k] : S[k]);
    case 4: return S[0];
    case 5: return 255 - S[0];
    case 6: return D[0];
    default: return 255 - D[0];
    }
}

static void draw_tri(const State *s, const RVtx *a, const RVtx *b, const RVtx *c, int parity, int band0, int band1) {
    float area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
    if (area == 0 || !isfinite(area)) return;
    int cull = (int)((s->p->isp >> 27) & 3);
    if (cull) {
        float sa = parity ? -area : area;
        if (cull_flip) sa = -sa;
        if (cull == 1) { if (fabsf(area) < cull_val) return; }
        else if (cull == 2) { if (sa < 0) return; }
        else if (sa > 0) return;
    }
    int x0 = (int)floorf(fminf(a->x, fminf(b->x, c->x))), x1 = (int)ceilf(fmaxf(a->x, fmaxf(b->x, c->x)));
    int y0 = (int)floorf(fminf(a->y, fminf(b->y, c->y))), y1 = (int)ceilf(fmaxf(a->y, fmaxf(b->y, c->y)));
    int cx0 = clip_x0, cy0 = clip_y0, cx1 = clip_x1, cy1 = clip_y1;
    if (s->p->clip == 2) {
        if (s->p->cx0 > cx0) cx0 = s->p->cx0;
        if (s->p->cy0 > cy0) cy0 = s->p->cy0;
        if (s->p->cx1 < cx1) cx1 = s->p->cx1;
        if (s->p->cy1 < cy1) cy1 = s->p->cy1;
    }
    if (cy0 < band0) cy0 = band0;
    if (cy1 > band1) cy1 = band1;
    if (x0 < cx0) x0 = cx0;
    if (y0 < cy0) y0 = cy0;
    if (x1 > cx1) x1 = cx1;
    if (y1 > cy1) y1 = cy1;
    if (x0 > x1 || y0 > y1) return;
    float inv = 1.0f / area;
    /* barycentric weights as planes: w = A x + B y + C */
    float A0 = (b->y - c->y) * inv, B0 = (c->x - b->x) * inv, C0 = (b->x * c->y - c->x * b->y) * inv;
    float A1 = (c->y - a->y) * inv, B1 = (a->x - c->x) * inv, C1 = (c->x * a->y - a->x * c->y) * inv;
    float A2 = -A0 - A1, B2 = -B0 - B1, C2 = 1.0f - C0 - C1;
    int zm = s->list == 2 && autosort ? 6 : s->zmode;
    int textured = s->textured && s->tex;
    /* one colour for the whole triangle when it is flat-shaded or all three vertices agree */
    int smooth = s->gouraud && (memcmp(a->base, b->base, sizeof a->base) || memcmp(a->base, c->base, sizeof a->base) ||
                                (s->offset && (memcmp(a->offs, b->offs, sizeof a->offs) || memcmp(a->offs, c->offs, sizeof a->offs))));
    /* perspective only matters when the depths differ */
    int persp = textured || smooth ? !(a->z == b->z && a->z == c->z) : 0;
    const RVtx *flat = s->gouraud ? a : c;      /* flat shading takes the last vertex's colours */
    int Bi[4], Oi[4];
    for (int k = 0; k < 4; k++) {
        Bi[k] = clamp255((int)(flat->base[k] * 255.f + .5f));
        Oi[k] = clamp255((int)(flat->offs[k] * 255.f + .5f));
    }
    if (!s->use_alpha) Bi[0] = 255;
    int is_opaque = s->list == 0, pt_plain = s->list == 4 && s->src == 1 && s->dst == 0;
    int pt_ref = (int)s->pt_ref, zwrite = s->zwrite && s->list != 2;
    for (int y = y0; y <= y1; y++) {
        float py = (float)y + 0.5f;
        /* the span of this row inside all three edges */
        float lo = (float)x0 + 0.5f, hi = (float)x1 + 0.5f;
        const float A[3] = {A0, A1, A2}, K[3] = {B0 * py + C0, B1 * py + C1, B2 * py + C2};
        int empty = 0;
        for (int e = 0; e < 3; e++) {
            if (A[e] > 0) { float t = -K[e] / A[e]; if (t > lo) lo = t; }
            else if (A[e] < 0) { float t = -K[e] / A[e]; if (t < hi) hi = t; }
            else if (K[e] < 0) empty = 1;
        }
        if (empty || lo > hi) continue;
        int xs = (int)ceilf(lo - 0.5f), xe = (int)floorf(hi - 0.5f);
        if (xs < x0) xs = x0;
        if (xe > x1) xe = x1;
        uint32_t *crow = cbuf + y * bw;
        float *zrow = zbuf + y * bw;
        for (int x = xs; x <= xe; x++) {
            float px = (float)x + 0.5f;
            float w0 = A0 * px + K[0], w1 = A1 * px + K[1], w2 = A2 * px + K[2];
            if (w0 < 0) w0 = 0;
            if (w1 < 0) w1 = 0;
            if (w2 < 0) w2 = 0;
            if (s->p->clip == 3 && x >= s->p->cx0 && x <= s->p->cx1 && y >= s->p->cy0 && y <= s->p->cy1) continue;
            float z = w0 * a->z + w1 * b->z + w2 * c->z;
            if (x == pix_x && y == pix_y)
                fprintf(stderr, "pixel %d,%d: list %d tsp %08X tcw %08X z %g vs %g mode %d -> %s\n", x, y, s->list,
                        s->p->tsp, s->p->tcw, z, zrow[x], zm, zpass(zm, z, zrow[x]) ? "pass" : "fail");
            if (!zpass(zm, z, zrow[x])) continue;
            float pa = w0, pb = w1, pc = w2;
            if (persp) {
                float qa = w0 * a->z, qb = w1 * b->z, qc = w2 * c->z, ps = qa + qb + qc;
                if (ps > 0 && isfinite(ps)) { float r = 1.0f / ps; pa = qa * r; pb = qb * r; pc = qc * r; }
            }
            int Bv[4], Ov[4];
            if (smooth) {
                for (int k = 0; k < 4; k++) {
                    Bv[k] = clamp255((int)((pa * a->base[k] + pb * b->base[k] + pc * c->base[k]) * 255.f + .5f));
                    Ov[k] = clamp255((int)((pa * a->offs[k] + pb * b->offs[k] + pc * c->offs[k]) * 255.f + .5f));
                }
                if (!s->use_alpha) Bv[0] = 255;
            } else {
                memcpy(Bv, Bi, sizeof Bv); memcpy(Ov, Oi, sizeof Ov);
            }
            int C[4];
            if (textured) {
                uint32_t t = tex_sample(s, pa * a->u + pb * b->u + pc * c->u, pa * a->v + pb * b->v + pc * c->v);
                int T[4] = {(int)(t >> 24), (int)((t >> 16) & 255), (int)((t >> 8) & 255), (int)(t & 255)};
                if (s->ignore_ta) T[0] = 255;
                switch (s->shade) {
                case 0: C[0] = T[0]; C[1] = T[1]; C[2] = T[2]; C[3] = T[3]; break;
                case 1: C[0] = T[0]; for (int k = 1; k < 4; k++) C[k] = mul255(T[k], Bv[k]); break;
                case 2: C[0] = Bv[0]; for (int k = 1; k < 4; k++) C[k] = mul255(T[k], T[0]) + mul255(Bv[k], 255 - T[0]); break;
                default: C[0] = mul255(T[0], Bv[0]); for (int k = 1; k < 4; k++) C[k] = mul255(T[k], Bv[k]); break;
                }
                if (s->offset) for (int k = 1; k < 4; k++) C[k] = clamp255(C[k] + Ov[k]);
            } else {
                C[0] = Bv[0]; C[1] = Bv[1]; C[2] = Bv[2]; C[3] = Bv[3];
            }
            if (s->list == 4 && C[0] < pt_ref) continue;
            if (!is_opaque) {
                if (pt_plain) C[0] = 255;
                else {
                    uint32_t d = crow[x];
                    int D[4] = {(int)(d >> 24), (int)((d >> 16) & 255), (int)((d >> 8) & 255), (int)(d & 255)}, R[4];
                    for (int k = 0; k < 4; k++)
                        R[k] = clamp255(mul255(C[k], factor(s->src, 1, C, D, k)) + mul255(D[k], factor(s->dst, 0, C, D, k)));
                    memcpy(C, R, sizeof C);
                }
            }
            if (x == pix_x && y == pix_y) fprintf(stderr, "   writes %02X%02X%02X%02X over %08X\n", C[0], C[1], C[2], C[3], crow[x]);
            crow[x] = (uint32_t)C[0] << 24 | (uint32_t)C[1] << 16 | (uint32_t)C[2] << 8 | (uint32_t)C[3];
            if (zwrite) zrow[x] = z;
        }
    }
}

static void setup_state(State *s, const RList *l, int list, int poly) {
    const RPoly *p = &l->polys[poly];
    s->p = p;
    s->list = list;
    s->textured = (p->pcw >> 3) & 1;
    s->offset = (p->pcw >> 2) & 1;
    s->gouraud = (p->pcw >> 1) & 1;
    s->zmode = (int)(p->isp >> 29);
    s->zwrite = !((p->isp >> 26) & 1);
    s->src = (int)(p->tsp >> 29);
    s->dst = (int)((p->tsp >> 26) & 7);
    s->use_alpha = (p->tsp >> 20) & 1;
    s->ignore_ta = (p->tsp >> 19) & 1;
    s->flipu = (p->tsp >> 18) & 1; s->flipv = (p->tsp >> 17) & 1;
    s->clampu = (p->tsp >> 16) & 1; s->clampv = (p->tsp >> 15) & 1;
    s->filter = (int)((p->tsp >> 13) & 3);
    s->shade = (int)((p->tsp >> 6) & 3);
    static float pt_ref; static unsigned long pt_frame = ~0ul;
    if (pt_frame != n_frames) { pt_frame = n_frames; pt_ref = (float)(hw_get(PT_ALPHA_REF) & 0xFF); }
    s->pt_ref = pt_ref;
    s->tex = s->textured ? get_texture(p->tcw, p->tsp) : NULL;
}

typedef struct { float key; int strip, tri; } SortTri;
static SortTri *sorted;
static int nsorted_cap;
static int cmp_tri(const void *x, const void *y) {
    const SortTri *a = x, *b = y;
    if (a->key != b->key) return a->key < b->key ? -1 : 1;           /* far (small 1/w) first */
    if (a->strip != b->strip) return a->strip - b->strip;
    return a->tri - b->tri;
}

/* triangles are set up in drawing order, then drawn by several threads, each over its own band of rows */
typedef struct { int st; const RVtx *a, *b, *c; int parity; } Cmd;
static State *states; static int nstates, cstates;
static Cmd *cmds; static int ncmds, ccmds;

static void push_state(const State *s) {
    if (nstates == cstates) { cstates = cstates ? cstates * 2 : 4096; states = realloc(states, (size_t)cstates * sizeof *states); }
    states[nstates++] = *s;
}
static void draw_tri_cmd(const RVtx *a, const RVtx *b, const RVtx *c, int parity) {
    if (ncmds == ccmds) { ccmds = ccmds ? ccmds * 2 : 16384; cmds = realloc(cmds, (size_t)ccmds * sizeof *cmds); }
    cmds[ncmds++] = (Cmd){nstates - 1, a, b, c, parity};
    n_tris++;
}

static void draw_list(const RList *l, int list) {
    State s;
    if (list == 2 && autosort) {                            /* translucent, auto-sorted: back to front */
        int n = 0;
        for (int i = 0; i < l->nstrips[2]; i++) n += l->strips[2][i].nv > 2 ? l->strips[2][i].nv - 2 : 0;
        if (n > nsorted_cap) { nsorted_cap = n * 2; sorted = realloc(sorted, (size_t)nsorted_cap * sizeof *sorted); }
        int k = 0;
        for (int i = 0; i < l->nstrips[2]; i++) {
            const RStrip *st = &l->strips[2][i];
            for (int t = 0; t + 2 < st->nv; t++) {
                const RVtx *v = &l->verts[st->v0 + t];
                sorted[k++] = (SortTri){fminf(v[0].z, fminf(v[1].z, v[2].z)), i, t};
            }
        }
        qsort(sorted, (size_t)k, sizeof *sorted, cmp_tri);
        int last_poly = -1;
        for (int j = 0; j < k; j++) {
            const RStrip *st = &l->strips[2][sorted[j].strip];
            if (st->poly != last_poly) { setup_state(&s, l, 2, st->poly); push_state(&s); last_poly = st->poly; }
            const RVtx *v = &l->verts[st->v0 + sorted[j].tri];
            draw_tri_cmd(&v[0], &v[1], &v[2], sorted[j].tri & 1);
        }
        return;
    }
    for (int i = 0; i < l->nstrips[list]; i++) {
        const RStrip *st = &l->strips[list][i];
        setup_state(&s, l, list, st->poly);
        push_state(&s);
        for (int t = 0; t + 2 < st->nv; t++) {
            const RVtx *v = &l->verts[st->v0 + t];
            draw_tri_cmd(&v[0], &v[1], &v[2], t & 1);
        }
    }
}

#include <pthread.h>
#include <unistd.h>
#define MAXT 16
static int nthreads;
static pthread_t threads[MAXT];
static pthread_barrier_t go, done;
static int band_y0[MAXT], band_y1[MAXT];

static void draw_band(int k) {
    for (int i = 0; i < ncmds; i++) {
        const Cmd *m = &cmds[i];
        draw_tri(&states[m->st], m->a, m->b, m->c, m->parity, band_y0[k], band_y1[k]);
    }
}
static void *worker(void *arg) {
    int k = (int)(intptr_t)arg;
    for (;;) {
        pthread_barrier_wait(&go);
        draw_band(k);
        pthread_barrier_wait(&done);
    }
    return NULL;
}
static void draw_all(void) {
    if (!nthreads) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        const char *e = getenv("M1_THREADS");
        nthreads = e ? atoi(e) : (int)(n > 8 ? 8 : n);
        if (nthreads < 1) nthreads = 1;
        if (nthreads > MAXT) nthreads = MAXT;
        if (nthreads > 1) {
            pthread_barrier_init(&go, NULL, (unsigned)nthreads);
            pthread_barrier_init(&done, NULL, (unsigned)nthreads);
            for (int k = 1; k < nthreads; k++) pthread_create(&threads[k], NULL, worker, (void *)(intptr_t)k);
        }
    }
    /* bands of rows, in 32-line tiles */
    int rows = clip_y1 - clip_y0 + 1, per = ((rows + nthreads - 1) / nthreads + 31) & ~31;
    for (int k = 0; k < nthreads; k++) {
        band_y0[k] = clip_y0 + k * per;
        band_y1[k] = clip_y0 + (k + 1) * per - 1;
    }
    if (nthreads == 1 || ncmds == 0) {
        band_y0[0] = clip_y0; band_y1[0] = clip_y1;
        draw_band(0);
        return;
    }
    pthread_barrier_wait(&go);
    draw_band(0);
    pthread_barrier_wait(&done);
}

static int bg_override;
static uint32_t bg_argb;
static float bg_depth;
void render_set_background(int on, uint32_t argb, float depth) { bg_override = on; bg_argb = argb; bg_depth = depth; }

/* the background plane: ISP_BACKGND_T points at a three-vertex polygon in parameter memory */
static uint32_t background_colour(void) {
    uint32_t t = hw_get(ISP_BACKGND_T);
    uint32_t addr = (hw_get(PARAM_BASE) & 0xF00000) + ((t >> 3) & 0x1FFFFF) * 4;
    uint32_t isp;
    memcpy(&isp, vram + (addr & 0x7FFFFC), 4);
    uint32_t col_at = addr + 12 + 12;                    /* ISP, TSP, TCW, then x, y, z of vertex 0 */
    if ((isp >> 25) & 1) col_at += 8;                    /* textured: u, v first */
    uint32_t c;
    memcpy(&c, vram + (col_at & 0x7FFFFC), 4);
    return c | 0xFF000000u;
}

/* write the drawn frame to VRAM at FB_W_SOF1 in FB_W_CTRL's pixel format */
static void write_framebuffer(void) {
    uint32_t ctrl = hw_get(FB_W_CTRL), pack = ctrl & 7, kval = (ctrl >> 8) & 0xFF, athr = (ctrl >> 16) & 0xFF;
    uint32_t sof = hw_get(FB_W_SOF1) & 0x00FFFFFC, stride = (hw_get(FB_W_LINESTRIDE) & 0x1FF) * 8;
    static const int bpp_of[8] = {2, 2, 2, 2, 3, 4, 4, 4};
    int bpp = bpp_of[pack];
    if (!stride) stride = (uint32_t)(bw * bpp);
    uint32_t lo = ~0u, hi = 0;
    for (int y = clip_y0; y <= clip_y1; y++) {
        uint32_t row = sof + (uint32_t)y * stride;
        for (int x = clip_x0; x <= clip_x1; x++) {
            uint32_t c = cbuf[y * bw + x], a = c >> 24, r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
            uint32_t o = (row + (uint32_t)(x * bpp)) & 0x7FFFFF;
            if (o + 4 > (8u << 20)) continue;
            uint8_t *p = vram + o;
            uint32_t v;
            switch (pack) {
            case 0: v = (kval >> 7) << 15 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3; memcpy(p, &v, 2); break;
            case 1: v = (r >> 3) << 11 | (g >> 2) << 5 | b >> 3; memcpy(p, &v, 2); break;
            case 2: v = (a >> 4) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | b >> 4; memcpy(p, &v, 2); break;
            case 3: v = (a >= athr) << 15 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3; memcpy(p, &v, 2); break;
            case 4: p[0] = (uint8_t)b; p[1] = (uint8_t)g; p[2] = (uint8_t)r; break;
            case 5: v = kval << 24 | r << 16 | g << 8 | b; memcpy(p, &v, 4); break;
            default: memcpy(p, &c, 4); break;
            }
            if (o < lo) lo = o;
            if (o + 4 > hi) hi = o + 4;
        }
    }
    extern void hw_vram_touch(uint32_t phys_lo, uint32_t phys_hi);
    if (hi > lo) hw_vram_touch(lo, hi);
}

void render_list(const RList *l) {
    if (!spread[1]) for (uint32_t i = 0; i < 1024; i++) { uint32_t s = 0; for (int b = 0; b < 10; b++) s |= ((i >> b) & 1) << (2 * b); spread[i] = s; }
    if (cull_flip < 0) {
        cull_flip = getenv("M1_CULLFLIP") ? 1 : 0;
        if (getenv("M1_PIXDBG")) sscanf(getenv("M1_PIXDBG"), "%d,%d", &pix_x, &pix_y);
    }
    vram = hw_vram();
    uint32_t tile = hw_get(GLOB_TILE_CLIP);
    int w = (int)((tile & 0x3F) + 1) * 32, h = (int)(((tile >> 16) & 0xF) + 1) * 32;
    if (w > 1280) w = 1280;
    if (h > 1024) h = 1024;
    if (w * h > bcap) {
        bcap = w * h;
        cbuf = realloc(cbuf, (size_t)bcap * 4);
        zbuf = realloc(zbuf, (size_t)bcap * 4);
    }
    bw = w; bh = h;
    uint32_t xc = hw_get(FB_X_CLIP), yc = hw_get(FB_Y_CLIP);
    clip_x0 = (int)(xc & 0x7FF); clip_x1 = (int)((xc >> 16) & 0x7FF);
    clip_y0 = (int)(yc & 0x3FF); clip_y1 = (int)((yc >> 16) & 0x3FF);
    if (clip_x1 >= bw || clip_x1 < clip_x0) clip_x1 = bw - 1;
    if (clip_y1 >= bh || clip_y1 < clip_y0) clip_y1 = bh - 1;
    if (clip_x0 >= bw) clip_x0 = 0;
    if (clip_y0 >= bh) clip_y0 = 0;

    autosort = !(hw_get(ISP_FEED_CFG) & 1);
    cull_val = f32(hw_get(FPU_CULL_VAL));
    uint32_t bg = bg_override ? bg_argb : background_colour();
    float bgz = bg_override ? bg_depth : f32(hw_get(ISP_BACKGND_D));
    for (int i = 0; i < bw * bh; i++) { cbuf[i] = bg; zbuf[i] = bgz; }
    n_tex_frame = 0;
    for (int i = 0; i < n_overflow; i++) { free(overflow[i].px); overflow[i].px = NULL; }
    n_overflow = 0;
    nstates = ncmds = 0;
    static int only = -2;                  /* M1_ONLYLIST=<0|2|4>: draw just that list (debugging) */
    if (only == -2) only = getenv("M1_ONLYLIST") ? atoi(getenv("M1_ONLYLIST")) : -1;
    if (only < 0 || only == 0) draw_list(l, 0);
    if (only < 0 || only == 4) draw_list(l, 4);
    if (only < 0 || only == 2) draw_list(l, 2);
    draw_all();
    write_framebuffer();
    n_frames++;
}

void render_stats(char *buf, int n) {
    snprintf(buf, (size_t)n, "renderer: %lu frames drawn, %lu triangles, %lu texture decodes, %d threads",
             n_frames, n_tris, n_tex_decoded, nthreads);
}
