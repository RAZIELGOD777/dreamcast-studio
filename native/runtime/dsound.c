/* Dreamcast Studio native runtime: DirectSound for Windows CE games. MIT licence.
 *
 * Windows CE Dreamcast games play sound through DirectSound (IDirectSound, IDirectSoundBuffer,
 * IDirectSoundNotify). Here every secondary buffer keeps its samples in host memory (on the console
 * they sit in the AICA's sound RAM, not in the game's heap); Lock gives the program a copy in its heap
 * and Unlock copies it back. Playing buffers are mixed into the AICA's output once per 44.1 kHz sample
 * (aica_extra_mix), so they reach the window's audio and M1_WAV like the console's own voices, and
 * their play positions move with the virtual clock even when nothing listens (games that stream poll
 * GetCurrentPosition or wait for notification events).
 * Formats: PCM 8/16-bit and the AICA's own Yamaha 4-bit ADPCM (WAVEFORMATEX tag 0x20, what Dreamcast games
 * mostly use); every buffer keeps a decoded 16-bit copy, made again after each Unlock.
 * Written from the DirectSound interface definitions (method order, DSBUFFERDESC, WAVEFORMATEX). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sh4rt.h"
#include "rt.h"
#include "m1.h"
#include "aica.h"
#include "wince.h"

#define DS_OK 0u
#define E_NOINTERFACE 0x80004002u
#define DSERR_INVALIDPARAM 0x80070057u
#define DSERR_OUTOFMEMORY 0x8007000Eu
#define OUT_RATE 44100.0

typedef struct { const char *name; void (*fn)(SH4 *c); } Method;

typedef struct {
    int used, primary, refs;
    uint32_t obj, notify_obj;
    uint8_t *data;                 /* the samples, host memory */
    uint32_t bytes;
    uint32_t rate, chans, bits, align, flags;
    int adpcm;
    uint32_t bpf;                  /* bits per frame */
    int16_t *pcm;                  /* decoded: frames * chans */
    uint32_t frames;
    int playing, looping;
    double pos;                    /* play position in frames */
    int32_t volume, pan;           /* hundredths of a dB */
    float gl, gr;                  /* gains from volume and pan */
    uint32_t stage, stage_bytes;   /* while locked */
    uint32_t lock_off, lock_n1, lock_n2;
    struct { uint32_t off, event; } notes[64];
    int nnotes;
} Buf;
#define NBUF 512
static Buf bufs[NBUF];
static uint32_t vt_ds, vt_buf, vt_notify, ds_obj;
static unsigned long n_created, n_plays, n_locks, n_notes_fired, n_freed, n_unknown_fmt;
static unsigned long mixed_frames;
static int max_playing;

#define THIS c->r[4]
#define RET(v) (c->r[0] = (uint32_t)(v))
#define M(n) static void n(SH4 *c)

static uint32_t make_vtbl(const char *iface, const Method *m, int n) {
    uint32_t v = wce_alloc(4u * (uint32_t)n);
    for (int i = 0; i < n; i++) {
        char name[64];
        snprintf(name, sizeof name, "%s::%s", iface, m[i].name);
        uint32_t t = wince_thunk_fn("DSOUND", name, m[i].fn, DS_OK);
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
static Buf *B(SH4 *c) {
    uint32_t i = THIS ? rd32(c, THIS + 12) : 0;
    return i > 0 && i < NBUF && bufs[i].used ? &bufs[i] : NULL;
}
static void gains(Buf *b) {
    float g = b->volume <= -10000 ? 0.0f : powf(10.0f, (float)b->volume / 2000.0f);
    float l = b->pan > 0 ? powf(10.0f, (float)-b->pan / 2000.0f) : 1.0f;
    float r = b->pan < 0 ? powf(10.0f, (float)b->pan / 2000.0f) : 1.0f;
    b->gl = g * l; b->gr = g * r;
}

/* ---- the mixer: one output sample ------------------------------------------------------------------ */
static inline float sample_at(const Buf *b, uint32_t frame, int ch) {
    if (frame >= b->frames) return 0;
    return (float)b->pcm[frame * b->chans + (uint32_t)(b->chans > 1 ? ch : 0)];
}
static uint32_t byte_of(const Buf *b, uint32_t frame) { return (uint32_t)((uint64_t)frame * b->bpf / 8); }
static uint32_t frame_of(const Buf *b, uint32_t byte) { return b->bpf ? (uint32_t)((uint64_t)byte * 8 / b->bpf) : 0; }

/* Yamaha 4-bit ADPCM as the AICA decodes it (low nibble first); stereo: the nibbles alternate L, R */
static const int adpcm_scale[8] = {230, 230, 230, 230, 307, 409, 512, 614};
static void decode(Buf *b) {
    uint32_t n = b->frames * b->chans;
    if (!b->pcm) b->pcm = calloc(n ? n : 1, 2);
    if (b->adpcm) {
        int cur[2] = {0, 0}, q[2] = {0x7F, 0x7F};
        for (uint32_t i = 0; i < n; i++) {
            int ch = b->chans > 1 ? (int)(i & 1) : 0;
            uint8_t byte = b->data[i >> 1];
            int nib = (i & 1) ? byte >> 4 : byte & 15;
            int d = ((nib & 7) * 2 + 1) * q[ch] / 8;
            int x = cur[ch] + ((nib & 8) ? -d : d);
            cur[ch] = x > 32767 ? 32767 : x < -32768 ? -32768 : x;
            int nq = q[ch] * adpcm_scale[nib & 7] >> 8;
            q[ch] = nq < 0x7F ? 0x7F : nq > 0x6000 ? 0x6000 : nq;
            b->pcm[i] = (int16_t)cur[ch];
        }
    } else if (b->bits == 8) {
        for (uint32_t i = 0; i < n; i++) b->pcm[i] = (int16_t)(((int)b->data[i] - 128) * 256);
    } else memcpy(b->pcm, b->data, (size_t)n * 2);
}
static void fire_notes(Buf *b, double from, double to) {      /* positions passed in [from, to) frames */
    for (int i = 0; i < b->nnotes; i++) {
        uint32_t off = b->notes[i].off;
        if (off == 0xFFFFFFFFu) continue;                     /* DSBPN_OFFSETSTOP: fired on Stop */
        double f = (double)frame_of(b, off);
        if (f >= from && f < to) { wce_event_set(b->notes[i].event); n_notes_fired++; }
    }
}
static void stop_notes(Buf *b) {
    for (int i = 0; i < b->nnotes; i++) if (b->notes[i].off == 0xFFFFFFFFu) { wce_event_set(b->notes[i].event); n_notes_fired++; }
}
static void mix(float *L, float *R, int mixing) {
    int playing = 0;
    for (int i = 1; i < NBUF; i++) {
        Buf *b = &bufs[i];
        if (!b->used || !b->playing || b->primary || !b->pcm) continue;
        playing++;
        uint32_t frames = b->frames;
        if (!frames) { b->playing = 0; continue; }
        if (mixing && b->gl + b->gr > 0) {
            uint32_t f0 = (uint32_t)b->pos, f1 = f0 + 1;
            float t = (float)(b->pos - f0);
            if (f1 >= frames) f1 = b->looping ? 0 : f0;
            float l0 = sample_at(b, f0, 0), l1 = sample_at(b, f1, 0);
            float r0 = sample_at(b, f0, 1), r1 = sample_at(b, f1, 1);
            *L += (l0 + (l1 - l0) * t) * b->gl;
            *R += (r0 + (r1 - r0) * t) * b->gr;
        }
        double from = b->pos;
        b->pos += (double)b->rate / OUT_RATE;
        if (b->nnotes) fire_notes(b, from, b->pos);
        if (b->pos >= frames) {
            if (b->looping) {
                b->pos -= frames;
                if (b->nnotes) fire_notes(b, -1, b->pos);
            } else { b->pos = 0; b->playing = 0; stop_notes(b); }
        }
    }
    if (playing > max_playing) max_playing = playing;
    mixed_frames++;
}

/* ---- IDirectSoundBuffer ---------------------------------------------------------------------------- */
M(buf_AddRef) { Buf *b = B(c); RET(b ? ++b->refs : 0); }
M(buf_Release) {
    Buf *b = B(c);
    if (!b) { RET(0); return; }
    if (--b->refs > 0) { RET(b->refs); return; }
    free(b->data);
    free(b->pcm);
    if (b->stage) wce_free(b->stage);
    if (b->obj) wce_free(b->obj);
    if (b->notify_obj) wce_free(b->notify_obj);
    memset(b, 0, sizeof *b);
    n_freed++;
    RET(0);
}
static int is_notify_iid(SH4 *c, uint32_t g) {            /* IID_IDirectSoundNotify b0210783-89cd-11d0-af08-00a0c925cd16 */
    return rd32(c, g) == 0xB0210783u && rd16(c, g + 4) == 0x89CD && rd16(c, g + 6) == 0x11D0;
}
M(buf_QueryInterface) {
    Buf *b = B(c);
    if (b && is_notify_iid(c, c->r[5])) {
        if (!b->notify_obj) b->notify_obj = new_obj(vt_notify, rd32(c, THIS + 12));
        b->refs++;
        wr32(c, c->r[6], b->notify_obj); RET(DS_OK); return;
    }
    if (b) { b->refs++; wr32(c, c->r[6], THIS); RET(DS_OK); return; }
    wr32(c, c->r[6], 0); RET(E_NOINTERFACE);
}
static uint32_t play_byte(const Buf *b) { return byte_of(b, (uint32_t)b->pos); }
M(buf_GetCurrentPosition) {
    Buf *b = B(c);
    if (!b) { RET(DSERR_INVALIDPARAM); return; }
    uint32_t play = play_byte(b);
    uint32_t ahead = (byte_of(b, b->rate / 100) + b->align - 1) / b->align * b->align;   /* 10 ms */
    uint32_t write = b->playing && b->bytes ? (play + ahead) % b->bytes : play;
    if (c->r[5]) wr32(c, c->r[5], play);
    if (c->r[6]) wr32(c, c->r[6], write);
    RET(DS_OK);
}
static void put_format(SH4 *c, uint32_t w, const Buf *b) {
    wr16(c, w + 2, (uint16_t)b->chans); wr32(c, w + 4, b->rate);
    wr16(c, w, b->adpcm ? 0x20 : 1);
    wr32(c, w + 8, byte_of(b, b->rate)); wr16(c, w + 12, (uint16_t)b->align); wr16(c, w + 14, (uint16_t)b->bits);
}
M(buf_GetFormat) {
    Buf *b = B(c);
    uint32_t w = c->r[5], size = c->r[6];
    if (b && w && size >= 16) { put_format(c, w, b); if (size >= 18) wr16(c, w + 16, 0); }
    if (c->r[7]) wr32(c, c->r[7], 18);
    RET(DS_OK);
}
M(buf_GetCaps) {
    Buf *b = B(c);
    uint32_t d = c->r[5];
    if (b && d) { wr32(c, d + 4, b->flags | 4); wr32(c, d + 8, b->bytes); wr32(c, d + 12, 0); wr32(c, d + 16, 0); }
    RET(DS_OK);
}
M(buf_GetVolume) { Buf *b = B(c); if (b && c->r[5]) wr32(c, c->r[5], (uint32_t)b->volume); RET(DS_OK); }
M(buf_GetPan) { Buf *b = B(c); if (b && c->r[5]) wr32(c, c->r[5], (uint32_t)b->pan); RET(DS_OK); }
M(buf_GetFrequency) { Buf *b = B(c); if (b && c->r[5]) wr32(c, c->r[5], b->rate); RET(DS_OK); }
M(buf_GetStatus) {
    Buf *b = B(c);
    if (c->r[5]) wr32(c, c->r[5], b && b->playing ? (1u | (b->looping ? 4u : 0u)) : 0u);
    RET(DS_OK);
}
/* Lock(offset, bytes, &p1, &n1, &p2, &n2, flags): one copy in the program's heap covers both parts */
M(buf_Lock) {
    Buf *b = B(c);
    uint32_t off = c->r[5], n = c->r[6], pp1 = c->r[7], pn1 = WARG(4), pp2 = WARG(5), pn2 = WARG(6), flags = WARG(7);
    if (!b || b->primary || !b->bytes) { RET(DSERR_INVALIDPARAM); return; }
    if (flags & 1) off = (play_byte(b) + byte_of(b, b->rate / 100)) % b->bytes;   /* FROMWRITECURSOR */
    if (flags & 2) { off = 0; n = b->bytes; }                                       /* ENTIREBUFFER */
    if (n > b->bytes) n = b->bytes;
    off %= b->bytes;
    if (b->stage) { wce_free(b->stage); b->stage = 0; }
    b->stage = wce_alloc(n ? n : 1);
    if (!b->stage) { RET(DSERR_OUTOFMEMORY); return; }
    uint32_t n1 = n < b->bytes - off ? n : b->bytes - off, n2 = n - n1;
    memcpy(wce_ptr(b->stage), b->data + off, n1);
    if (n2) memcpy(wce_ptr(b->stage + n1), b->data, n2);
    b->lock_off = off; b->lock_n1 = n1; b->lock_n2 = n2;
    if (pp1) wr32(c, pp1, b->stage);
    if (pn1) wr32(c, pn1, n1);
    if (pp2) wr32(c, pp2, n2 ? b->stage + n1 : 0);
    if (pn2) wr32(c, pn2, n2);
    n_locks++;
    RET(DS_OK);
}
M(buf_Unlock) {
    Buf *b = B(c);
    if (b && b->stage) {
        uint32_t n1 = c->r[5] < b->lock_n1 ? c->r[5] : b->lock_n1, n2 = WARG(4) < b->lock_n2 ? WARG(4) : b->lock_n2;
        memcpy(b->data + b->lock_off, wce_ptr(b->stage), n1);
        if (n2) memcpy(b->data, wce_ptr(b->stage + b->lock_n1), n2);
        wce_free(b->stage);
        b->stage = 0;
        decode(b);
    }
    RET(DS_OK);
}
M(buf_Play) {
    Buf *b = B(c);
    if (b) { b->playing = 1; b->looping = (c->r[7] & 1) != 0; n_plays++; }     /* (reserved, priority, flags) */
    RET(DS_OK);
}
M(buf_SetCurrentPosition) {
    Buf *b = B(c);
    if (b && b->bytes) b->pos = (double)frame_of(b, c->r[5] % b->bytes);
    RET(DS_OK);
}
M(buf_SetFormat) {                                          /* only the primary buffer's format: ignored */
    RET(DS_OK);
}
M(buf_SetVolume) { Buf *b = B(c); if (b) { b->volume = (int32_t)c->r[5]; gains(b); } RET(DS_OK); }
M(buf_SetPan) { Buf *b = B(c); if (b) { b->pan = (int32_t)c->r[5]; gains(b); } RET(DS_OK); }
M(buf_SetFrequency) {
    Buf *b = B(c);
    if (b) { uint32_t f = c->r[5]; if (f == 0) f = b->align ? b->rate : 22050; if (f >= 100 && f <= 200000) b->rate = f; }
    RET(DS_OK);
}
M(buf_Stop) { Buf *b = B(c); if (b && b->playing) { b->playing = 0; stop_notes(b); } RET(DS_OK); }
M(buf_Restore) { RET(DS_OK); }
static const Method m_buf[] = {
    {"QueryInterface", buf_QueryInterface}, {"AddRef", buf_AddRef}, {"Release", buf_Release},
    {"GetCaps", buf_GetCaps}, {"GetCurrentPosition", buf_GetCurrentPosition}, {"GetFormat", buf_GetFormat},
    {"GetVolume", buf_GetVolume}, {"GetPan", buf_GetPan}, {"GetFrequency", buf_GetFrequency},
    {"GetStatus", buf_GetStatus}, {"Initialize", 0}, {"Lock", buf_Lock}, {"Play", buf_Play},
    {"SetCurrentPosition", buf_SetCurrentPosition}, {"SetFormat", buf_SetFormat}, {"SetVolume", buf_SetVolume},
    {"SetPan", buf_SetPan}, {"SetFrequency", buf_SetFrequency}, {"Stop", buf_Stop}, {"Unlock", buf_Unlock},
    {"Restore", buf_Restore},
};

/* ---- IDirectSoundNotify: SetNotificationPositions(count, DSBPOSITIONNOTIFY[] {offset, event}) -------- */
M(notify_SetNotificationPositions) {
    Buf *b = B(c);
    uint32_t n = c->r[5], arr = c->r[6];
    if (!b) { RET(DSERR_INVALIDPARAM); return; }
    b->nnotes = 0;
    for (uint32_t i = 0; i < n && b->nnotes < 64; i++) {
        b->notes[b->nnotes].off = rd32(c, arr + 8 * i);
        b->notes[b->nnotes].event = rd32(c, arr + 8 * i + 4);
        b->nnotes++;
    }
    RET(DS_OK);
}
static const Method m_notify[] = {
    {"QueryInterface", buf_QueryInterface}, {"AddRef", buf_AddRef}, {"Release", buf_Release},
    {"SetNotificationPositions", notify_SetNotificationPositions},
};

/* ---- IDirectSound ------------------------------------------------------------------------------------ */
static int buf_new(void) {
    for (int i = 1; i < NBUF; i++) if (!bufs[i].used) { memset(&bufs[i], 0, sizeof bufs[i]); bufs[i].used = 1; bufs[i].refs = 1; return i; }
    return -1;
}
/* CreateSoundBuffer(DSBUFFERDESC {size, flags, bytes, reserved, WAVEFORMATEX*}, out, outer) */
M(ds_CreateSoundBuffer) {
    uint32_t d = c->r[5], out = c->r[6];
    int i = buf_new();
    if (i < 0 || !d) { RET(DSERR_OUTOFMEMORY); return; }
    Buf *b = &bufs[i];
    b->flags = rd32(c, d + 4);
    b->primary = (b->flags & 1) != 0;
    b->rate = 22050; b->chans = 2; b->bits = 16;
    uint32_t w = rd32(c, d + 16);
    if (w) {
        uint32_t tag = rd16(c, w);
        b->chans = rd16(c, w + 2); b->rate = rd32(c, w + 4); b->bits = rd16(c, w + 14);
        b->adpcm = tag == 0x20 && b->bits == 4;
        if (!b->adpcm && (tag != 1 || (b->bits != 8 && b->bits != 16)) ) b->chans = 0;
        if (b->chans < 1 || b->chans > 2) {
            if (n_unknown_fmt++ < 8) hle_note("DirectSound buffer in a format not played yet (tag %u, %u bits, %u channels)", tag, b->bits, b->chans);
            b->bits = 16; b->chans = 1; b->adpcm = 0;
        }
    }
    b->bpf = b->chans * b->bits;
    b->align = b->bpf >= 8 ? b->bpf / 8 : 1;
    if (!b->primary) {
        b->bytes = rd32(c, d + 8) / b->align * b->align;
        b->data = calloc(1, b->bytes ? b->bytes : 1);
        if (b->bits == 8) memset(b->data, 0x80, b->bytes);
        b->frames = frame_of(b, b->bytes);
        decode(b);
    }
    gains(b);
    b->obj = new_obj(vt_buf, (uint32_t)i);
    wr32(c, out, b->obj);
    n_created++;
    RET(DS_OK);
}
M(ds_GetCaps) {                                             /* DSCAPS: claim hardware mixing, 64 voices */
    uint32_t d = c->r[5], size = rd32(c, d);
    if (size < 8 || size > 200) size = 96;
    for (uint32_t i = 4; i < size; i += 4) wr32(c, d + i, 0);
    wr32(c, d + 4, 0x1 | 0x2 | 0x4 | 0x10 | 0x20 | 0x40 | 0x400 | 0x800);
    if (size >= 16) { wr32(c, d + 8, 100); wr32(c, d + 12, 48000); }
    if (size >= 28) { wr32(c, d + 16, 1); wr32(c, d + 20, 64); wr32(c, d + 24, 64); }
    if (size >= 40) { wr32(c, d + 28, 64); wr32(c, d + 32, 64); wr32(c, d + 36, 64); }
    if (size >= 80) { wr32(c, d + 68, 2u << 20); wr32(c, d + 72, 2u << 20); wr32(c, d + 76, 2u << 20); }   /* sound RAM */
    RET(DS_OK);
}
M(ds_DuplicateSoundBuffer) {
    uint32_t src = c->r[5], out = c->r[6];
    uint32_t si = src ? rd32(c, src + 12) : 0;
    int i = buf_new();
    if (i < 0 || si == 0 || si >= NBUF || !bufs[si].used) { if (i > 0) bufs[i].used = 0; RET(DSERR_INVALIDPARAM); return; }
    Buf *b = &bufs[i], *s = &bufs[si];
    *b = *s;
    b->refs = 1; b->playing = 0; b->pos = 0; b->stage = 0; b->nnotes = 0; b->notify_obj = 0;
    b->data = malloc(s->bytes ? s->bytes : 1);
    memcpy(b->data, s->data, s->bytes);
    b->pcm = malloc((size_t)(s->frames * s->chans ? s->frames * s->chans : 1) * 2);
    memcpy(b->pcm, s->pcm, (size_t)s->frames * s->chans * 2);
    b->obj = new_obj(vt_buf, (uint32_t)i);
    wr32(c, out, b->obj);
    n_created++;
    RET(DS_OK);
}
M(ds_QueryInterface) { wr32(c, c->r[6], THIS); RET(DS_OK); }
M(ds_GetSpeakerConfig) { if (c->r[5]) wr32(c, c->r[5], 4); RET(DS_OK); }   /* stereo */
M(ds_AddRef) { RET(2); }
M(ds_Release) { RET(1); }
static const Method m_ds[] = {
    {"QueryInterface", ds_QueryInterface}, {"AddRef", ds_AddRef}, {"Release", ds_Release},
    {"CreateSoundBuffer", ds_CreateSoundBuffer}, {"GetCaps", ds_GetCaps},
    {"DuplicateSoundBuffer", ds_DuplicateSoundBuffer}, {"SetCooperativeLevel", 0}, {"Compact", 0},
    {"GetSpeakerConfig", ds_GetSpeakerConfig}, {"SetSpeakerConfig", 0}, {"Initialize", 0},
};

#define N(a) ((int)(sizeof a / sizeof a[0]))
void wce_DirectSoundCreate(SH4 *c) {                      /* (guid, out, outer) */
    if (!vt_ds) {
        vt_ds = make_vtbl("IDirectSound", m_ds, N(m_ds));
        vt_buf = make_vtbl("IDirectSoundBuffer", m_buf, N(m_buf));
        vt_notify = make_vtbl("IDirectSoundNotify", m_notify, N(m_notify));
        aica_extra_mix = mix;
    }
    if (!ds_obj) ds_obj = new_obj(vt_ds, 0);
    wr32(c, c->r[5], ds_obj);
    hle_note("DirectSound created");
    RET(DS_OK);
}
/* DirectSoundEnumerateW(callback(guid, description, module, ctx), ctx): the one sound device */
void wce_DirectSoundEnumerateW(SH4 *c) {
    uint32_t cb = c->r[4], ctx = c->r[5];
    static const char *name = "Dreamcast AICA";
    uint32_t desc = wce_alloc(64), mod = wce_alloc(4);
    for (int i = 0; ; i++) { wr16(c, desc + 2u * (uint32_t)i, (uint8_t)name[i]); if (!name[i]) break; }
    wr16(c, mod, 0);
    uint32_t a[4] = {0, desc, mod, ctx};
    wince_call(c, cb, 4, a);
    wce_free(desc); wce_free(mod);
    RET(DS_OK);
}

void dsound_report(FILE *out) {
    if (!vt_ds) return;
    int alive = 0;
    for (int i = 1; i < NBUF; i++) alive += bufs[i].used;
    fprintf(out, "DirectSound: %lu buffers made (%d alive, %lu freed), %lu plays, %lu locks, %lu notifications, "
            "up to %d playing at once, %.1f s mixed\n", n_created, alive, n_freed, n_plays, n_locks, n_notes_fired,
            max_playing, (double)mixed_frames / OUT_RATE);
}
