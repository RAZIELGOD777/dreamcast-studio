/* Dreamcast Studio native runtime: DirectDraw and Direct3D for Windows CE games. MIT licence.
 *
 * Windows CE Dreamcast games draw with DirectX 6 (IDirectDraw4, IDirectDrawSurface4, IDirect3D3,
 * IDirect3DDevice3, IDirect3DViewport3, IDirect3DTexture2). On the console, Microsoft's driver turns
 * those calls into PowerVR display lists; here they become the same thing for the M3 software
 * renderer (render.c):
 *   - the front and back buffers are framebuffers in emulated VRAM (RGB565, 640x480); Flip points the
 *     display registers at the new front buffer and waits for the next VBlank;
 *   - textures are stored in VRAM in PowerVR formats (16-bit, scan order) when the game unlocks them;
 *   - render states become ISP/TSP words, primitives become strips of renderer vertices, and the
 *     scene is drawn into the back buffer at EndScene, with the viewport's clear colour.
 * COM objects live in the program's memory: [vtable][refs][kind][index], each vtable entry a thunk
 * (wince_thunk_fn) whose C function below gets `this` in r4.
 *
 * Written from the DirectX 6 interface definitions (method order, structures) and the PowerVR2 word
 * layouts the renderer already uses. Methods not written yet return DD_OK and are listed in the
 * report (m1_report.txt), with how often the game called them. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sh4rt.h"
#include "rt.h"
#include "m1.h"
#include "render.h"
#include "wince.h"

#define DD_OK 0u
#define E_NOINTERFACE 0x80004002u
#define DDERR_NOTFOUND 0x887600FFu
#define DDERR_INVALIDPARAMS 0x80070057u

#define FB_R_CTRL       0x005F8044
#define FB_R_SOF1       0x005F8050
#define FB_R_SOF2       0x005F8054
#define FB_R_SIZE       0x005F805C
#define FB_W_CTRL       0x005F8048
#define FB_W_LINESTRIDE 0x005F804C
#define FB_W_SOF1       0x005F8060
#define FB_X_CLIP       0x005F8068
#define FB_Y_CLIP       0x005F806C
#define FPU_CULL_VAL    0x005F8078
#define ISP_FEED_CFG    0x005F8098
#define SPG_CONTROL     0x005F80D0
#define PT_ALPHA_REF    0x005F811C
#define GLOB_TILE_CLIP  0x005F813C

#define SCR_W 640
#define SCR_H 480
#define FB0 0x000000u                    /* framebuffers: VRAM 32-bit area, below 2 MB */
#define FB1 0x096000u
#define TEX_LO 0x258000u                 /* textures: 64-bit area above the framebuffers (physical 1.2-8 MB) */
#define TEX_HI 0x800000u

static unsigned long n_frames, n_prims, n_tris, n_uploads, n_scenes;

/* ---- COM objects ---------------------------------------------------------------------------------- */
enum { K_DD = 1, K_SURF, K_D3D, K_DEV, K_VP, K_TEX, K_MAT, K_LIGHT, K_CLIP, K_PAL, K_VB };
typedef struct { const char *name; void (*fn)(SH4 *c); } Method;

static uint32_t make_vtbl(const char *iface, const Method *m, int n) {
    uint32_t v = wce_alloc(4u * (uint32_t)n);
    for (int i = 0; i < n; i++) {
        char name[64];
        snprintf(name, sizeof name, "%s::%s", iface, m[i].name);
        uint32_t t = wince_thunk_fn("DDRAW", name, m[i].fn, DD_OK);
        memcpy(wce_ptr(v + 4u * (uint32_t)i), &t, 4);
    }
    return v;
}
static uint32_t new_obj(uint32_t vtbl, int kind, int index) {
    uint32_t o = wce_alloc(16);
    uint8_t *p = wce_ptr(o);
    uint32_t w[4] = {vtbl, 1, (uint32_t)kind, (uint32_t)index};
    memcpy(p, w, 16);
    return o;
}
static int obj_index(SH4 *c, uint32_t o) { return o ? (int)rd32(c, o + 12) : -1; }
static int obj_kind(SH4 *c, uint32_t o) { return o ? (int)rd32(c, o + 8) : 0; }
#define THIS c->r[4]
#define RET(v) (c->r[0] = (uint32_t)(v))
#define M(n) static void n(SH4 *c)

M(AddRef) { uint32_t r = rd32(c, THIS + 4) + 1; wr32(c, THIS + 4, r); RET(r); }
M(Release) { uint32_t r = rd32(c, THIS + 4); if (r) r--; wr32(c, THIS + 4, r); RET(r); }
static int cur_tex_is(int i);
static void cur_tex_clear(void);

/* GUIDs, as the bytes sit in memory */
typedef struct { const char *name; uint8_t b[16]; } Guid;
static void guid_bytes(const char *s, uint8_t out[16]) {          /* "6C14DB80-A733-11CE-A521-0020AF0BE560" */
    unsigned a, b2, c2, d[8];
    sscanf(s, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &a, &b2, &c2, &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7]);
    memcpy(out, &a, 4); out[4] = (uint8_t)b2; out[5] = (uint8_t)(b2 >> 8); out[6] = (uint8_t)c2; out[7] = (uint8_t)(c2 >> 8);
    for (int i = 0; i < 8; i++) out[8 + i] = (uint8_t)d[i];
}
static int is_guid(SH4 *c, uint32_t g, const char *s) {
    uint8_t want[16];
    guid_bytes(s, want);
    for (int i = 0; i < 16; i++) if (rd8(c, g + (uint32_t)i) != want[i]) return 0;
    return 1;
}
#define IID_DD    "6C14DB80-A733-11CE-A521-0020AF0BE560"
#define IID_DD2   "B3A6F3E0-2B43-11CF-A2DE-00AA00B93356"
#define IID_DD4   "9C59509A-39BD-11D1-8C4A-00C04FD930C5"
#define IID_DDS   "6C14DB81-A733-11CE-A521-0020AF0BE560"
#define IID_DDS2  "57805885-6EEC-11CF-9441-A82303C10E27"
#define IID_DDS3  "DA044E00-69B2-11D0-A1D5-00AA00B8DFBB"
#define IID_DDS4  "0B2B8630-AD35-11D0-8EA6-00609797EA5B"
#define IID_D3D   "3BBA0080-2421-11CF-A31A-00AA00B93356"
#define IID_D3D2  "6AAE1EC1-662A-11D0-889D-00AA00BBB76A"
#define IID_D3D3  "BB223240-E72B-11D0-A9B4-00AA00C0993E"
#define IID_TEX   "2CDCD9E0-25A0-11CF-A31A-00AA00B93356"
#define IID_TEX2  "93281502-8CF8-11D0-89AB-00A0C9054129"
#define IID_HAL   "84E63DE0-46AA-11CF-816F-0000C020156E"
static void log_guid(SH4 *c, const char *where, uint32_t g) {
    hle_note("%s: unknown interface %08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", where, rd32(c, g), rd16(c, g + 4),
             rd16(c, g + 6), rd8(c, g + 8), rd8(c, g + 9), rd8(c, g + 10), rd8(c, g + 11), rd8(c, g + 12), rd8(c, g + 13),
             rd8(c, g + 14), rd8(c, g + 15));
}

/* ---- surfaces ------------------------------------------------------------------------------------- */
enum { R_PLAIN, R_PRIMARY, R_BACK, R_TEXTURE, R_ZBUF };
typedef struct {
    int used, role;
    uint32_t w, h, pitch, bpp;
    uint32_t caps, pfflags, rmask, gmask, bmask, amask, fourcc;
    int fmt;                    /* PowerVR texture format: 0 ARGB1555, 1 RGB565, 2 ARGB4444, -1 none */
    uint32_t fb;                /* front/back buffer: VRAM offset (32-bit area) */
    uint8_t *host;              /* the pixels of textures and plain surfaces (host memory, like VRAM) */
    uint32_t stage;             /* while locked: the copy the program writes, in its memory */
    int refs, dirty;
    uint32_t obj, texobj;
    int back, zbuf;
    uint32_t tex64, tw, th;     /* VRAM copy of a texture: 64-bit area address, stored size */
    int lu, lv;
    int has_ckey; uint32_t ckey;
    int locked;
    uint32_t lock_rect[4]; int lock_has_rect;
} Surf;
#define NSURF 2048
static Surf surf[NSURF];
static int nsurf;
/* VRAM for textures: first fit over the blocks in use, kept sorted */
typedef struct { uint32_t at, size; } Block;
static Block blocks[4096];
static int nblocks;
static uint32_t vram_used, vram_peak;
static unsigned long vram_full;
static uint32_t vram_alloc(uint32_t size) {
    size = (size + 31) & ~31u;
    uint32_t at = TEX_LO;
    int i = 0;
    for (; i < nblocks; i++) { if (blocks[i].at - at >= size) break; at = blocks[i].at + blocks[i].size; }
    if (TEX_HI - at < size || nblocks == 4096) return 0;
    memmove(&blocks[i + 1], &blocks[i], (size_t)(nblocks - i) * sizeof *blocks);
    blocks[i] = (Block){at, size};
    nblocks++;
    vram_used += size;
    if (vram_used > vram_peak) vram_peak = vram_used;
    return at;
}
static void vram_free(uint32_t at) {
    for (int i = 0; i < nblocks; i++) if (blocks[i].at == at) {
        vram_used -= blocks[i].size;
        memmove(&blocks[i], &blocks[i + 1], (size_t)(nblocks - i - 1) * sizeof *blocks);
        nblocks--;
        return;
    }
}
static uint32_t vt_surf, vt_tex;
static int primary = -1;

static int log2_of(uint32_t n) { int k = 0; while ((1u << k) < n) k++; return k; }

static int surf_new(void) {
    for (int i = 1; i < NSURF; i++) if (!surf[i].used) { memset(&surf[i], 0, sizeof surf[i]); surf[i].used = 1; surf[i].refs = 1; surf[i].back = surf[i].zbuf = -1; if (i >= nsurf) nsurf = i + 1; return i; }
    return -1;
}
static void fmt_from_masks(Surf *s) {
    s->fmt = -1;
    if (s->bpp != 16) return;
    if (s->rmask == 0xF800 && s->gmask == 0x07E0 && s->bmask == 0x001F) s->fmt = 1;
    else if (s->rmask == 0x7C00 && s->gmask == 0x03E0 && s->bmask == 0x001F) s->fmt = 0;
    else if (s->rmask == 0x0F00 && s->gmask == 0x00F0 && s->bmask == 0x000F) s->fmt = 2;
}
static void set_565(Surf *s) {
    s->bpp = 16; s->pfflags = 0x40; s->rmask = 0xF800; s->gmask = 0x07E0; s->bmask = 0x001F; s->amask = 0; s->fmt = 1;
}

static int is_fb(const Surf *s) { return s->fb != ~0u && (s->role == R_PRIMARY || s->role == R_BACK); }
/* a surface's pixels: the framebuffer in VRAM for the front and back buffers, else host memory */
static uint8_t *px(Surf *s) {
    if (is_fb(s)) return hw_vram() + s->fb;
    if (!s->host) s->host = calloc(1, (size_t)s->pitch * s->h);
    return s->host;
}

/* a texture's pixels into VRAM: 16-bit texels in scan order at its 64-bit area address */
extern void hw_vram_touch(uint32_t lo, uint32_t hi);
/* called when a texture is drawn and its pixels changed since the last upload */
static void tex_upload(Surf *s) {
    if (s->fmt < 0) return;
    s->dirty = 0;
    if (!s->tex64) {
        s->tw = 1u << log2_of(s->w < 8 ? 8 : s->w);
        s->th = 1u << log2_of(s->h < 8 ? 8 : s->h);
        if (s->tw > 1024) s->tw = 1024;
        if (s->th > 1024) s->th = 1024;
        s->lu = log2_of(s->tw) - 3; s->lv = log2_of(s->th) - 3;
        s->tex64 = vram_alloc(s->tw * s->th * 2);
        if (!s->tex64) { if (vram_full++ < 5) hle_note("texture memory full: a %ux%u texture is not drawn", s->w, s->h); return; }
    }
    uint8_t *v = hw_vram(), *m = px(s);
    int key = s->has_ckey && s->fmt == 1;      /* colour-keyed RGB565: stored as ARGB1555 with the key transparent */
    for (uint32_t y = 0; y < s->th; y++) {
        for (uint32_t x = 0; x < s->tw; x++) {
            uint16_t px = 0;
            if (x < s->w && y < s->h) memcpy(&px, m + y * s->pitch + x * 2, 2);
            if (key) {
                uint16_t r = px >> 11, g = (px >> 6) & 31, b = px & 31;
                px = (uint16_t)((px != (uint16_t)s->ckey) << 15 | r << 10 | g << 5 | b);
            }
            uint32_t a64 = s->tex64 + (y * s->tw + x) * 2;
            memcpy(v + hw_vram64(a64), &px, 2);
        }
    }
    uint32_t lo = s->tex64, hi = s->tex64 + s->tw * s->th * 2;
    hw_vram_touch(lo >> 1, (hi >> 1) + 4);
    hw_vram_touch((lo >> 1) + 0x400000, (hi >> 1) + 0x400004);
    n_uploads++;
}
static uint32_t tex_fmt(const Surf *s) { return s->has_ckey && s->fmt == 1 ? 0u : (uint32_t)s->fmt; }

/* DDSURFACEDESC2 (124 bytes): size, flags, height, width, pitch, backbuffers, mipmaps, alpha depth,
 * reserved, surface, 4 colour keys, pixel format (32 bytes at 72), caps (16 bytes at 104), stage */
static void put_pf(SH4 *c, uint32_t pf, const Surf *s) {
    wr32(c, pf, 32); wr32(c, pf + 4, s->pfflags | (s->amask ? 1u : 0u)); wr32(c, pf + 8, s->fourcc);
    wr32(c, pf + 12, s->bpp); wr32(c, pf + 16, s->rmask); wr32(c, pf + 20, s->gmask); wr32(c, pf + 24, s->bmask);
    wr32(c, pf + 28, s->amask);
}
static void put_desc(SH4 *c, uint32_t d, const Surf *s, uint32_t surface) {
    uint32_t size = rd32(c, d);
    if (size < 108 || size > 124) size = 124;
    for (uint32_t i = 4; i < size; i += 4) wr32(c, d + i, 0);
    wr32(c, d, size);
    wr32(c, d + 4, 0x1 | 0x2 | 0x4 | 0x8 | 0x1000 | (surface ? 0x800 : 0));
    wr32(c, d + 8, s->h); wr32(c, d + 12, s->w); wr32(c, d + 16, s->pitch);
    wr32(c, d + 36, surface);
    put_pf(c, d + 72, s);
    wr32(c, d + 104, s->caps);
}

static uint32_t surf_obj(int i) {
    if (!surf[i].obj) surf[i].obj = new_obj(vt_surf, K_SURF, i);
    return surf[i].obj;
}
static void surf_free(int i) {
    Surf *s = &surf[i];
    if (s->back > 0 && s->back != i) surf_free(s->back);
    free(s->host);
    if (s->tex64) vram_free(s->tex64);
    if (s->stage) wce_free(s->stage);
    if (s->obj) wce_free(s->obj);
    if (s->texobj) wce_free(s->texobj);
    if (cur_tex_is(i)) cur_tex_clear();
    memset(s, 0, sizeof *s);
}

/* ---- the device's state and the scene being collected ------------------------------------------------ */
static uint32_t rs[256];                 /* render states */
static uint32_t tss[8][32];              /* texture stage states */
static int cur_tex = -1;                 /* surface bound to stage 0 */
static int cur_tex_is(int i) { return cur_tex == i; }
static void cur_tex_clear(void) { cur_tex = -1; }
static float mat_world[16], mat_view[16], mat_proj[16];
static uint32_t vp_x, vp_y, vp_w = SCR_W, vp_h = SCR_H;
static uint32_t clear_argb = 0xFF000000u;
static int render_target = -1;
static RList L;
static int in_scene;

static void scene_reset(void) {
    L.npolys = L.nverts = 0;
    for (int i = 0; i < 5; i++) L.nstrips[i] = 0;
}
static int poly_for_state(int *list_out) {
    uint32_t pcw = 0, isp = 0, tsp = 0, tcw = 0;
    Surf *t = (cur_tex > 0 && surf[cur_tex].used && surf[cur_tex].role == R_TEXTURE) ? &surf[cur_tex] : NULL;
    if (t && (t->dirty || !t->tex64)) tex_upload(t);
    if (t && !t->tex64) t = NULL;
    int textured = t != NULL;
    pcw |= (uint32_t)textured << 3;
    pcw |= (rs[29] ? 1u : 0u) << 2;                              /* SPECULARENABLE: offset colour */
    pcw |= (rs[9] != 1) << 1;                                    /* SHADEMODE: not flat */
    /* depth: the renderer compares 1/w (bigger is nearer), D3D compares z (smaller is nearer) */
    static const uint32_t zmap[9] = {7, 0, 4, 2, 6, 1, 5, 3, 7};
    uint32_t zf = rs[7] ? zmap[rs[23] <= 8 ? rs[23] : 4] : 7;
    isp |= zf << 29;
    if (!rs[7] || !rs[14]) isp |= 1u << 26;                      /* ZENABLE / ZWRITEENABLE */
    /* blending: D3DBLEND -> PowerVR src/dst instructions */
    int blend = rs[27] != 0;
    static const uint32_t bsrc[12] = {1, 0, 1, 2, 3, 4, 5, 6, 7, 2, 3, 4};   /* src: "other" = destination */
    static const uint32_t bdst[12] = {0, 0, 1, 2, 3, 4, 5, 6, 7, 2, 3, 4};   /* dst: "other" = source */
    uint32_t sb = rs[19] < 12 ? rs[19] : 2, db = rs[20] < 12 ? rs[20] : 1;
    uint32_t src = blend ? bsrc[sb] : 1, dst = blend ? bdst[db] : 0;
    tsp |= src << 29 | dst << 26;
    int alpha_test = rs[15] != 0 || (t && t->has_ckey && rs[41]);
    if (blend || alpha_test) tsp |= 1u << 20;                    /* use the vertex/texture alpha */
    if (t) {
        uint32_t au = tss[0][13] ? tss[0][13] : rs[44] ? rs[44] : 1, av = tss[0][14] ? tss[0][14] : rs[45] ? rs[45] : 1;
        if (au == 2) tsp |= 1u << 18;                            /* MIRROR */
        if (av == 2) tsp |= 1u << 17;
        if (au == 3) tsp |= 1u << 16;                            /* CLAMP */
        if (av == 3) tsp |= 1u << 15;
        uint32_t mag = tss[0][16] ? tss[0][16] : (rs[17] == 2 ? 2 : 1);
        tsp |= (mag >= 2 ? 1u : 0u) << 13;                       /* bilinear */
        /* stage 0 colour/alpha ops -> shading instruction: 0 decal, 1 modulate, 2 decal alpha, 3 modulate alpha */
        uint32_t cop = tss[0][1] ? tss[0][1] : 4, aop = tss[0][4] ? tss[0][4] : 2;
        uint32_t shade = 1;
        if (cop == 2) shade = 0;                                 /* SELECTARG1 (texture) */
        else if (cop == 13) shade = 2;                           /* BLENDTEXTUREALPHA */
        else if (aop == 4) shade = 3;                            /* alpha MODULATE */
        if (rs[21] && !tss[0][1]) {                              /* the older TEXTUREMAPBLEND */
            static const uint32_t tmb[9] = {1, 0, 1, 2, 3, 0, 0, 1, 1};
            shade = tmb[rs[21] < 9 ? rs[21] : 2];
        }
        tsp |= shade << 6;
        tsp |= (uint32_t)t->lu << 3 | (uint32_t)t->lv;
        tcw = tex_fmt(t) << 27 | 1u << 26 | (t->tex64 >> 3);
    }
    *list_out = blend ? 2 : alpha_test ? 4 : 0;
    if (L.npolys && L.polys[L.npolys - 1].pcw == pcw && L.polys[L.npolys - 1].isp == isp &&
        L.polys[L.npolys - 1].tsp == tsp && L.polys[L.npolys - 1].tcw == tcw)
        return L.npolys - 1;
    if (L.npolys == L.cpolys) { L.cpolys = L.cpolys ? L.cpolys * 2 : 256; L.polys = realloc(L.polys, (size_t)L.cpolys * sizeof *L.polys); }
    RPoly *p = &L.polys[L.npolys];
    memset(p, 0, sizeof *p);
    p->pcw = pcw; p->isp = isp; p->tsp = tsp; p->tcw = tcw;
    return L.npolys++;
}
static int add_vert(const RVtx *v) {
    if (L.nverts == L.cverts) { L.cverts = L.cverts ? L.cverts * 2 : 4096; L.verts = realloc(L.verts, (size_t)L.cverts * sizeof *L.verts); }
    L.verts[L.nverts] = *v;
    return L.nverts++;
}
static void add_strip(int list, int poly, int v0, int nv) {
    if (L.nstrips[list] == L.cstrips[list]) {
        L.cstrips[list] = L.cstrips[list] ? L.cstrips[list] * 2 : 1024;
        L.strips[list] = realloc(L.strips[list], (size_t)L.cstrips[list] * sizeof(RStrip));
    }
    L.strips[list][L.nstrips[list]++] = (RStrip){poly, v0, nv};
}
static void colour(uint32_t argb, float out[4]) {
    out[0] = (float)(argb >> 24) / 255.f; out[1] = (float)((argb >> 16) & 255) / 255.f;
    out[2] = (float)((argb >> 8) & 255) / 255.f; out[3] = (float)(argb & 255) / 255.f;
}
static void mat_mul(const float *a, const float *b, float *o) {   /* row vectors: o = a * b */
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) {
        float s = 0; for (int k = 0; k < 4; k++) s += a[i * 4 + k] * b[k * 4 + j]; o[i * 4 + j] = s;
    }
}
/* one vertex of the program's vertex buffer as a renderer vertex; 0 when it is behind the eye */
static int read_vertex(SH4 *c, uint32_t fvf, uint32_t at, const float *wvp, RVtx *v) {
    memset(v, 0, sizeof *v);
    uint32_t o = at;
    float x, y, z, rhw = 1;
    uint32_t pos = fvf & 0x0E;
    { uint32_t b = rd32(c, o); memcpy(&x, &b, 4); b = rd32(c, o + 4); memcpy(&y, &b, 4); b = rd32(c, o + 8); memcpy(&z, &b, 4); }
    if (pos == 0x04) { uint32_t b = rd32(c, o + 12); memcpy(&rhw, &b, 4); o += 16; }
    else {
        o += 12;
        if (pos >= 0x06) o += 4u * ((pos - 0x04) / 2);           /* XYZB1.. blend weights */
        float X = x * wvp[0] + y * wvp[4] + z * wvp[8] + wvp[12];
        float Y = x * wvp[1] + y * wvp[5] + z * wvp[9] + wvp[13];
        float W = x * wvp[3] + y * wvp[7] + z * wvp[11] + wvp[15];
        if (W <= 1e-6f) return 0;
        rhw = 1.f / W;
        x = (float)vp_x + (1.f + X * rhw) * 0.5f * (float)vp_w;
        y = (float)vp_y + (1.f - Y * rhw) * 0.5f * (float)vp_h;
    }
    if (fvf & 0x10) o += 12;                                     /* NORMAL */
    if (fvf & 0x20) o += 4;                                      /* RESERVED1 */
    uint32_t diffuse = 0xFFFFFFFFu, specular = 0;
    if (fvf & 0x40) { diffuse = rd32(c, o); o += 4; }
    if (fvf & 0x80) { specular = rd32(c, o); o += 4; }
    if ((fvf >> 8) & 0xF) {
        uint32_t b = rd32(c, o); memcpy(&v->u, &b, 4); b = rd32(c, o + 4); memcpy(&v->v, &b, 4);
    }
    v->x = x; v->y = y; v->z = rhw;
    colour(diffuse, v->base);
    colour(specular, v->offs);
    v->offs[0] = 0;
    return 1;
}
static uint32_t fvf_stride(uint32_t fvf) {
    uint32_t pos = fvf & 0x0E, n = pos == 0x04 ? 16 : 12;
    if (pos >= 0x06) n += 4u * ((pos - 0x04) / 2);
    if (fvf & 0x10) n += 12;
    if (fvf & 0x20) n += 4;
    if (fvf & 0x40) n += 4;
    if (fvf & 0x80) n += 4;
    uint32_t ntex = (fvf >> 8) & 0xF;
    for (uint32_t k = 0; k < ntex; k++) {
        uint32_t sz = (fvf >> (16 + 2 * k)) & 3;                 /* 0: 2 floats, 1: 3, 2: 4, 3: 1 */
        n += sz == 0 ? 8 : sz == 1 ? 12 : sz == 2 ? 16 : 4;
    }
    return n;
}
static unsigned long fvf_seen[16]; static uint32_t fvf_kind[16]; static int nfvf;
/* type: 1 points, 2 lines, 3 line strip, 4 triangles, 5 strip, 6 fan; idx: 16-bit indices or 0 */
static void draw(SH4 *c, uint32_t type, uint32_t fvf, uint32_t verts, uint32_t nv, uint32_t idx, uint32_t ni) {
    n_prims++;
    int k = 0;
    for (; k < nfvf; k++) if (fvf_kind[k] == fvf) break;
    if (k == nfvf && nfvf < 16) fvf_kind[nfvf++] = fvf;
    if (k < 16) fvf_seen[k]++;
    if (type < 4 || type > 6) return;                            /* points and lines: not drawn */
    uint32_t stride = fvf_stride(fvf), n = idx ? ni : nv;
    if (n < 3) return;
    float wv[16], wvp[16];
    mat_mul(mat_world, mat_view, wv); mat_mul(wv, mat_proj, wvp);
    int list, poly = poly_for_state(&list);
    RVtx a, b, cc;
#define VTX(i) (idx ? rd16(c, idx + 2u * (i)) : (i))
    if (type == 5) {                                             /* a strip stays a strip */
        int v0 = L.nverts, ok = 1;
        for (uint32_t i = 0; i < n && ok; i++) { if (!read_vertex(c, fvf, verts + VTX(i) * stride, wvp, &a)) ok = 0; else add_vert(&a); }
        if (ok) { add_strip(list, poly, v0, (int)n); n_tris += n - 2; }
        else L.nverts = v0;
        return;
    }
    for (uint32_t t = 0; t + 2 < n; t += (type == 4 ? 3u : 1u)) {
        uint32_t i0, i1, i2;
        if (type == 4) { if (t + 2 >= n) break; i0 = t; i1 = t + 1; i2 = t + 2; }
        else { i0 = 0; i1 = t + 1; i2 = t + 2; if (i2 >= n) break; }
        if (!read_vertex(c, fvf, verts + VTX(i0) * stride, wvp, &a) || !read_vertex(c, fvf, verts + VTX(i1) * stride, wvp, &b) ||
            !read_vertex(c, fvf, verts + VTX(i2) * stride, wvp, &cc)) continue;
        int v0 = add_vert(&a); add_vert(&b); add_vert(&cc);
        add_strip(list, poly, v0, 3);
        n_tris++;
    }
#undef VTX
}

/* draw the collected scene into the render target (the back buffer) */
static void render_scene(void) {
    Surf *t = render_target >= 0 ? &surf[render_target] : NULL;
    uint32_t fb = t && t->fb != ~0u ? t->fb : FB1;
    hw_set(GLOB_TILE_CLIP, (SCR_W / 32 - 1) | (uint32_t)(SCR_H / 32 - 1) << 16);
    hw_set(FB_X_CLIP, (uint32_t)(SCR_W - 1) << 16);
    hw_set(FB_Y_CLIP, (uint32_t)(SCR_H - 1) << 16);
    hw_set(FB_W_CTRL, 1);                                        /* RGB565 */
    hw_set(FB_W_SOF1, fb);
    hw_set(FB_W_LINESTRIDE, SCR_W * 2 / 8);
    hw_set(ISP_FEED_CFG, 0);                                     /* translucent: sorted */
    hw_set(PT_ALPHA_REF, rs[24] & 0xFF);
    render_set_background(1, clear_argb, 0.0f);
    render_list(&L);
    scene_reset();
    n_scenes++;
}

static void show(uint32_t fb) {
    hw_set(FB_R_CTRL, 1 | 1u << 2);                              /* on, RGB565 */
    hw_set(FB_R_SIZE, (SCR_W * 2 / 4 - 1) | (uint32_t)(SCR_H - 1) << 10 | 1u << 20);
    hw_set(FB_R_SOF1, fb);
    hw_set(FB_R_SOF2, fb + SCR_W * 2);
    hw_set(SPG_CONTROL, hw_get(SPG_CONTROL) & ~0x10u);          /* not interlaced */
}
static void wait_vblank(SH4 *c) {
    uint64_t v = hw_vblanks();
    for (int i = 0; i < 40 && hw_vblanks() == v; i++) wce_advance_ms(c, 1);
}

/* ---- IDirectDrawSurface4 -------------------------------------------------------------------------- */
static Surf *S(SH4 *c) { int i = obj_index(c, THIS); return i > 0 && i < NSURF ? &surf[i] : NULL; }
static unsigned long n_freed;
M(surf_AddRef) { Surf *s = S(c); if (!s) { RET(0); return; } RET(++s->refs); }
M(surf_Release) {
    Surf *s = S(c);
    if (!s || !s->used) { RET(0); return; }
    if (--s->refs > 0) { RET(s->refs); return; }
    surf_free((int)(s - surf));
    n_freed++;
    RET(0);
}
M(surf_QueryInterface) {
    uint32_t g = c->r[5], out = c->r[6];
    int i = obj_index(c, THIS);
    if (is_guid(c, g, IID_TEX2) || is_guid(c, g, IID_TEX)) {
        if (!surf[i].texobj) surf[i].texobj = new_obj(vt_tex, K_TEX, i);
        surf[i].refs++;
        wr32(c, out, surf[i].texobj); RET(DD_OK); return;
    }
    if (is_guid(c, g, IID_DDS) || is_guid(c, g, IID_DDS2) || is_guid(c, g, IID_DDS3) || is_guid(c, g, IID_DDS4)) {
        surf[i].refs++;
        wr32(c, out, THIS); RET(DD_OK); return;
    }
    log_guid(c, "Surface::QueryInterface", g);
    wr32(c, out, 0); RET(E_NOINTERFACE);
}
M(surf_GetSurfaceDesc) { Surf *s = S(c); if (s) put_desc(c, c->r[5], s, 0); RET(DD_OK); }
M(surf_GetPixelFormat) { Surf *s = S(c); if (s) put_pf(c, c->r[5], s); RET(DD_OK); }
M(surf_GetCaps) { Surf *s = S(c); if (s) { wr32(c, c->r[5], s->caps); } RET(DD_OK); }
M(surf_IsLost) { RET(DD_OK); }
M(surf_Restore) { RET(DD_OK); }
M(surf_GetAttachedSurface) {
    Surf *s = S(c);
    uint32_t caps = rd32(c, c->r[5]), out = c->r[6];
    if (s && (caps & 0x4) && s->back > 0) { surf[s->back].refs++; wr32(c, out, surf_obj(s->back)); RET(DD_OK); return; }
    if (s && (caps & 0x20000) && s->zbuf > 0) { surf[s->zbuf].refs++; wr32(c, out, surf_obj(s->zbuf)); RET(DD_OK); return; }
    wr32(c, out, 0);
    RET(DDERR_NOTFOUND);
}
M(surf_AddAttachedSurface) {
    Surf *s = S(c);
    int z = obj_index(c, c->r[5]);
    if (s && z > 0 && surf[z].role == R_ZBUF) s->zbuf = z;
    RET(DD_OK);
}
M(surf_Lock) {
    Surf *s = S(c);
    uint32_t rect = c->r[5], desc = c->r[6];
    if (!s) { RET(DDERR_INVALIDPARAMS); return; }
    if (!s->stage) {
        s->stage = wce_alloc(s->pitch * s->h);
        if (!s->stage) { RET(0x8876017Cu); return; }                     /* DDERR_OUTOFMEMORY */
        memcpy(wce_ptr(s->stage), px(s), (size_t)s->pitch * s->h);
    }
    uint32_t at = s->stage;
    if (rect) at += rd32(c, rect + 4) * s->pitch + rd32(c, rect) * (s->bpp / 8);
    put_desc(c, desc, s, at);
    s->locked = 1;
    RET(DD_OK);
}
M(surf_Unlock) {
    Surf *s = S(c);
    if (!s) { RET(DD_OK); return; }
    s->locked = 0;
    if (s->stage) {
        memcpy(px(s), wce_ptr(s->stage), (size_t)s->pitch * s->h);
        wce_free(s->stage);
        s->stage = 0;
        s->dirty = 1;
    }
    RET(DD_OK);
}
M(surf_SetColorKey) {
    Surf *s = S(c);
    uint32_t flags = c->r[5], key = c->r[6];
    if (s && key && (flags & 0x8)) { s->has_ckey = 1; s->ckey = rd32(c, key); s->dirty = 1; }
    RET(DD_OK);
}
M(surf_GetColorKey) { Surf *s = S(c); if (s && s->has_ckey) { wr32(c, c->r[6], s->ckey); wr32(c, c->r[6] + 4, s->ckey); RET(DD_OK); } else RET(DDERR_NOTFOUND); }
M(surf_Flip) {
    Surf *s = S(c);
    if (s && s->back > 0) {
        Surf *b = &surf[s->back];
        uint32_t t = s->fb; s->fb = b->fb; b->fb = t;
        show(s->fb);
    }
    n_frames++;
    wait_vblank(c);
    RET(DD_OK);
}
/* Blt: colour fill, or a copy between surfaces (stretched by nearest pixel; source colour key) */
static uint16_t *pixels(Surf *s) { return (uint16_t *)px(s); }
static void done_pixels(Surf *s) { s->dirty = 1; }
static void rect_of(SH4 *c, uint32_t r, Surf *s, int out[4]) {
    if (r) { for (int i = 0; i < 4; i++) out[i] = (int)rd32(c, r + 4u * (uint32_t)i); }
    else { out[0] = out[1] = 0; out[2] = (int)s->w; out[3] = (int)s->h; }
}
static void blit(Surf *d, const int dr[4], Surf *s, const int sr[4], int keyed) {
    uint16_t *dp = pixels(d), *sp = s == d ? dp : pixels(s);
    int dw = dr[2] - dr[0], dh = dr[3] - dr[1], sw = sr[2] - sr[0], sh = sr[3] - sr[1];
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    for (int y = 0; y < dh; y++) {
        int dy = dr[1] + y, sy = sr[1] + y * sh / dh;
        if (dy < 0 || dy >= (int)d->h || sy < 0 || sy >= (int)s->h) continue;
        for (int x = 0; x < dw; x++) {
            int dx = dr[0] + x, sx = sr[0] + x * sw / dw;
            if (dx < 0 || dx >= (int)d->w || sx < 0 || sx >= (int)s->w) continue;
            uint16_t px = sp[sy * (int)(s->pitch / 2) + sx];
            if (keyed && s->has_ckey && px == (uint16_t)s->ckey) continue;
            dp[dy * (int)(d->pitch / 2) + dx] = px;
        }
    }
    done_pixels(d);
}
M(surf_Blt) {
    Surf *d = S(c);
    uint32_t drect = c->r[5], src = c->r[6], srect = c->r[7], flags = WARG(4), fx = WARG(5);
    if (!d) { RET(DD_OK); return; }
    int dr[4]; rect_of(c, drect, d, dr);
    if (flags & 0x400) {                                         /* DDBLT_COLORFILL */
        uint16_t col = (uint16_t)rd32(c, fx + 80);               /* DDBLTFX.dwFillColor */
        uint16_t *p = pixels(d);
        for (int y = dr[1]; y < dr[3] && y < (int)d->h; y++)
            for (int x = dr[0]; x < dr[2] && x < (int)d->w; x++) if (x >= 0 && y >= 0) p[y * (int)(d->pitch / 2) + x] = col;
        done_pixels(d);
        RET(DD_OK); return;
    }
    int si = obj_index(c, src);
    if (si > 0 && si < NSURF && surf[si].used) {
        int sr[4]; rect_of(c, srect, &surf[si], sr);
        blit(d, dr, &surf[si], sr, (flags & 0x8000) != 0);       /* DDBLT_KEYSRC */
    }
    RET(DD_OK);
}
M(surf_BltFast) {
    Surf *d = S(c);
    uint32_t x = c->r[5], y = c->r[6], src = c->r[7], srect = WARG(4), trans = WARG(5);
    int si = obj_index(c, src);
    if (d && si > 0 && si < NSURF && surf[si].used) {
        int sr[4]; rect_of(c, srect, &surf[si], sr);
        int dr[4] = {(int)x, (int)y, (int)x + sr[2] - sr[0], (int)y + sr[3] - sr[1]};
        blit(d, dr, &surf[si], sr, (trans & 1) != 0);            /* DDBLTFAST_SRCCOLORKEY */
    }
    RET(DD_OK);
}
M(surf_GetDC) { wr32(c, c->r[5], 0x00000D00u); RET(DD_OK); }
M(surf_ReleaseDC) { RET(DD_OK); }
static const Method m_surf[] = {
    {"QueryInterface", surf_QueryInterface}, {"AddRef", surf_AddRef}, {"Release", surf_Release},
    {"AddAttachedSurface", surf_AddAttachedSurface}, {"AddOverlayDirtyRect", 0}, {"Blt", surf_Blt}, {"BltBatch", 0},
    {"BltFast", surf_BltFast}, {"DeleteAttachedSurface", 0}, {"EnumAttachedSurfaces", 0}, {"EnumOverlayZOrders", 0},
    {"Flip", surf_Flip}, {"GetAttachedSurface", surf_GetAttachedSurface}, {"GetBltStatus", 0}, {"GetCaps", surf_GetCaps},
    {"GetClipper", 0}, {"GetColorKey", surf_GetColorKey}, {"GetDC", surf_GetDC}, {"GetFlipStatus", 0},
    {"GetOverlayPosition", 0}, {"GetPalette", 0}, {"GetPixelFormat", surf_GetPixelFormat},
    {"GetSurfaceDesc", surf_GetSurfaceDesc}, {"Initialize", 0}, {"IsLost", surf_IsLost}, {"Lock", surf_Lock},
    {"ReleaseDC", surf_ReleaseDC}, {"Restore", surf_Restore}, {"SetClipper", 0}, {"SetColorKey", surf_SetColorKey},
    {"SetOverlayPosition", 0}, {"SetPalette", 0}, {"Unlock", surf_Unlock}, {"UpdateOverlay", 0},
    {"UpdateOverlayDisplay", 0}, {"UpdateOverlayZOrder", 0}, {"GetDDInterface", 0}, {"PageLock", 0}, {"PageUnlock", 0},
    {"SetSurfaceDesc", 0}, {"SetPrivateData", 0}, {"GetPrivateData", 0}, {"FreePrivateData", 0},
    {"GetUniquenessValue", 0}, {"ChangeUniquenessValue", 0},
};

/* ---- IDirect3DTexture2 ---------------------------------------------------------------------------- */
M(tex_QueryInterface) {
    int i = obj_index(c, THIS);
    if (i <= 0 || i >= NSURF || !surf[i].used) { RET(E_NOINTERFACE); return; }
    surf[i].refs++;
    if (is_guid(c, c->r[5], IID_TEX2) || is_guid(c, c->r[5], IID_TEX)) { wr32(c, c->r[6], THIS); RET(DD_OK); return; }
    wr32(c, c->r[6], surf_obj(i)); RET(DD_OK);
}
M(tex_GetHandle) { wr32(c, c->r[6], (uint32_t)obj_index(c, THIS)); RET(DD_OK); }
M(tex_Load) {                                                    /* copy another texture's pixels into this one */
    int d = obj_index(c, THIS), s = obj_index(c, c->r[5]);
    if (d > 0 && s > 0 && surf[d].used && surf[s].used) {
        Surf *D = &surf[d], *Sx = &surf[s];
        uint8_t *dp = px(D), *sp = px(Sx);
        uint32_t rows = D->h < Sx->h ? D->h : Sx->h, bytes = (D->pitch < Sx->pitch ? D->pitch : Sx->pitch);
        for (uint32_t y = 0; y < rows; y++) memcpy(dp + y * D->pitch, sp + y * Sx->pitch, bytes);
        if (Sx->has_ckey) { D->has_ckey = 1; D->ckey = Sx->ckey; }
        D->dirty = 1;
    }
    RET(DD_OK);
}
static const Method m_tex[] = {
    {"QueryInterface", tex_QueryInterface}, {"AddRef", surf_AddRef}, {"Release", surf_Release},
    {"GetHandle", tex_GetHandle}, {"PaletteChanged", 0}, {"Load", tex_Load},
};

/* ---- IDirect3DMaterial3, IDirect3DViewport3, IDirect3DLight ------------------------------------------ */
#define NMAT 256
static uint32_t mat_colour[NMAT]; static int nmat = 1;
static uint32_t vt_mat, vt_vp, vt_light;
static uint32_t argb_of(SH4 *c, uint32_t f4) {                   /* D3DCOLORVALUE r, g, b, a floats */
    float v[4];
    for (int i = 0; i < 4; i++) { uint32_t b = rd32(c, f4 + 4u * (uint32_t)i); memcpy(&v[i], &b, 4); }
    uint32_t o = 0;
    int ch[4] = {3, 0, 1, 2};
    for (int i = 0; i < 4; i++) { float x = v[ch[i]]; int n = (int)(x * 255.f + .5f); n = n < 0 ? 0 : n > 255 ? 255 : n; o = o << 8 | (uint32_t)n; }
    return o;
}
M(mat_SetMaterial) { int i = obj_index(c, THIS); if (i > 0 && i < NMAT) mat_colour[i] = argb_of(c, c->r[5] + 4) | 0xFF000000u; RET(DD_OK); }
M(mat_GetHandle) { wr32(c, c->r[6], (uint32_t)obj_index(c, THIS)); RET(DD_OK); }
static const Method m_mat[] = {
    {"QueryInterface", 0}, {"AddRef", AddRef}, {"Release", Release},
    {"SetMaterial", mat_SetMaterial}, {"GetMaterial", 0}, {"GetHandle", mat_GetHandle},
};
static uint32_t vp_bg_mat;
M(vp_SetBackground) { vp_bg_mat = c->r[5]; if (vp_bg_mat < NMAT) clear_argb = mat_colour[vp_bg_mat]; RET(DD_OK); }
static void vp_from(SH4 *c, uint32_t d) { vp_x = rd32(c, d + 4); vp_y = rd32(c, d + 8); vp_w = rd32(c, d + 12); vp_h = rd32(c, d + 16); }
M(vp_SetViewport) { vp_from(c, c->r[5]); RET(DD_OK); }
M(vp_SetViewport2) { vp_from(c, c->r[5]); RET(DD_OK); }
M(vp_GetViewport2) {
    uint32_t d = c->r[5];
    wr32(c, d + 4, vp_x); wr32(c, d + 8, vp_y); wr32(c, d + 12, vp_w); wr32(c, d + 16, vp_h);
    RET(DD_OK);
}
M(vp_Clear) { if (vp_bg_mat && vp_bg_mat < NMAT) clear_argb = mat_colour[vp_bg_mat]; RET(DD_OK); }
M(vp_Clear2) { if (c->r[6] & 1) clear_argb = WARG(4) | 0xFF000000u; RET(DD_OK); }
static const Method m_vp[] = {
    {"QueryInterface", 0}, {"AddRef", AddRef}, {"Release", Release},
    {"Initialize", 0}, {"GetViewport", 0}, {"SetViewport", vp_SetViewport}, {"TransformVertices", 0},
    {"LightElements", 0}, {"SetBackground", vp_SetBackground}, {"GetBackground", 0}, {"SetBackgroundDepth", 0},
    {"GetBackgroundDepth", 0}, {"Clear", vp_Clear}, {"AddLight", 0}, {"DeleteLight", 0}, {"NextLight", 0},
    {"GetViewport2", vp_GetViewport2}, {"SetViewport2", vp_SetViewport2}, {"SetBackgroundDepth2", 0},
    {"GetBackgroundDepth2", 0}, {"Clear2", vp_Clear2},
};
static const Method m_light[] = {
    {"QueryInterface", 0}, {"AddRef", AddRef}, {"Release", Release}, {"Initialize", 0}, {"SetLight", 0}, {"GetLight", 0},
};

/* ---- IDirect3DDevice3 ------------------------------------------------------------------------------ */
static uint32_t vt_dev, d3d_obj, dd_obj;
/* D3DDEVICEDESC (DirectX 6, 252 bytes): a PowerVR-like hardware device */
static void put_devdesc(SH4 *c, uint32_t d) {
    uint32_t size = rd32(c, d);
    if (size < 4 || size > 252) size = 252;
    for (uint32_t i = 4; i < size; i += 4) wr32(c, d + i, 0);
    wr32(c, d, size);
    wr32(c, d + 4, 0x7FF);                                       /* every field valid */
    wr32(c, d + 8, 2);                                           /* D3DCOLOR_RGB */
    wr32(c, d + 12, 0x000BFFFF);                                 /* device caps: hardware rasterisation, TL vertices ... */
    for (uint32_t pc = 44; pc < 156 && pc + 56 <= size; pc += 56) {   /* line and triangle caps */
        wr32(c, d + pc, 56);
        for (uint32_t k = 4; k < 48; k += 4) wr32(c, d + pc + k, 0xFFFFFFFFu);
    }
    if (size >= 168) { wr32(c, d + 156, 0x400 | 0x100); wr32(c, d + 160, 0x400 | 0x200 | 0x100); }
    if (size >= 188) {
        wr32(c, d + 164, 0); wr32(c, d + 168, 0xFFFF);
        wr32(c, d + 172, 8); wr32(c, d + 176, 8); wr32(c, d + 180, 1024); wr32(c, d + 184, 1024);
    }
    if (size >= 252) {
        wr32(c, d + 204, 1024); wr32(c, d + 208, 8);
        wr32(c, d + 240, 2);                                     /* FVF caps: 2 texture coordinate sets */
        wr32(c, d + 244, 0xFFFFFFFFu);
        wr16(c, d + 248, 1); wr16(c, d + 250, 1);
    }
}
M(dev_GetCaps) { if (c->r[5]) put_devdesc(c, c->r[5]); if (c->r[6]) put_devdesc(c, c->r[6]); RET(DD_OK); }
M(dev_BeginScene) { in_scene = 1; RET(DD_OK); }
M(dev_EndScene) { in_scene = 0; render_scene(); RET(DD_OK); }
M(dev_GetDirect3D) { wr32(c, c->r[5], d3d_obj); RET(DD_OK); }
M(dev_SetRenderState) {
    uint32_t st = c->r[5], v = c->r[6];
    if (st < 256) rs[st] = v;
    if (st == 1) cur_tex = v ? (int)v : -1;                      /* TEXTUREHANDLE (DirectX 5 style) */
    RET(DD_OK);
}
M(dev_GetRenderState) { uint32_t st = c->r[5]; wr32(c, c->r[6], st < 256 ? rs[st] : 0); RET(DD_OK); }
M(dev_SetTexture) {
    if (c->r[5] == 0) {
        int i = obj_index(c, c->r[6]);
        cur_tex = (i > 0 && i < NSURF) ? i : -1;
    }
    RET(DD_OK);
}
M(dev_GetTexture) { wr32(c, c->r[6], cur_tex > 0 && surf[cur_tex].texobj ? surf[cur_tex].texobj : 0); RET(DD_OK); }
M(dev_SetTextureStageState) { uint32_t s = c->r[5], t = c->r[6]; if (s < 8 && t < 32) tss[s][t] = c->r[7]; RET(DD_OK); }
M(dev_GetTextureStageState) { uint32_t s = c->r[5], t = c->r[6]; wr32(c, c->r[7], s < 8 && t < 32 ? tss[s][t] : 0); RET(DD_OK); }
static float *mat_of(uint32_t type) { return type == 1 ? mat_world : type == 2 ? mat_view : type == 3 ? mat_proj : NULL; }
M(dev_SetTransform) {
    float *m = mat_of(c->r[5]);
    if (m) for (int i = 0; i < 16; i++) { uint32_t b = rd32(c, c->r[6] + 4u * (uint32_t)i); memcpy(&m[i], &b, 4); }
    RET(DD_OK);
}
M(dev_GetTransform) {
    float *m = mat_of(c->r[5]);
    if (m) for (int i = 0; i < 16; i++) { uint32_t b; memcpy(&b, &m[i], 4); wr32(c, c->r[6] + 4u * (uint32_t)i, b); }
    RET(DD_OK);
}
M(dev_DrawPrimitive) { draw(c, c->r[5], c->r[6], c->r[7], WARG(4), 0, 0); RET(DD_OK); }
M(dev_DrawIndexedPrimitive) { draw(c, c->r[5], c->r[6], c->r[7], WARG(4), WARG(5), WARG(6)); RET(DD_OK); }
M(dev_EnumTextureFormats) {
    uint32_t cb = c->r[5], ctx = c->r[6], pf = wce_alloc(32);
    static const uint32_t f[3][5] = {{0x40, 0xF800, 0x07E0, 0x001F, 0}, {0x41, 0x7C00, 0x03E0, 0x001F, 0x8000},
                                     {0x41, 0x0F00, 0x00F0, 0x000F, 0xF000}};
    for (int i = 0; i < 3; i++) {
        wr32(c, pf, 32); wr32(c, pf + 4, f[i][0]); wr32(c, pf + 8, 0); wr32(c, pf + 12, 16);
        wr32(c, pf + 16, f[i][1]); wr32(c, pf + 20, f[i][2]); wr32(c, pf + 24, f[i][3]); wr32(c, pf + 28, f[i][4]);
        uint32_t a[2] = {pf, ctx};
        if (wince_call(c, cb, 2, a) == 0) break;                 /* D3DENUMRET_CANCEL */
    }
    RET(DD_OK);
}
M(dev_SetCurrentViewport) { RET(DD_OK); }
M(dev_AddViewport) { RET(DD_OK); }
M(dev_SetRenderTarget) { int i = obj_index(c, c->r[5]); if (i > 0) render_target = i; RET(DD_OK); }
M(dev_GetRenderTarget) { wr32(c, c->r[5], render_target > 0 ? surf_obj(render_target) : 0); RET(DD_OK); }
M(dev_ValidateDevice) { if (c->r[5]) wr32(c, c->r[5], 1); RET(DD_OK); }
static const Method m_dev[] = {
    {"QueryInterface", 0}, {"AddRef", AddRef}, {"Release", Release},
    {"GetCaps", dev_GetCaps}, {"GetStats", 0}, {"AddViewport", dev_AddViewport}, {"DeleteViewport", 0},
    {"NextViewport", 0}, {"EnumTextureFormats", dev_EnumTextureFormats}, {"BeginScene", dev_BeginScene},
    {"EndScene", dev_EndScene}, {"GetDirect3D", dev_GetDirect3D}, {"SetCurrentViewport", dev_SetCurrentViewport},
    {"GetCurrentViewport", 0}, {"SetRenderTarget", dev_SetRenderTarget}, {"GetRenderTarget", dev_GetRenderTarget},
    {"Begin", 0}, {"BeginIndexed", 0}, {"Vertex", 0}, {"Index", 0}, {"End", 0},
    {"GetRenderState", dev_GetRenderState}, {"SetRenderState", dev_SetRenderState}, {"GetLightState", 0},
    {"SetLightState", 0}, {"SetTransform", dev_SetTransform}, {"GetTransform", dev_GetTransform},
    {"MultiplyTransform", 0}, {"DrawPrimitive", dev_DrawPrimitive}, {"DrawIndexedPrimitive", dev_DrawIndexedPrimitive},
    {"SetClipStatus", 0}, {"GetClipStatus", 0}, {"DrawPrimitiveStrided", 0}, {"DrawIndexedPrimitiveStrided", 0},
    {"DrawPrimitiveVB", 0}, {"DrawIndexedPrimitiveVB", 0}, {"ComputeSphereVisibility", 0}, {"GetTexture", dev_GetTexture},
    {"SetTexture", dev_SetTexture}, {"GetTextureStageState", dev_GetTextureStageState},
    {"SetTextureStageState", dev_SetTextureStageState}, {"ValidateDevice", dev_ValidateDevice},
};

/* ---- IDirect3D3 ------------------------------------------------------------------------------------- */
static uint32_t gstring(const char *s) { uint32_t a = wce_alloc((uint32_t)strlen(s) + 1); memcpy(wce_ptr(a), s, strlen(s) + 1); return a; }
M(d3d_QueryInterface) { wr32(c, c->r[6], THIS); RET(DD_OK); }
M(d3d_EnumDevices) {
    uint32_t cb = c->r[5], ctx = c->r[6];
    uint32_t guid = wce_alloc(16), hw = wce_alloc(252), sw = wce_alloc(252);
    uint8_t g[16]; guid_bytes(IID_HAL, g); memcpy(wce_ptr(guid), g, 16);
    wr32(c, hw, 252); put_devdesc(c, hw);
    wr32(c, sw, 252);
    uint32_t a[6] = {guid, gstring("PowerVR Direct3D HAL"), gstring("Direct3D HAL"), hw, sw, ctx};
    wince_call(c, cb, 6, a);
    RET(DD_OK);
}
M(d3d_CreateDevice) {
    int t = obj_index(c, c->r[6]);
    if (t > 0) render_target = t;
    wr32(c, c->r[7], new_obj(vt_dev, K_DEV, 0));
    hle_note("Direct3D device created (render target: surface %d, %ux%u)", t, t > 0 ? surf[t].w : 0, t > 0 ? surf[t].h : 0);
    RET(DD_OK);
}
M(d3d_CreateViewport) { wr32(c, c->r[5], new_obj(vt_vp, K_VP, 0)); RET(DD_OK); }
M(d3d_CreateMaterial) {
    int i = nmat < NMAT - 1 ? nmat++ : NMAT - 1;
    mat_colour[i] = 0xFF000000u;
    wr32(c, c->r[5], new_obj(vt_mat, K_MAT, i));
    RET(DD_OK);
}
M(d3d_CreateLight) { wr32(c, c->r[5], new_obj(vt_light, K_LIGHT, 0)); RET(DD_OK); }
M(d3d_EnumZBufferFormats) {
    uint32_t cb = c->r[6], ctx = c->r[7], pf = wce_alloc(32);
    wr32(c, pf, 32); wr32(c, pf + 4, 0x400); wr32(c, pf + 12, 16); wr32(c, pf + 20, 0xFFFF);   /* DDPF_ZBUFFER, 16 bits */
    uint32_t a[2] = {pf, ctx};
    wince_call(c, cb, 2, a);
    RET(DD_OK);
}
static const Method m_d3d[] = {
    {"QueryInterface", d3d_QueryInterface}, {"AddRef", AddRef}, {"Release", Release},
    {"EnumDevices", d3d_EnumDevices}, {"CreateLight", d3d_CreateLight}, {"CreateMaterial", d3d_CreateMaterial},
    {"CreateViewport", d3d_CreateViewport}, {"FindDevice", 0}, {"CreateDevice", d3d_CreateDevice},
    {"CreateVertexBuffer", 0}, {"EnumZBufferFormats", d3d_EnumZBufferFormats}, {"EvictManagedTextures", 0},
};

/* ---- IDirectDraw / IDirectDraw4 ------------------------------------------------------------------------ */
static uint32_t vt_dd, vt_d3d;
M(dd_QueryInterface) {
    uint32_t g = c->r[5], out = c->r[6];
    if (is_guid(c, g, IID_D3D3) || is_guid(c, g, IID_D3D2) || is_guid(c, g, IID_D3D)) {
        if (!d3d_obj) d3d_obj = new_obj(vt_d3d, K_D3D, 0);
        wr32(c, out, d3d_obj); RET(DD_OK); return;
    }
    if (is_guid(c, g, IID_DD) || is_guid(c, g, IID_DD2) || is_guid(c, g, IID_DD4)) { wr32(c, out, THIS); RET(DD_OK); return; }
    log_guid(c, "DirectDraw::QueryInterface", g);
    wr32(c, out, 0); RET(E_NOINTERFACE);
}
M(dd_SetCooperativeLevel) { RET(DD_OK); }
M(dd_SetDisplayMode) {
    if (c->r[5] != SCR_W || c->r[6] != SCR_H || c->r[7] != 16)
        hle_note("SetDisplayMode %ux%u, %u bits: shown as 640x480 RGB565", c->r[5], c->r[6], c->r[7]);
    RET(DD_OK);
}
M(dd_RestoreDisplayMode) { RET(DD_OK); }
static uint32_t surf_fb_next;
M(dd_CreateSurface) {
    uint32_t d = c->r[5], out = c->r[6];
    uint32_t flags = rd32(c, d + 4), caps = rd32(c, d + 104);
    int i = surf_new();
    if (i < 0) { RET(DDERR_INVALIDPARAMS); return; }
    Surf *s = &surf[i];
    s->caps = caps; s->fb = ~0u;
    s->w = (flags & 4) ? rd32(c, d + 12) : SCR_W;
    s->h = (flags & 2) ? rd32(c, d + 8) : SCR_H;
    set_565(s);
    if (flags & 0x1000) {                                        /* DDSD_PIXELFORMAT */
        s->pfflags = rd32(c, d + 72 + 4) & ~1u; s->fourcc = rd32(c, d + 72 + 8); s->bpp = rd32(c, d + 72 + 12);
        s->rmask = rd32(c, d + 72 + 16); s->gmask = rd32(c, d + 72 + 20); s->bmask = rd32(c, d + 72 + 24);
        s->amask = rd32(c, d + 72 + 28);
        fmt_from_masks(s);
        if (s->fmt < 0) hle_note("surface %ux%u in a pixel format not drawn yet (%u bits, flags %X, masks %X %X %X %X, FourCC %08X)",
                                 s->w, s->h, s->bpp, s->pfflags, s->rmask, s->gmask, s->bmask, s->amask, s->fourcc);
    }
    if (s->bpp == 0) s->bpp = 16;
    s->pitch = s->w * (s->bpp / 8);
    if (caps & 0x200) {                                          /* PRIMARYSURFACE */
        s->role = R_PRIMARY; s->w = SCR_W; s->h = SCR_H; s->pitch = SCR_W * 2; set_565(s);
        s->fb = FB0; primary = i;
        if ((flags & 0x20) && rd32(c, d + 20)) {                 /* BACKBUFFERCOUNT: one back buffer */
            int b = surf_new();
            surf[b] = *s; surf[b].obj = 0; surf[b].texobj = 0; surf[b].back = -1; surf[b].refs = 1;
            surf[b].role = R_BACK; surf[b].fb = FB1; surf[b].caps = (caps & ~0x200u) | 0x4 | 0x2000;
            s->back = b;
            render_target = b;
        }
        show(s->fb);
        surf_fb_next = 1;
    } else if (caps & 0x20000) {                                 /* ZBUFFER */
        s->role = R_ZBUF; s->bpp = 16; s->pitch = s->w * 2; s->fmt = -1;
    } else if (caps & 0x1000) {                                  /* TEXTURE */
        s->role = R_TEXTURE;
        if (flags & 0x10000) { s->has_ckey = 1; s->ckey = rd32(c, d + 64); }
    } else {
        s->role = R_PLAIN;
    }
    wr32(c, out, surf_obj(i));
    RET(DD_OK);
}
M(dd_GetCaps) {
    for (int k = 0; k < 2; k++) {
        uint32_t p = c->r[5 + k];
        if (!p) continue;
        uint32_t size = rd32(c, p);
        if (size < 8 || size > 400) size = 380;
        for (uint32_t i = 4; i < size; i += 4) wr32(c, p + i, 0);
        wr32(c, p, size);
        wr32(c, p + 4, k ? 0 : 0x1 | 0x40 | 0x400000 | 0x4000000);   /* 3D, BLT, COLORKEY, BLTCOLORFILL */
    }
    RET(DD_OK);
}
static void mode_desc(SH4 *c, uint32_t d) {
    Surf s; memset(&s, 0, sizeof s);
    s.w = SCR_W; s.h = SCR_H; s.pitch = SCR_W * 2; set_565(&s);
    put_desc(c, d, &s, 0);
}
M(dd_GetDisplayMode) { mode_desc(c, c->r[5]); RET(DD_OK); }
M(dd_EnumDisplayModes) {
    uint32_t ctx = c->r[7], cb = WARG(4), d = wce_alloc(124);
    wr32(c, d, 124); mode_desc(c, d);
    uint32_t a[2] = {d, ctx};
    wince_call(c, cb, 2, a);
    RET(DD_OK);
}
M(dd_GetAvailableVidMem) {
    if (c->r[6]) wr32(c, c->r[6], 8u << 20);
    if (c->r[7]) wr32(c, c->r[7], TEX_HI - TEX_LO - vram_used);
    RET(DD_OK);
}
M(dd_WaitForVerticalBlank) { wait_vblank(c); RET(DD_OK); }
M(dd_CreateClipper) { wr32(c, c->r[6], new_obj(make_vtbl("Clipper", m_light, 3), K_CLIP, 0)); RET(DD_OK); }
M(dd_CreatePalette) { wr32(c, c->r[7], new_obj(make_vtbl("Palette", m_light, 3), K_PAL, 0)); RET(DD_OK); }
M(dd_TestCooperativeLevel) { RET(DD_OK); }
static const Method m_dd[] = {
    {"QueryInterface", dd_QueryInterface}, {"AddRef", AddRef}, {"Release", Release},
    {"Compact", 0}, {"CreateClipper", dd_CreateClipper}, {"CreatePalette", dd_CreatePalette},
    {"CreateSurface", dd_CreateSurface}, {"DuplicateSurface", 0}, {"EnumDisplayModes", dd_EnumDisplayModes},
    {"EnumSurfaces", 0}, {"FlipToGDISurface", 0}, {"GetCaps", dd_GetCaps}, {"GetDisplayMode", dd_GetDisplayMode},
    {"GetFourCCCodes", 0}, {"GetGDISurface", 0}, {"GetMonitorFrequency", 0}, {"GetScanLine", 0},
    {"GetVerticalBlankStatus", 0}, {"Initialize", 0}, {"RestoreDisplayMode", dd_RestoreDisplayMode},
    {"SetCooperativeLevel", dd_SetCooperativeLevel}, {"SetDisplayMode", dd_SetDisplayMode},
    {"WaitForVerticalBlank", dd_WaitForVerticalBlank}, {"GetAvailableVidMem", dd_GetAvailableVidMem},
    {"GetSurfaceFromDC", 0}, {"RestoreAllSurfaces", 0}, {"TestCooperativeLevel", dd_TestCooperativeLevel},
    {"GetDeviceIdentifier", 0},
};

#define N(a) ((int)(sizeof a / sizeof a[0]))
void wce_DirectDrawCreate(SH4 *c) {
    if (!vt_dd) {
        vt_dd = make_vtbl("IDirectDraw4", m_dd, N(m_dd));
        vt_surf = make_vtbl("IDirectDrawSurface4", m_surf, N(m_surf));
        vt_tex = make_vtbl("IDirect3DTexture2", m_tex, N(m_tex));
        vt_d3d = make_vtbl("IDirect3D3", m_d3d, N(m_d3d));
        vt_dev = make_vtbl("IDirect3DDevice3", m_dev, N(m_dev));
        vt_vp = make_vtbl("IDirect3DViewport3", m_vp, N(m_vp));
        vt_mat = make_vtbl("IDirect3DMaterial3", m_mat, N(m_mat));
        vt_light = make_vtbl("IDirect3DLight", m_light, N(m_light));
        for (int i = 0; i < 16; i++) mat_world[i] = mat_view[i] = mat_proj[i] = (i % 5 == 0) ? 1.f : 0.f;
        rs[7] = 1; rs[14] = 1; rs[23] = 4; rs[19] = 2; rs[20] = 1; rs[9] = 2; rs[22] = 3;
    }
    if (!dd_obj) dd_obj = new_obj(vt_dd, K_DD, 0);
    wr32(c, c->r[5], dd_obj);
    hle_note("DirectDraw created");
    RET(DD_OK);
}

void d3d_report(FILE *out) {
    if (!vt_dd) return;
    unsigned tex = 0, plain = 0;
    for (int i = 1; i < nsurf; i++) if (surf[i].used) { tex += surf[i].role == R_TEXTURE; plain += surf[i].role == R_PLAIN; }
    fprintf(out, "Direct3D: %lu surfaces freed; %lu textures could not get VRAM\n", n_freed, vram_full);
    fprintf(out, "Direct3D: %lu frames flipped, %lu scenes drawn, %lu primitives (%lu triangles), %lu texture uploads; "
            "%u textures alive (VRAM peak %u KB), %u plain surfaces\n", n_frames, n_scenes, n_prims, n_tris, n_uploads, tex,
            vram_peak / 1024, plain);
    for (int k = 0; k < nfvf; k++) fprintf(out, "  vertex format %08X: %lu draws\n", fvf_kind[k], fvf_seen[k]);
}
