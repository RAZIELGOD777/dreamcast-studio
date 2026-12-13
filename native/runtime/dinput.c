/* Dreamcast Studio native runtime: DirectInput for Windows CE games. MIT licence.
 *
 * Windows CE Dreamcast games read the controller through DirectInput (IDirectInput, IDirectInputDevice2):
 * EnumDevices lists one joystick per plugged-in controller, GetDeviceState fills a DIJOYSTATE.
 * The pads come from the maple bus model (maple_get_pad), so the window's keys, a game controller and
 * the M1_PRESS script work the same as for other games.
 *
 * DIJOYSTATE for a Dreamcast controller, as games expect it (11 buttons, 2 axes):
 *   lX, lY: analogue stick; rgbButtons in the order of the controller's own button bits (without C, Z):
 *   0 B, 1 A, 2 Start, 3 Up, 4 Down, 5 Left, 6 Right, 7 Y, 8 X, then 9 right trigger, 10 left trigger
 *   (the triggers as 0-255 pressure). Checked on Ducati World: index 1 is the "A" of its dialogs, and
 *   its soft reset reads 0 1 2 7 8 (A+B+X+Y+Start).
 * Written from the DirectInput 5 interface definitions; objects live in program memory like the
 * DirectDraw ones (d3d.c). */
#include <stdio.h>
#include <string.h>
#include "sh4rt.h"
#include "rt.h"
#include "m1.h"
#include "maple.h"
#include "wince.h"

#define DI_OK 0u
#define E_NOINTERFACE 0x80004002u
#define DIERR_NOTACQUIRED 0x8007000Cu
#define NBUTTONS 11
#define NPORTS 1                         /* the controller in port A */

typedef struct { const char *name; void (*fn)(SH4 *c); } Method;
static uint32_t vt_di, vt_dev, di_obj, dev_obj[4];
static int acquired[4];
static int32_t range_min[2] = {-128, -128}, range_max[2] = {127, 127};
static unsigned long n_states;

#define THIS c->r[4]
#define RET(v) (c->r[0] = (uint32_t)(v))
#define M(n) static void n(SH4 *c)

static uint32_t make_vtbl(const char *iface, const Method *m, int n) {
    uint32_t v = wce_alloc(4u * (uint32_t)n);
    for (int i = 0; i < n; i++) {
        char name[64];
        snprintf(name, sizeof name, "%s::%s", iface, m[i].name);
        uint32_t t = wince_thunk_fn("DINPUT", name, m[i].fn, DI_OK);
        memcpy(wce_ptr(v + 4u * (uint32_t)i), &t, 4);
    }
    return v;
}
static uint32_t new_obj(uint32_t vtbl, uint32_t index) {
    uint32_t o = wce_alloc(16);
    uint32_t w[4] = {vtbl, 1, 0, index};
    memcpy(wce_ptr(o), w, 16);
    return o;
}
static int port_of(SH4 *c) { uint32_t p = rd32(c, THIS + 12); return p < 4 ? (int)p : 0; }

M(AddRef) { uint32_t r = rd32(c, THIS + 4) + 1; wr32(c, THIS + 4, r); RET(r); }
M(Release) { uint32_t r = rd32(c, THIS + 4); if (r) r--; wr32(c, THIS + 4, r); RET(r); }
M(QueryInterface) { wr32(c, c->r[6], THIS); RET(DI_OK); }

static void put_guid(SH4 *c, uint32_t at, uint32_t d1, uint16_t d2, uint16_t d3, const uint8_t d4[8]) {
    wr32(c, at, d1); wr16(c, at + 4, d2); wr16(c, at + 6, d3);
    for (int i = 0; i < 8; i++) wr8(c, at + 8 + (uint32_t)i, d4[i]);
}
static const uint8_t di_tail[8] = {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
static void put_wstr(SH4 *c, uint32_t at, const char *s, int max) {
    int i = 0;
    for (; s[i] && i < max - 1; i++) wr16(c, at + 2u * (uint32_t)i, (uint8_t)s[i]);
    wr16(c, at + 2u * (uint32_t)i, 0);
}
/* DIDEVICEINSTANCEW, 1100 bytes */
static void put_instance(SH4 *c, uint32_t d, int port) {
    for (uint32_t i = 4; i < 1100; i += 4) wr32(c, d + i, 0);
    wr32(c, d, 1100);
    static const uint8_t tail[8] = {'D', 'C', 'S', 't', 'u', 'd', 'i', 'o'};
    put_guid(c, d + 4, 0x4D41504Cu + (uint32_t)port, 0, 0, tail);          /* instance: one per port */
    put_guid(c, d + 20, 0x4D41504Cu, 0x0001, 0, tail);                   /* product: Dreamcast controller */
    wr32(c, d + 36, 0x504);                                              /* joystick, gamepad */
    put_wstr(c, d + 40, "Dreamcast Controller", 260);
    put_wstr(c, d + 560, "Dreamcast Controller", 260);
}

/* ---- IDirectInputDevice2W ---------------------------------------------------------------------- */
M(dev_GetCapabilities) {                                 /* DIDEVCAPS */
    uint32_t d = c->r[5], size = rd32(c, d);
    if (size < 8 || size > 64) size = 44;
    for (uint32_t i = 4; i < size; i += 4) wr32(c, d + i, 0);
    wr32(c, d + 4, 1 | 4);                                               /* ATTACHED, POLLEDDEVICE */
    wr32(c, d + 8, 0x504);
    wr32(c, d + 12, 2);                                                  /* axes */
    wr32(c, d + 16, NBUTTONS);
    wr32(c, d + 20, 0);                                                  /* POVs */
    RET(DI_OK);
}
/* objects: X and Y axes, then the buttons; DIDEVICEOBJECTINSTANCEW (576 bytes) */
M(dev_EnumObjects) {
    uint32_t cb = c->r[5], ctx = c->r[6], flags = c->r[7];
    uint32_t o = wce_alloc(576);
    for (int k = 0; k < 2 + NBUTTONS; k++) {
        int axis = k < 2;
        uint32_t type = axis ? (2u | (uint32_t)k << 8) : (4u | (uint32_t)(k - 2) << 8);
        if (flags && !(flags & type & 0xFF)) continue;
        for (uint32_t i = 0; i < 576; i += 4) wr32(c, o + i, 0);
        wr32(c, o, 576);
        put_guid(c, o + 4, axis ? 0xA36D02E0u + (uint32_t)k : 0xA36D02F0u, 0xC9F3, 0x11CF, di_tail);
        wr32(c, o + 20, axis ? 4u * (uint32_t)k : 48u + (uint32_t)(k - 2));
        wr32(c, o + 24, type);
        char name[16];
        if (axis) snprintf(name, sizeof name, "%c axis", 'X' + k); else snprintf(name, sizeof name, "Button %d", k - 2);
        put_wstr(c, o + 32, name, 260);
        uint32_t a[2] = {o, ctx};
        if (wince_call(c, cb, 2, a) == 0) break;                         /* DIENUM_STOP */
    }
    wce_free(o);
    RET(DI_OK);
}
/* properties: only DIPROP_RANGE (4) matters; DIPROPHEADER {size, headersize, obj, how}, then min, max */
static int prop_axis(SH4 *c, uint32_t hdr) {
    uint32_t obj = rd32(c, hdr + 8), how = rd32(c, hdr + 12);
    if (how == 0) return -1;                                             /* the whole device */
    if (how == 1) return obj == 0 ? 0 : obj == 4 ? 1 : -2;               /* by offset */
    return ((obj >> 8) & 0xFF) < 2 && (obj & 3) ? (int)((obj >> 8) & 0xFF) : -2;   /* by id */
}
M(dev_SetProperty) {
    uint32_t prop = c->r[5], hdr = c->r[6];
    if (prop == 4) {
        int a = prop_axis(c, hdr);
        for (int k = 0; k < 2; k++) if (a == -1 || a == k) { range_min[k] = (int32_t)rd32(c, hdr + 16); range_max[k] = (int32_t)rd32(c, hdr + 20); }
    }
    RET(DI_OK);
}
M(dev_GetProperty) {
    uint32_t prop = c->r[5], hdr = c->r[6];
    if (prop == 4) {
        int a = prop_axis(c, hdr);
        int k = a == 1 ? 1 : 0;
        wr32(c, hdr + 16, (uint32_t)range_min[k]); wr32(c, hdr + 20, (uint32_t)range_max[k]);
    } else if (rd32(c, hdr) >= 20) wr32(c, hdr + 16, 0);
    RET(DI_OK);
}
M(dev_Acquire) { acquired[port_of(c)] = 1; RET(DI_OK); }
M(dev_Unacquire) { acquired[port_of(c)] = 0; RET(DI_OK); }
static int32_t scale(int k, uint8_t v) {                                  /* stick 0..255, centre 128 */
    int64_t lo = range_min[k], hi = range_max[k];
    return (int32_t)(lo + ((int64_t)v * (hi - lo) + 127) / 255);
}
M(dev_GetDeviceState) {
    int port = port_of(c);
    uint32_t size = c->r[5], d = c->r[6];
    if (!acquired[port]) { RET(DIERR_NOTACQUIRED); return; }
    Pad p;
    maple_get_pad(port, &p);
    uint8_t st[80];
    memset(st, 0, sizeof st);
    int32_t x = scale(0, p.jx), y = scale(1, p.jy);
    memcpy(st + 0, &x, 4); memcpy(st + 4, &y, 4);
    memset(st + 32, 0xFF, 16);                                           /* POVs: centred */
    static const int bit[9] = {1, 2, 3, 4, 5, 6, 7, 9, 10};              /* B A Start Up Down Left Right Y X */
    for (int i = 0; i < 9; i++) st[48 + i] = (p.buttons >> bit[i]) & 1 ? 0x80 : 0;
    st[48 + 9] = p.rt;
    st[48 + 10] = p.lt;
    for (uint32_t i = 0; i < size && i < 80; i++) wr8(c, d + i, st[i]);
    for (uint32_t i = 80; i < size; i++) wr8(c, d + i, 0);
    n_states++;
    RET(DI_OK);
}
M(dev_GetDeviceInfo) { put_instance(c, c->r[5], port_of(c)); RET(DI_OK); }
static const Method m_dev[] = {
    {"QueryInterface", QueryInterface}, {"AddRef", AddRef}, {"Release", Release},
    {"GetCapabilities", dev_GetCapabilities}, {"EnumObjects", dev_EnumObjects}, {"GetProperty", dev_GetProperty},
    {"SetProperty", dev_SetProperty}, {"Acquire", dev_Acquire}, {"Unacquire", dev_Unacquire},
    {"GetDeviceState", dev_GetDeviceState}, {"GetDeviceData", 0}, {"SetDataFormat", 0},
    {"SetEventNotification", 0}, {"SetCooperativeLevel", 0}, {"GetObjectInfo", 0},
    {"GetDeviceInfo", dev_GetDeviceInfo}, {"RunControlPanel", 0}, {"Initialize", 0},
    {"CreateEffect", 0}, {"EnumEffects", 0}, {"GetEffectInfo", 0}, {"GetForceFeedbackState", 0},
    {"SendForceFeedbackCommand", 0}, {"EnumCreatedEffectObjects", 0}, {"Escape", 0}, {"Poll", 0},
    {"SendDeviceData", 0},
};

/* ---- IDirectInputW ------------------------------------------------------------------------------- */
static int guid_port(SH4 *c, uint32_t g) {
    uint32_t d1 = rd32(c, g);
    return d1 >= 0x4D41504Cu && d1 < 0x4D41504Cu + 4 ? (int)(d1 - 0x4D41504Cu) : -1;
}
M(di_CreateDevice) {
    int port = guid_port(c, c->r[5]);
    if (port < 0) { hle_note("DirectInput CreateDevice: not a controller"); wr32(c, c->r[6], 0); RET(E_NOINTERFACE); return; }
    if (!dev_obj[port]) dev_obj[port] = new_obj(vt_dev, (uint32_t)port);
    wr32(c, c->r[6], dev_obj[port]);
    RET(DI_OK);
}
M(di_EnumDevices) {
    uint32_t type = c->r[5], cb = c->r[6], ctx = c->r[7];
    if (type == 0 || type == 4) {
        uint32_t inst = wce_alloc(1100);
        for (int port = 0; port < NPORTS; port++) {
            put_instance(c, inst, port);
            uint32_t a[2] = {inst, ctx};
            if (wince_call(c, cb, 2, a) == 0) break;
        }
        wce_free(inst);
    }
    RET(DI_OK);
}
M(di_GetDeviceStatus) { RET(guid_port(c, c->r[5]) >= 0 && guid_port(c, c->r[5]) < NPORTS ? DI_OK : 1); }
static const Method m_di[] = {
    {"QueryInterface", QueryInterface}, {"AddRef", AddRef}, {"Release", Release},
    {"CreateDevice", di_CreateDevice}, {"EnumDevices", di_EnumDevices}, {"GetDeviceStatus", di_GetDeviceStatus},
    {"RunControlPanel", 0}, {"Initialize", 0},
};

#define N(a) ((int)(sizeof a / sizeof a[0]))
void wce_DirectInputCreateW(SH4 *c) {                     /* (hinst, version, out, outer) */
    if (!vt_di) {
        vt_di = make_vtbl("IDirectInput", m_di, N(m_di));
        vt_dev = make_vtbl("IDirectInputDevice2", m_dev, N(m_dev));
    }
    if (!di_obj) di_obj = new_obj(vt_di, 0);
    wr32(c, c->r[6], di_obj);
    hle_note("DirectInput created (version %X)", c->r[5]);
    RET(DI_OK);
}

void dinput_report(FILE *out) {
    if (!vt_di) return;
    fprintf(out, "DirectInput: %lu controller reads; stick range %d..%d\n", n_states, range_min[0], range_max[0]);
}
