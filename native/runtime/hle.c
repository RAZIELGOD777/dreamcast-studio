/* Dreamcast Studio native runtime: the BIOS calls, done in C. MIT licence.
 *
 * Games reach the BIOS through vectors in low RAM (8C0000B0..8C0000E0). The loader points each
 * vector at a stub address the dispatcher recognises; the call lands here with the SH-4
 * registers as arguments. GD-ROM commands are served at once from disc.img, a flat copy of the
 * high-density area (2048-byte sectors from LBA 45000) written by build_native.py. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "sh4rt.h"
#include "rt.h"
#include "m1.h"

#define HD_LBA 45000u

static FILE *disc;
typedef struct { int num; uint32_t lba, sectors; int data; } Track;
static Track tracks[100];
static int ntracks;
static char g_disc_dir[1100];
static void cd_debug_play(void);
static void flash_load(void);         /* where disc.img and the audio tracks are */

/* ---- notes for the report ---------------------------------------------------------------------- */
#define NOTES 400
static char *notes[NOTES];
static unsigned nnotes, nnotes_total;

void hle_note(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    nnotes_total++;
    if (nnotes < NOTES) notes[nnotes++] = strdup(buf);
}

/* syscall counters */
static unsigned long n_sys[8][32];
static const char *vec_name[8] = {"SYSINFO (8C0000B0)", "FONTROM (8C0000B4)", "FLASHROM (8C0000B8)",
                                  "GDROM (8C0000BC)", "8C0000C0", "8C0000C4..DC", "8C0000E0 (system)", "other"};

void hle_init(const char *dir) {
    char p[1200];
    snprintf(g_disc_dir, sizeof g_disc_dir, "%s", dir);
    snprintf(p, sizeof p, "%s/disc.img", dir);
    disc = fopen(p, "rb");
    if (!disc) fprintf(stderr, "M1: no disc.img: GD-ROM reads will fail\n");
    snprintf(p, sizeof p, "%s/toc.txt", dir);
    FILE *f = fopen(p, "r");
    if (f) {
        Track t;
        char kind[16];
        while (ntracks < 100 && fscanf(f, "%d %u %u %15s", &t.num, &t.lba, &t.sectors, kind) == 4) {
            t.data = strcmp(kind, "data") == 0;
            tracks[ntracks++] = t;
        }
        fclose(f);
    }
    flash_load();
}

static void cd_play(uint32_t start, uint32_t end, uint32_t repeat);
/* M1_CDPLAY=<track>: play that audio track from the start, for ever (checking the CD audio path);
 * it starts at the game's first GD-ROM command that is not INIT, since INIT stops CD audio */
static void cd_debug_play(void) {
    const char *e = getenv("M1_CDPLAY");
    if (!e) return;
    for (int k = 0; k < ntracks; k++)
        if (tracks[k].num == atoi(e) && !tracks[k].data)
            cd_play(tracks[k].lba + 150, tracks[k].lba + tracks[k].sectors + 150, 15);
}

/* the flash's settings and saves, kept between runs in flash.bin */
static void flash_save(void) {
    char p[1200];
    snprintf(p, sizeof p, "%s/flash.bin", g_disc_dir);
    FILE *f = fopen(p, "wb");
    if (f) { fwrite(hw_flash(), 1, 128 << 10, f); fclose(f); }
}

static void flash_load(void) {
    char p[1200];
    snprintf(p, sizeof p, "%s/flash.bin", g_disc_dir);
    FILE *f = fopen(p, "rb");
    if (f) { if (fread(hw_flash(), 1, 128 << 10, f) != 128 << 10) hle_note("flash.bin is short"); fclose(f); }
}

/* A console that was set up once has, in its flash: the factory region record (partition 0) and, in the
 * user partition (2), a header and the system settings block the BIOS writes at first boot (language,
 * stereo/mono, auto-start, date). Games read them through the FLASHROM calls; some search for the
 * settings block until they find it. Blank partitions get these, the region taken from the disc. */
static unsigned flash_crc(const uint8_t *b) {          /* CRC-16/CCITT over a block's first 62 bytes */
    unsigned n = 0xFFFF;
    for (int i = 0; i < 62; i++) {
        n ^= (unsigned)b[i] << 8;
        for (int k = 0; k < 8; k++) n = (n & 0x8000) ? ((n << 1) ^ 0x1021) : (n << 1);
    }
    return ~n & 0xFFFF;
}

static int flash_blank(uint32_t off, uint32_t len) {
    const uint8_t *fl = hw_flash();
    for (uint32_t i = 0; i < len; i++) if (fl[off + i] != 0xFF) return 0;
    return 1;
}

static void flash_defaults(SH4 *c) {
    static int done;
    if (done) return;
    done = 1;
    uint8_t *fl = hw_flash();
    /* the disc's areas (IP.BIN at 8C008000, offset 0x30: "JUE"): the first one the game allows */
    char area[9] = {0};
    for (int i = 0; i < 8; i++) area[i] = (char)rd8(c, 0x8C008030u + i);
    char region = strchr(area, 'U') ? '1' : strchr(area, 'E') ? '2' : strchr(area, 'J') ? '0' : '1';
    char tv = region == '2' ? '1' : '0';                   /* PAL for Europe, NTSC otherwise */
    int changed = 0;
    if (flash_blank(0x1A000, 0x2000)) {
        char rec[17];
        snprintf(rec, sizeof rec, "00%c1%cDreamcast  ", region, tv);
        memcpy(fl + 0x1A000, rec, 16);
        memcpy(fl + 0x1A0A0, rec, 16);                     /* the BIOS keeps a second copy */
        changed = 1;
        hle_note("flash: factory record for region %c (disc areas \"%.8s\")", region, area);
    }
    uint8_t *p = fl + 0x1C000;
    if (flash_blank(0x1C000, 0x4000)) {
        memcpy(p, "KATANA_FLASH____", 16);                 /* block 0: the partition header */
        p[16] = 2; p[17] = 0;
        changed = 1;
    }
    /* the settings block (id 5), unless a valid one is there already (a game may have formatted the
     * partition itself, leaving it without one). Allocation bitmap, the partition's last block: one bit
     * per block after the header, from the top bit of its first byte, used in order, cleared = in use */
    uint8_t *bm = p + 0x4000 - 64;
    int used = 0, have = 0;
    while (used < 254 && !(bm[used / 8] & (0x80 >> (used % 8)))) used++;
    for (int k = 1; k <= used; k++) {
        const uint8_t *b = p + 64 * k;
        if (b[0] == 0x05 && b[1] == 0x00 && (unsigned)(b[62] | b[63] << 8) == flash_crc(b)) have = 1;
    }
    if (!have && memcmp(p, "KATANA_FLASH", 12) == 0 && p[16] == 2 && used < 253) {
        uint8_t *b = p + 64 * (used + 1);
        memset(b, 0xFF, 64);
        b[0] = 0x05; b[1] = 0x00;
        b[2] = b[3] = b[4] = b[5] = 0x00;                  /* date: the BIOS's start of time */
        b[6] = 0x00;
        b[7] = 1;                                          /* language: 0 JP, 1 EN, 2 DE, 3 FR, 4 ES, 5 IT */
        b[8] = 0;                                          /* stereo */
        b[9] = 0;                                          /* auto-start discs */
        unsigned crc = flash_crc(b);
        b[62] = crc & 0xFF; b[63] = crc >> 8;
        bm[used / 8] &= (uint8_t)~(0x80 >> (used % 8));
        changed = 1;
        hle_note("flash: system settings block added (English, stereo)");
    }
    if (changed) flash_save();
}

void hle_install_vectors(void) {
    for (uint32_t v = 0xB0; v <= 0xE0; v += 4) {
        uint32_t stub = HLE_BASE + (v - 0xB0) * 4;     /* 16 bytes apart */
        uint32_t w = stub;
        memcpy(g_ram + v, &w, 4);
        uint16_t code[2] = {0x000B, 0x0009};          /* rts; nop: also fine for the interpreter */
        memcpy(g_ram + RAM_OFF(stub), code, 4);
    }
}

/* ---- disc ------------------------------------------------------------------------------------- */
static unsigned long sectors_read;

static int read_sectors(SH4 *c, uint32_t fad, uint32_t count, uint32_t dst) {
    uint32_t lba = fad - 150;
    if (!disc || lba < HD_LBA) return -1;
    uint8_t buf[2048];
    for (uint32_t i = 0; i < count; i++) {
        if (fseeko(disc, (off_t)(lba + i - HD_LBA) * 2048, SEEK_SET) != 0 || fread(buf, 1, 2048, disc) != 2048)
            memset(buf, 0, sizeof buf);
        for (int k = 0; k < 2048; k += 4) {
            uint32_t w;
            memcpy(&w, buf + k, 4);
            wr32(c, dst + i * 2048 + k, w);
        }
    }
    sectors_read += count;
    return 0;
}

/* ---- CD audio --------------------------------------------------------------------------------------
 * PLAY (by tracks) and PLAY2 (by FAD) stream a range of an audio track (trackNN.raw, raw 2352-byte
 * sectors the build exported) into the AICA's CD inputs, 588 stereo samples a sector at 44.1 kHz,
 * repeating as asked (15: for ever). PAUSE, RELEASE (resume), STOP, SEEK and INIT stop or hold it. */
enum { CD_STOPPED, CD_PLAYING, CD_PAUSED, CD_DONE };
static int cd_state = CD_STOPPED, cd_track = -1, cd_repeat;
static uint32_t cd_fad, cd_start, cd_end;            /* current, first and one past the last sector (FAD) */
static int16_t cd_buf[588 * 2];
static int cd_at = 588;                              /* next sample in cd_buf; 588 = load a sector */
static FILE *cd_file;
static int cd_file_track = -1;
static unsigned long cd_plays, cd_sectors;

static Track *track_at(uint32_t lba) {
    for (int k = 0; k < ntracks; k++)
        if (lba >= tracks[k].lba && lba < tracks[k].lba + tracks[k].sectors) return &tracks[k];
    return NULL;
}

static int cd_load(void) {
    Track *t = track_at(cd_fad - 150);
    if (!t || t->data) return 0;
    if (cd_file_track != t->num) {
        if (cd_file) fclose(cd_file);
        char p[1200];
        snprintf(p, sizeof p, "%s/track%02d.raw", g_disc_dir, t->num);
        cd_file = fopen(p, "rb");
        cd_file_track = t->num;
        if (!cd_file) hle_note("CD audio: no %s (rebuild with the disc to export it)", p);
    }
    cd_track = t->num;
    memset(cd_buf, 0, sizeof cd_buf);
    if (cd_file && fseeko(cd_file, (off_t)(cd_fad - 150 - t->lba) * 2352, SEEK_SET) == 0)
        if (fread(cd_buf, 1, sizeof cd_buf, cd_file) != sizeof cd_buf) memset(cd_buf, 0, sizeof cd_buf);
    cd_sectors++;
    return 1;
}

/* one stereo sample of CD audio, at 44.1 kHz; silence unless playing */
void hle_cdda_sample(int16_t out[2]) {
    out[0] = out[1] = 0;
    if (cd_state != CD_PLAYING) return;
    if (cd_at >= 588) {
        if (cd_fad >= cd_end) {
            if (cd_repeat == 15 || cd_repeat-- > 0) cd_fad = cd_start;
            else { cd_state = CD_DONE; return; }
        }
        if (!cd_load()) { cd_state = CD_DONE; return; }
        cd_fad++;
        cd_at = 0;
    }
    out[0] = cd_buf[cd_at * 2]; out[1] = cd_buf[cd_at * 2 + 1];
    cd_at++;
}

static int tracks_data_at(uint32_t fad) { Track *t = track_at(fad - 150); return !t || t->data; }
static void cd_play(uint32_t start, uint32_t end, uint32_t repeat) {
    cd_start = cd_fad = start; cd_end = end > start ? end : start + 1;
    cd_repeat = (int)(repeat & 15); cd_at = 588;
    cd_state = CD_PLAYING; cd_plays++;
    Track *t = track_at(start - 150);
    cd_track = t ? t->num : -1;
    hle_note("CD audio: play FAD %u-%u (track %d), repeat %u", start, end, cd_track, repeat);
}

int hle_cd_track(int i, int *num, uint32_t *lba, uint32_t *sectors, int *data) {
    if (i < 0 || i >= ntracks) return 0;
    *num = tracks[i].num; *lba = tracks[i].lba; *sectors = tracks[i].sectors; *data = tracks[i].data;
    return 1;
}
void hle_cd_play_tracks(int first, int last, int repeat) {
    uint32_t start = 0, end = 0;
    for (int k = 0; k < ntracks; k++) {
        if (tracks[k].num == first) start = tracks[k].lba + 150;
        if (tracks[k].num == last) end = tracks[k].lba + tracks[k].sectors + 150;
    }
    if (!start || tracks_data_at(start)) { hle_note("CD audio: no audio track %d", first); return; }
    cd_play(start, end ? end : start + 1, repeat >= 15 ? 15u : (uint32_t)repeat);
}
void hle_cd_stop(void) { cd_state = CD_STOPPED; }
int hle_cd_playing(void) { return cd_state == CD_PLAYING; }

/* GETSCD: format 0 (all, 100 bytes) or 1 (Q channel, 14 bytes): audio status, then position */
static void get_scd(SH4 *c, uint32_t format, uint32_t buf) {
    static const uint8_t status[4] = {0x15, 0x11, 0x12, 0x13};   /* none, playing, paused, completed */
    uint32_t len = format == 0 ? 100 : 14;
    for (uint32_t i = 0; i < len; i++) wr8(c, buf + i, 0);
    wr8(c, buf + 1, status[cd_state]);
    wr8(c, buf + 2, (uint8_t)(len >> 8)); wr8(c, buf + 3, (uint8_t)len);
    if (format == 1 && cd_track > 0) {
        Track *t = track_at(cd_fad - 150);
        uint32_t rel = t ? cd_fad - 150 - t->lba : 0;
        wr8(c, buf + 4, 0x01);                                  /* control: audio, ADR 1 */
        wr8(c, buf + 5, (uint8_t)cd_track);
        wr8(c, buf + 6, 1);                                     /* index */
        wr8(c, buf + 7, (uint8_t)(rel >> 16)); wr8(c, buf + 8, (uint8_t)(rel >> 8)); wr8(c, buf + 9, (uint8_t)rel);
        wr8(c, buf + 11, (uint8_t)(cd_fad >> 16)); wr8(c, buf + 12, (uint8_t)(cd_fad >> 8)); wr8(c, buf + 13, (uint8_t)cd_fad);
    }
}

/* ---- GD-ROM ----------------------------------------------------------------------------------- */
static uint32_t req_id = 1, last_req, last_cmd, last_bytes;
static int req_done;
static unsigned long n_cmd[48];

static void toc(SH4 *c, uint32_t area, uint32_t buf) {
    for (int i = 0; i < 102; i++) wr32(c, buf + i * 4, 0xFFFFFFFFu);
    int first = 0, last = 0;
    uint32_t end = 0, ctrl_last = 0;
    for (int k = 0; k < ntracks; k++) {
        Track *t = &tracks[k];
        int hd = t->lba >= HD_LBA;
        if ((area == 1) != hd) continue;
        uint32_t ctrl = t->data ? 4 : 0;
        wr32(c, buf + (t->num - 1) * 4, (ctrl << 28) | (1u << 24) | (t->lba + 150));
        if (!first) first = t->num;
        last = t->num;
        end = t->lba + t->sectors + 150;
        ctrl_last = ctrl;
    }
    if (!first) return;
    uint32_t ctrl_first = 4;
    wr32(c, buf + 99 * 4, (ctrl_first << 28) | (1u << 24) | ((uint32_t)first << 16));
    wr32(c, buf + 100 * 4, (ctrl_last << 28) | (1u << 24) | ((uint32_t)last << 16));
    wr32(c, buf + 101 * 4, (ctrl_last << 28) | (1u << 24) | end);
}

static uint32_t gd_cmd(SH4 *c, uint32_t cmd, uint32_t par) {
    if (cmd < 48) n_cmd[cmd]++;
    last_cmd = cmd;
    last_bytes = 0;
    switch (cmd) {
    case 16: case 17: case 37: case 38: {                  /* PIOREAD, DMAREAD (and stream forms) */
        uint32_t fad = rd32(c, par), n = rd32(c, par + 4), dst = rd32(c, par + 8);
        if (read_sectors(c, fad, n, dst) == 0) last_bytes = n * 2048;
        else hle_note("GD read outside the high-density area: FAD %u, %u sectors", fad, n);
        if (getenv("M1_GDLOG")) {                      /* M1_GDLOG: every read, with its frame, to gdlog.txt */
            static FILE *gl;
            if (!gl) { char p[1200]; snprintf(p, sizeof p, "%s/gdlog.txt", g_disc_dir); gl = fopen(p, "w"); }
            if (gl) fprintf(gl, "frame %llu: cmd %u FAD %u (LBA %u) x%u -> %08X\n",
                            (unsigned long long)hw_vblanks(), cmd, fad, fad - 150, n, dst), fflush(gl);
        }
        break;
    }
    case 18: toc(c, 0, rd32(c, par + 4)); break;           /* GETTOC */
    case 19: toc(c, rd32(c, par), rd32(c, par + 4)); break; /* GETTOC2 (area, buffer) */
    case 20: {                                             /* PLAY: first track, last track, repeat */
        uint32_t a = rd32(c, par), b = rd32(c, par + 4), r = rd32(c, par + 8), s0 = 0, e0 = 0;
        for (int k = 0; k < ntracks; k++) {
            if (tracks[k].num == (int)a) s0 = tracks[k].lba + 150;
            if (tracks[k].num == (int)b) e0 = tracks[k].lba + tracks[k].sectors + 150;
        }
        if (s0 && e0) cd_play(s0, e0, r);
        else hle_note("CD audio: play tracks %u-%u: not on the disc", a, b);
        break;
    }
    case 21: cd_play(rd32(c, par), rd32(c, par + 4), rd32(c, par + 8)); break;   /* PLAY2: FADs, repeat */
    case 22: if (cd_state == CD_PLAYING) cd_state = CD_PAUSED; break;             /* PAUSE */
    case 23: if (cd_state == CD_PAUSED) cd_state = CD_PLAYING; break;             /* RELEASE */
    case 24: case 27: case 33: cd_state = CD_STOPPED; break;                     /* INIT, SEEK, STOP */
    case 29: break;                                                               /* NOP */
    case 34: get_scd(c, rd32(c, par), rd32(c, par + 8)); break;                  /* GETSCD */
    case 35: {                                             /* GETSES */
        uint32_t buf = rd32(c, par + 8);
        for (int i = 0; i < 6; i++) wr8(c, buf + i, 0);
        break;
    }
    case 40: {                                             /* GET_VERS */
        uint32_t buf = rd32(c, par);
        const char *v = "GDC Version 1.10 1999-03-31";
        for (int i = 0; v[i]; i++) wr8(c, buf + i, (uint8_t)v[i]);
        break;
    }
    default:
        hle_note("GD command %u (params at %08X: %08X %08X %08X %08X) not handled", cmd, par,
                 rd32(c, par), rd32(c, par + 4), rd32(c, par + 8), rd32(c, par + 12));
        break;
    }
    static int debug_started;
    if (!debug_started && cmd != 24) { debug_started = 1; cd_debug_play(); }
    last_req = req_id++;
    req_done = 1;
    return last_req;
}

/* M1_GDTRACE=<from>,<to>: every GD-ROM call in those frames, with arguments and results, to gdtrace.txt */
static FILE *gd_trace_file(void) {
    static int init; static FILE *f; static unsigned long long lo, hi;
    if (!init) {
        init = 1;
        const char *e = getenv("M1_GDTRACE");
        if (e && sscanf(e, "%llu,%llu", &lo, &hi) == 2) {
            char p[1200]; snprintf(p, sizeof p, "%s/gdtrace.txt", g_disc_dir); f = fopen(p, "w");
        }
    }
    unsigned long long fr = hw_vblanks();
    return f && fr >= lo && fr <= hi ? f : NULL;
}

static void gdrom_traced(SH4 *c);
static void gdrom(SH4 *c) {
    FILE *t = gd_trace_file();
    uint32_t fn = R(7), a4 = R(4), a5 = R(5);
    uint32_t p[3] = {0, 0, 0};
    if (t && fn == 0) for (int i = 0; i < 3; i++) p[i] = rd32(c, a5 + i * 4);
    gdrom_traced(c);
    if (!t) return;
    fprintf(t, "frame %llu pc %08X pr %08X: fn %u r4 %08X r5 %08X -> %08X", (unsigned long long)hw_vblanks(), c->pc,
            c->pr, fn, a4, a5, R(0));
    if (fn == 0) fprintf(t, "  (cmd %u params %08X %08X %08X)", a4, p[0], p[1], p[2]);
    if (fn == 1) fprintf(t, "  (status %08X %08X %08X %08X)", rd32(c, a5), rd32(c, a5 + 4), rd32(c, a5 + 8), rd32(c, a5 + 12));
    if (fn == 4) fprintf(t, "  (drive %08X %08X)", rd32(c, a4), rd32(c, a4 + 4));
    fprintf(t, "\n");
    fflush(t);
}
static void gdrom_traced(SH4 *c) {
    uint32_t fn = R(7);
    if (fn < 32) n_sys[3][fn]++;
    switch (fn) {
    case 0: R(0) = gd_cmd(c, R(4), R(5)); break;            /* REQ_CMD */
    case 1: {                                                 /* GET_CMD_STAT */
        uint32_t st = R(5);
        wr32(c, st, 0); wr32(c, st + 4, 0); wr32(c, st + 8, last_bytes); wr32(c, st + 12, 0);
        if (R(4) == last_req && req_done) { R(0) = 2; req_done = 0; }   /* completed */
        else {
            R(0) = 0;                                                  /* no active request */
            if (getenv("M1_GDLOG")) hle_note("GET_CMD_STAT %u -> 0 (last request %u, done %d) at frame %llu",
                                             R(4), last_req, req_done, (unsigned long long)hw_vblanks());
        }
        break;
    }
    case 2: R(0) = 0; break;                                  /* EXEC_SERVER */
    case 3: R(0) = 0; break;                                  /* INIT_SYSTEM */
    case 4:                                                   /* GET_DRV_STAT: paused or playing, GD-ROM */
        wr32(c, R(4), cd_state == CD_PLAYING ? 3 : 1); wr32(c, R(4) + 4, 0x80); R(0) = 0; break;
    case 5: R(0) = 0; break;                                  /* G1_DMA_END */
    case 6: case 7: case 14: case 15: R(0) = 0; break;        /* DMA/PIO transfer requests */
    case 8: case 9: case 12: R(0) = 0; break;                 /* ABORT_CMD, RESET, READ_ABORT */
    case 10: R(0) = 0; break;                                 /* CHANGE_DATA_TYPE */
    default:
        hle_note("GD-ROM syscall r7=%u not handled", fn);
        R(0) = 0;
        break;
    }
}

/* ---- the vectors ------------------------------------------------------------------------------ */
void hle_syscall(SH4 *c, uint32_t addr) {
    uint32_t vec = 0xB0 + (addr - HLE_BASE) / 4;
    switch (vec) {
    case 0xB0:                                                /* SYSINFO */
        n_sys[0][R(7) & 31]++;
        if (R(7) == 0) {                                      /* init: system id into 8C000068 */
            static const uint8_t id[8] = {0x13, 0x37, 0x00, 0xDC, 0x5D, 0x10, 0x00, 0x01};
            memcpy(g_ram + 0x68, id, 8);
            R(0) = 0;
        } else if (R(7) == 3) R(0) = 0x8C000068u;             /* pointer to the id */
        else { R(0) = 0; hle_note("SYSINFO r7=%u", R(7)); }
        break;
    case 0xB4:                                                /* FONTROM: r1 selects */
        n_sys[1][R(1) & 31]++;
        if (R(1) == 0) R(0) = 0xA0100020u;                    /* font address in the BIOS ROM */
        else R(0) = 0;                                        /* lock/unlock always succeed */
        break;
    case 0xB8: {                                              /* FLASHROM */
        n_sys[2][R(7) & 31]++;
        flash_defaults(c);
        {   /* M1_FLASHLOG=1: the first 200 calls, to stderr */
            static int on = -1, n;
            if (on < 0) on = getenv("M1_FLASHLOG") != NULL;
            if (on && n++ < 200)
                fprintf(stderr, "FLASHROM fn %u r4 %08X r5 %08X r6 %08X pr %08X\n", R(7), R(4), R(5), R(6), c->pr);
        }
        static const uint32_t part[5][2] = {{0x1A000, 0x2000}, {0x18000, 0x2000}, {0x1C000, 0x4000},
                                            {0x10000, 0x8000}, {0x00000, 0x10000}};
        if (R(7) == 0) {                                      /* INFO(partition, out[2]) */
            if (R(4) < 5) { wr32(c, R(5), part[R(4)][0]); wr32(c, R(5) + 4, part[R(4)][1]); R(0) = 0; }
            else R(0) = 0xFFFFFFFFu;
        } else if (R(7) == 1) {                               /* READ(offset, dst, size) */
            uint8_t *fl = hw_flash();
            for (uint32_t i = 0; i < R(6); i++) wr8(c, R(5) + i, fl[(R(4) + i) & 0x1FFFF]);
            R(0) = 0;
        } else if (R(7) == 2) {                               /* PROG(offset, src, size): bits only clear */
            uint8_t *fl = hw_flash();
            for (uint32_t i = 0; i < R(6); i++) fl[(R(4) + i) & 0x1FFFF] &= (uint8_t)rd8(c, R(5) + i);
            R(0) = R(6);                                      /* bytes written */
            flash_save();
        } else if (R(7) == 3) {                               /* DELETE(offset): the partition back to 0xFF */
            uint8_t *fl = hw_flash();
            R(0) = 0xFFFFFFFFu;
            for (int k = 0; k < 5; k++)
                if (R(4) == part[k][0]) { memset(fl + part[k][0], 0xFF, part[k][1]); R(0) = 0; break; }
            flash_save();
        } else { R(0) = 0xFFFFFFFFu; hle_note("FLASHROM r7=%u not handled", R(7)); }
        break;
    }
    case 0xBC:                                                /* GD-ROM (r6 = 0) and misc (r6 = -1) */
        if (R(6) == 0) gdrom(c);
        else { n_sys[3][31]++; hle_note("misc syscall r6=%u r7=%u", R(6), R(7)); R(0) = 0; }
        break;
    case 0xE0:                                                /* system: menu / reset */
        n_sys[6][R(4) & 31]++;
        hle_note("system syscall r4=%d (exit to BIOS menu?)", (int)R(4));
        m1_stop(c, "the game asked the BIOS to reset or return to the menu", c->pr);
    default:
        n_sys[vec == 0xC0 ? 4 : 5][0]++;
        hle_note("syscall vector %02X r4=%08X r7=%08X", vec, R(4), R(7));
        R(0) = 0;
        break;
    }
}

void hle_report(FILE *out) {
    fprintf(out, "BIOS calls:\n");
    for (int v = 0; v < 8; v++)
        for (int k = 0; k < 32; k++)
            if (n_sys[v][k]) fprintf(out, "  %-22s fn %2d: %lu\n", vec_name[v], k, n_sys[v][k]);
    fprintf(out, "CD audio: %lu plays, %lu sectors streamed, %s\n", cd_plays, cd_sectors,
            (const char *[]){"stopped", "playing", "paused", "finished"}[cd_state]);
    fprintf(out, "GD-ROM commands:");
    for (int k = 0; k < 48; k++) if (n_cmd[k]) fprintf(out, " %d x%lu", k, n_cmd[k]);
    fprintf(out, "   sectors read: %lu\n", sectors_read);
    fprintf(out, "\nnotes (%u):\n", nnotes_total);
    for (unsigned i = 0; i < nnotes; i++) fprintf(out, "  %s\n", notes[i]);
}
