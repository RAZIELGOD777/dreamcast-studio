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
        if (getenv("M1_GDLOG")) hle_note("GD read FAD %u (LBA %u) x%u -> %08X", fad, fad - 150, n, dst);
        break;
    }
    case 18: toc(c, 0, rd32(c, par + 4)); break;           /* GETTOC */
    case 19: toc(c, rd32(c, par), rd32(c, par + 4)); break; /* GETTOC2 (area, buffer) */
    case 24: case 22: case 23: case 27: case 29: case 33: break; /* INIT, PAUSE, RELEASE, SEEK, NOP, STOP */
    case 20: case 21: hle_note("CD audio play requested (not in M1)"); break;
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
        hle_note("GD command %u (params at %08X) not handled", cmd, par);
        break;
    }
    last_req = req_id++;
    req_done = 1;
    return last_req;
}

static void gdrom(SH4 *c) {
    uint32_t fn = R(7);
    if (fn < 32) n_sys[3][fn]++;
    switch (fn) {
    case 0: R(0) = gd_cmd(c, R(4), R(5)); break;            /* REQ_CMD */
    case 1: {                                                 /* GET_CMD_STAT */
        uint32_t st = R(5);
        wr32(c, st, 0); wr32(c, st + 4, 0); wr32(c, st + 8, last_bytes); wr32(c, st + 12, 0);
        if (R(4) == last_req && req_done) { R(0) = 2; req_done = 0; }   /* completed */
        else R(0) = 0;                                                 /* no active request */
        break;
    }
    case 2: R(0) = 0; break;                                  /* EXEC_SERVER */
    case 3: R(0) = 0; break;                                  /* INIT_SYSTEM */
    case 4: wr32(c, R(4), 1); wr32(c, R(4) + 4, 0x80); R(0) = 0; break; /* GET_DRV_STAT: paused, GD-ROM */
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
        static const uint32_t part[5][2] = {{0x1A000, 0x2000}, {0x18000, 0x2000}, {0x1C000, 0x4000},
                                            {0x10000, 0x8000}, {0x00000, 0x10000}};
        if (R(7) == 0) {                                      /* INFO(partition, out[2]) */
            if (R(4) < 5) { wr32(c, R(5), part[R(4)][0]); wr32(c, R(5) + 4, part[R(4)][1]); R(0) = 0; }
            else R(0) = 0xFFFFFFFFu;
        } else if (R(7) == 1) {                               /* READ(offset, dst, size) */
            uint8_t *fl = hw_flash();
            for (uint32_t i = 0; i < R(6); i++) wr8(c, R(5) + i, fl[(R(4) + i) & 0x1FFFF]);
            R(0) = 0;
        } else { R(0) = 0; hle_note("FLASHROM r7=%u (write/delete) ignored", R(7)); }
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
    fprintf(out, "GD-ROM commands:");
    for (int k = 0; k < 48; k++) if (n_cmd[k]) fprintf(out, " %d x%lu", k, n_cmd[k]);
    fprintf(out, "   sectors read: %lu\n", sectors_read);
    fprintf(out, "\nnotes (%u):\n", nnotes_total);
    for (unsigned i = 0; i < nnotes; i++) fprintf(out, "  %s\n", notes[i]);
}
