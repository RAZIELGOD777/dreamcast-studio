/* Dreamcast Studio native runtime: the video output. MIT licence.
 *
 * Every VBlank the picture is read from VRAM the way the PowerVR's video output does it: FB_R_CTRL
 * (enable, pixel depth, line doubling), FB_R_SOF1/FB_R_SOF2 (start of the two fields), FB_R_SIZE
 * (words per line, lines, modulus) and SPG_CONTROL's interlace bit. From there it goes to:
 *   - PNG screenshots: M1_SHOT=<frame>,<frame>,... and/or M1_SHOT_EVERY=<frames>, written to
 *     shots/frame_<n>.png in the run directory;
 *   - a window (M1_WINDOW=1, needs SDL2 at build time), paced to 60 frames a second, with the pad on
 *     the keyboard or a game controller. Keyboard: arrows = D-pad, Enter = Start, Z/X/A/S = A/B/X/Y,
 *     Q/W = left/right trigger, I/J/K/L = analogue stick; Tab held = run unpaced; F12 = screenshot. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "rt.h"
#include "m1.h"
#include "maple.h"
#include "render.h"
#include "display.h"
#include "aica.h"
#ifdef HAVE_SDL
#include <SDL2/SDL.h>
#endif

#define FB_R_CTRL   0x005F8044
#define FB_R_SOF1   0x005F8050
#define FB_R_SOF2   0x005F8054
#define FB_R_SIZE   0x005F805C
#define SPG_CONTROL 0x005F80D0
#define VO_CONTROL  0x005F80E8

static uint32_t *img;          /* RGB of the last picture, 0x00RRGGBB */
static int img_w, img_h, img_cap;
static unsigned long n_shots;

/* ---- read the picture ------------------------------------------------------------------------------ */
static void grab(void) {
    uint8_t *vram = hw_vram();
    uint32_t ctrl = hw_get(FB_R_CTRL), size = hw_get(FB_R_SIZE);
    uint32_t words = (size & 0x3FF) + 1, lines = ((size >> 10) & 0x3FF) + 1, modulus = (size >> 20) & 0x3FF;
    int depth = (int)((ctrl >> 2) & 3);
    static const int bpp_of[4] = {2, 2, 3, 4};
    int bpp = bpp_of[depth];
    int w = (int)(words * 4 / (uint32_t)bpp), interlace = (hw_get(SPG_CONTROL) >> 4) & 1;
    int fields = interlace ? 2 : 1, h = (int)lines * fields;
    int dbl_y = !interlace && h <= 288, dbl_x = w <= 400;
    int ow = w * (dbl_x ? 2 : 1), oh = h * (dbl_y ? 2 : 1);
    if (ow > 2048 || oh > 2048 || ow <= 0 || oh <= 0) { ow = 640; oh = 480; }
    if (ow * oh > img_cap) { img_cap = ow * oh; img = realloc(img, (size_t)img_cap * 4); }
    img_w = ow; img_h = oh;
    if (!(ctrl & 1)) { memset(img, 0, (size_t)ow * (size_t)oh * 4); return; }
    uint32_t stride = (words + modulus - 1) * 4;
    for (int y = 0; y < oh; y++) {
        int sy = dbl_y ? y / 2 : y;
        int field = interlace ? sy & 1 : 0, line = interlace ? sy / 2 : sy;
        uint32_t row = (field ? hw_get(FB_R_SOF2) : hw_get(FB_R_SOF1)) + (uint32_t)line * stride;
        for (int x = 0; x < ow; x++) {
            int sx = dbl_x ? x / 2 : x;
            uint32_t o = (row + (uint32_t)(sx * bpp)) & 0x7FFFFF, c;
            const uint8_t *p = vram + o;
            if (o + 4 > (8u << 20)) { img[y * ow + x] = 0; continue; }
            uint32_t v = p[0] | (uint32_t)p[1] << 8;
            switch (depth) {
            case 0: { uint32_t r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
                      c = (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2); break; }
            case 1: { uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
                      c = (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2); break; }
            case 2: c = (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; break;
            default: c = (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; break;
            }
            img[y * ow + x] = c;
        }
    }
}

/* ---- PNG, uncompressed (stored deflate blocks), so no zlib is needed -------------------------------- */
static uint32_t crc_table[256];
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) {
    if (!crc_table[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t k = i; for (int j = 0; j < 8; j++) k = k & 1 ? 0xEDB88320u ^ (k >> 1) : k >> 1; crc_table[i] = k; }
    c = ~c;
    while (n--) c = crc_table[(c ^ *p++) & 255] ^ (c >> 8);
    return ~c;
}
static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n) {
    uint8_t h[8]; be32(h, n); memcpy(h + 4, type, 4);
    fwrite(h, 1, 8, f);
    if (n) fwrite(data, 1, n, f);
    uint32_t c = crc(0, (const uint8_t *)type, 4);
    c = crc(c, data, n);
    uint8_t t[4]; be32(t, c); fwrite(t, 1, 4, f);
}

/* write ARGB pixels as a PNG; with alpha set, an RGBA one */
int write_png(const char *path, const uint32_t *px, int w, int h, int alpha) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    fwrite(sig, 1, 8, f);
    int ch = alpha ? 4 : 3;
    uint8_t ihdr[13]; be32(ihdr, (uint32_t)w); be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8; ihdr[9] = alpha ? 6 : 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    chunk(f, "IHDR", ihdr, 13);
    size_t raw_n = (size_t)h * ((size_t)w * (size_t)ch + 1);
    uint8_t *raw = malloc(raw_n), *q = raw;
    for (int y = 0; y < h; y++) {
        *q++ = 0;
        for (int x = 0; x < w; x++) {
            uint32_t c = px[y * w + x];
            *q++ = (uint8_t)(c >> 16); *q++ = (uint8_t)(c >> 8); *q++ = (uint8_t)c;
            if (alpha) *q++ = (uint8_t)(c >> 24);
        }
    }
    size_t nblocks = (raw_n + 65534) / 65535, z_n = 2 + raw_n + nblocks * 5 + 4;
    uint8_t *z = malloc(z_n), *o = z;
    *o++ = 0x78; *o++ = 0x01;
    uint32_t s1 = 1, s2 = 0;
    for (size_t i = 0; i < raw_n; i++) { s1 = (s1 + raw[i]) % 65521; s2 = (s2 + s1) % 65521; }
    for (size_t at = 0; at < raw_n; at += 65535) {
        size_t n = raw_n - at < 65535 ? raw_n - at : 65535;
        *o++ = at + n >= raw_n ? 1 : 0;
        *o++ = (uint8_t)n; *o++ = (uint8_t)(n >> 8); *o++ = (uint8_t)~n; *o++ = (uint8_t)(~n >> 8);
        memcpy(o, raw + at, n); o += n;
    }
    be32(o, s2 << 16 | s1); o += 4;
    chunk(f, "IDAT", z, (uint32_t)(o - z));
    chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(raw); free(z);
    return 1;
}

int display_png(const char *path) {
    int ok = write_png(path, img, img_w, img_h, 0);
    if (ok) n_shots++;
    return ok;
}

static void shot(uint64_t frame) {
    char path[1300];
    snprintf(path, sizeof path, "%s/shots", g_dir);
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/shots/frame_%06llu.png", g_dir, (unsigned long long)frame);
    display_png(path);
}

/* ---- the window -------------------------------------------------------------------------------- */
#ifdef HAVE_SDL
static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex;
static int tex_w, tex_h;
static SDL_GameController *pad;
static uint64_t t_next;
static SDL_AudioDeviceID audio;
static unsigned long audio_dropped, audio_underruns;

/* sound: the AICA mixes 44.1 kHz stereo; each frame's worth goes to SDL's queue, kept near 100 ms */
static void audio_open(void) {
    if (getenv("M1_MUTE")) return;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) { fprintf(stderr, "SDL audio: %s\n", SDL_GetError()); return; }
    SDL_AudioSpec want = {0}, have;
    want.freq = 44100; want.format = AUDIO_S16SYS; want.channels = 2; want.samples = 1024;
    audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!audio) { fprintf(stderr, "SDL audio: %s\n", SDL_GetError()); return; }
    aica_audio_enable(1);
    SDL_PauseAudioDevice(audio, 0);
}

static void audio_push(int fast) {
    static int16_t buf[8192 * 2];
    int n;
    while ((n = aica_audio_take(buf, 8192)) > 0) {
        uint32_t queued = SDL_GetQueuedAudioSize(audio);
        if (queued < 1024 * 4) {                  /* ran dry (or about to): prime with silence to ride out a slow frame */
            static const int16_t quiet[2048 * 2];
            if (!queued) audio_underruns++;
            SDL_QueueAudio(audio, quiet, sizeof quiet);
        }
        if (fast || queued > 44100 * 4 / 4) { audio_dropped += (unsigned long)n; continue; }   /* over 250 ms */
        SDL_QueueAudio(audio, buf, (uint32_t)n * 4);
    }
}

static void window_open(void) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return; }
    win = SDL_CreateWindow("Dreamcast Studio", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 960, 720,
                           SDL_WINDOW_RESIZABLE);
    ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);
    SDL_RenderSetLogicalSize(ren, 640, 480);
    for (int i = 0; i < SDL_NumJoysticks(); i++) if (SDL_IsGameController(i)) { pad = SDL_GameControllerOpen(i); break; }
    audio_open();
}

static void window_input(SH4 *c) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) m1_stop(c, "the window was closed", c->pc);
        if (e.type == SDL_CONTROLLERDEVICEADDED && !pad) pad = SDL_GameControllerOpen(e.cdevice.which);
        if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_F12) shot(hw_vblanks());
    }
    const uint8_t *k = SDL_GetKeyboardState(NULL);
    Pad p = {0, 0, 0, 0x80, 0x80};
    #define B(bit) (uint16_t)(1u << (bit))
    if (k[SDL_SCANCODE_UP]) p.buttons |= B(4);
    if (k[SDL_SCANCODE_DOWN]) p.buttons |= B(5);
    if (k[SDL_SCANCODE_LEFT]) p.buttons |= B(6);
    if (k[SDL_SCANCODE_RIGHT]) p.buttons |= B(7);
    if (k[SDL_SCANCODE_RETURN]) p.buttons |= B(3);
    if (k[SDL_SCANCODE_Z]) p.buttons |= B(2);
    if (k[SDL_SCANCODE_X]) p.buttons |= B(1);
    if (k[SDL_SCANCODE_A]) p.buttons |= B(10);
    if (k[SDL_SCANCODE_S]) p.buttons |= B(9);
    if (k[SDL_SCANCODE_Q]) p.lt = 255;
    if (k[SDL_SCANCODE_W]) p.rt = 255;
    if (k[SDL_SCANCODE_J]) p.jx = 0;
    if (k[SDL_SCANCODE_L]) p.jx = 255;
    if (k[SDL_SCANCODE_I]) p.jy = 0;
    if (k[SDL_SCANCODE_K]) p.jy = 255;
    if (pad) {
        static const struct { SDL_GameControllerButton b; int bit; } map[] = {
            {SDL_CONTROLLER_BUTTON_A, 2}, {SDL_CONTROLLER_BUTTON_B, 1}, {SDL_CONTROLLER_BUTTON_X, 10},
            {SDL_CONTROLLER_BUTTON_Y, 9}, {SDL_CONTROLLER_BUTTON_START, 3}, {SDL_CONTROLLER_BUTTON_DPAD_UP, 4},
            {SDL_CONTROLLER_BUTTON_DPAD_DOWN, 5}, {SDL_CONTROLLER_BUTTON_DPAD_LEFT, 6}, {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 7}};
        for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++)
            if (SDL_GameControllerGetButton(pad, map[i].b)) p.buttons |= B(map[i].bit);
        int lx = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX), ly = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
        int lt = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT), rt = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        if (lx < -4000 || lx > 4000) p.jx = (uint8_t)((lx + 32768) >> 8);
        if (ly < -4000 || ly > 4000) p.jy = (uint8_t)((ly + 32768) >> 8);
        if (lt > p.lt * 128) p.lt = (uint8_t)(lt >> 7);
        if (rt > p.rt * 128) p.rt = (uint8_t)(rt >> 7);
    }
    #undef B
    maple_set_pad(0, &p);
}

static void window_present(void) {
    if (!tex || tex_w != img_w || tex_h != img_h) {
        if (tex) SDL_DestroyTexture(tex);
        tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, img_w, img_h);
        tex_w = img_w; tex_h = img_h;
    }
    SDL_UpdateTexture(tex, NULL, img, img_w * 4);
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, tex, NULL, NULL);
    SDL_RenderPresent(ren);
    /* pace to 60 Hz unless Tab is held */
    const uint8_t *k = SDL_GetKeyboardState(NULL);
    uint64_t f = SDL_GetPerformanceFrequency(), now = SDL_GetPerformanceCounter();
    if (audio) {
        /* with sound on, the sound card is the clock: wait while more than about 60 ms is queued */
        audio_push(k[SDL_SCANCODE_TAB]);
        if (!k[SDL_SCANCODE_TAB]) {
            uint64_t give_up = now + f / 10;
            while (SDL_GetQueuedAudioSize(audio) > 44100 * 4 * 60 / 1000 && SDL_GetPerformanceCounter() < give_up) SDL_Delay(1);
        }
        return;
    }
    if (!t_next || k[SDL_SCANCODE_TAB]) t_next = now;
    t_next += f / 60;
    if (now < t_next) SDL_Delay((uint32_t)((t_next - now) * 1000 / f));
    else if (now > t_next + f / 4) t_next = now;
}
#endif

/* ---- each VBlank ----------------------------------------------------------------------------------- */
static int inited, want_window;
static uint64_t shot_every;
static uint64_t shot_at[64];
static int nshot_at;

void display_vblank(SH4 *c) {
    (void)c;
    if (!inited) {
        inited = 1;
        const char *s = getenv("M1_SHOT");
        while (s && *s && nshot_at < 64) { char *e; shot_at[nshot_at++] = strtoull(s, &e, 10); s = *e ? e + 1 : e; }
        if (getenv("M1_SHOT_EVERY")) shot_every = strtoull(getenv("M1_SHOT_EVERY"), NULL, 10);
        want_window = getenv("M1_WINDOW") && *getenv("M1_WINDOW") != '0';
#ifdef HAVE_SDL
        if (want_window) window_open();
#else
        if (want_window) fprintf(stderr, "M1_WINDOW: this build has no SDL2\n");
#endif
    }
    uint64_t f = hw_vblanks();
    int need_shot = shot_every && f % shot_every == 0;
    for (int i = 0; i < nshot_at; i++) if (shot_at[i] == f) need_shot = 1;
#ifdef HAVE_SDL
    if (win) { grab(); window_present(); window_input(c); if (need_shot) shot(f); return; }
#endif
    if (need_shot) { grab(); shot(f); }
}

void display_report(FILE *out) {
    fprintf(out, "display: %lu screenshots", n_shots);
#ifdef HAVE_SDL
    fprintf(out, ", window %s", win ? "open" : "not used");
    if (audio) fprintf(out, ", audio on (%lu frames dropped, %lu underruns)", audio_dropped, audio_underruns);
#endif
    fprintf(out, "; FB_R_CTRL %08X FB_R_SOF1 %06X FB_R_SIZE %08X, FB_W_SOF1 %06X\n", hw_get(FB_R_CTRL), hw_get(FB_R_SOF1),
            hw_get(FB_R_SIZE), hw_get(0x005F8060));
}
