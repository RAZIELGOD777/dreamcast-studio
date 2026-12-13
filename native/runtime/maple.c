/* Dreamcast Studio native runtime: the maple bus (controllers). MIT licence.
 *
 * The game writes a command list to RAM and starts a maple DMA (SB_MDSTAR, SB_MDEN, SB_MDST).
 * Each entry of the list:
 *   word 0  bit 31 last entry, bits 16-17 port, bits 8-10 pattern, bits 0-7 data length in words
 *   word 1  address of the receive buffer
 *   word 2  frame header: command (bits 0-7), recipient (8-15), sender (16-23), data words (24-31)
 *   data words
 * Each answer is written to its receive buffer as a frame (header + data); a port with nothing
 * plugged in answers 0xFFFFFFFF. When the list is done SB_MDST drops to 0 and the maple DMA end
 * interrupt (ISTNRM bit 12) is raised.
 *
 * Port A holds a standard controller. Its buttons come from maple_set_pad() (the SDL front end in
 * M2's next step) or from the M1_PRESS script, e.g. M1_PRESS="start@300:10,a@400,rt@500:120"
 * (rt/lt: the right/left trigger pressed fully)
 * (button @ frame : frames held).
 *
 * Port A's first expansion slot holds a VMU (Visual Memory): memory card, LCD and clock. Its 128 KB
 * live in vmu_a1.bin in the run directory (M1_VMU=<file> picks another, M1_VMU=off unplugs it). A
 * missing file becomes a blank formatted card; block writes go to the file straight away.
 * Card layout (the VMU file system): 256 blocks of 512 bytes; root block 255, FAT block 254
 * (one 16-bit entry per block: 0xFFFC free, 0xFFFA last of a chain), directory 253 down to 241,
 * blocks 0-199 for saves. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sh4rt.h"
#include "rt.h"
#include "m1.h"
#include "maple.h"

enum {
    CMD_DEVICE_INFO_REQ = 1, CMD_ALL_INFO_REQ = 2, CMD_RESET = 3, CMD_KILL = 4,
    RESP_DEVICE_INFO = 5, RESP_ALL_INFO = 6, RESP_OK = 7, RESP_DATA = 8,
    CMD_GET_CONDITION = 9, CMD_GET_MEMINFO = 10, CMD_BLOCK_READ = 11, CMD_BLOCK_WRITE = 12,
    CMD_SET_CONDITION = 14,
    RESP_NONE = 0xFF, RESP_BAD_FUNC = 0xFE, RESP_UNKNOWN_CMD = 0xFD, RESP_RESEND = 0xFC,
};
#define FUNC_CONTROLLER 0x01000000u
#define FUNC_STORAGE    0x02000000u
#define FUNC_LCD        0x04000000u
#define FUNC_CLOCK      0x08000000u
enum { CMD_GET_LAST_ERROR = 13 };

static Pad pads[4];
static int plugged[4] = {1, 0, 0, 0};
static unsigned long n_dma, n_frames[256], n_none;

void maple_set_pad(int port, const Pad *p) { if (port >= 0 && port < 4) pads[port] = *p; }

/* ---- scripted presses: "name@frame[:hold],..." ------------------------------------------------- */
typedef struct { uint32_t bit; uint64_t from, to; } Press;   /* bit 16: right trigger, 17: left trigger */
static Press script[64];
static int nscript;
static const struct { const char *name; uint32_t bit; } bnames[] = {
    {"c", 1u << 0}, {"b", 1u << 1}, {"a", 1u << 2}, {"start", 1u << 3}, {"up", 1u << 4}, {"down", 1u << 5},
    {"left", 1u << 6}, {"right", 1u << 7}, {"z", 1u << 8}, {"y", 1u << 9}, {"x", 1u << 10}, {"d", 1u << 11},
    {"rt", 1u << 16}, {"lt", 1u << 17},
};

void maple_init(void) {
    for (int p = 0; p < 4; p++) { pads[p].buttons = 0; pads[p].jx = pads[p].jy = 0x80; }
    const char *s = getenv("M1_PRESS");
    while (s && *s && nscript < 64) {
        char name[16]; unsigned long at = 0, hold = 6; int used = 0;
        if (sscanf(s, "%15[a-z]@%lu%n", name, &at, &used) < 2) break;
        s += used;
        if (*s == ':') { hold = strtoul(s + 1, (char **)&s, 10); }
        for (unsigned i = 0; i < sizeof bnames / sizeof bnames[0]; i++)
            if (!strcmp(bnames[i].name, name)) script[nscript++] = (Press){bnames[i].bit, at, at + hold};
        if (*s == ',') s++;
    }
}

/* the pad with the M1_PRESS presses of this frame applied (port A only) */
static Pad pad_now(int port) {
    Pad p = pads[port];
    if (port == 0) {
        uint64_t f = hw_vblanks();
        for (int i = 0; i < nscript; i++) {
            if (f < script[i].from || f >= script[i].to) continue;
            if (script[i].bit == 1u << 16) p.rt = 255;
            else if (script[i].bit == 1u << 17) p.lt = 255;
            else p.buttons |= (uint16_t)script[i].bit;
        }
    }
    return p;
}

void maple_get_pad(int port, Pad *out) {
    if (port < 0 || port > 3) port = 0;
    *out = pad_now(port);
}

/* ---- device info: 28 data words after the function code ------------------------------------- */
static void put_str(SH4 *c, uint32_t a, const char *s, int n) {
    int len = (int)strlen(s);
    for (int i = 0; i < n; i++) wr8(c, a + i, i < len ? (uint8_t)s[i] : ' ');
}

static uint32_t device_info(SH4 *c, uint32_t buf) {
    wr32(c, buf + 0, FUNC_CONTROLLER);       /* functions */
    wr32(c, buf + 4, 0xFE060F00u);           /* controller: buttons A B X Y Start, D-pad, triggers, stick */
    wr32(c, buf + 8, 0);
    wr32(c, buf + 12, 0);
    wr8(c, buf + 16, 0xFF);                  /* area: all regions */
    wr8(c, buf + 17, 0);                     /* connector direction */
    put_str(c, buf + 18, "Dreamcast Controller", 30);
    put_str(c, buf + 48, "Produced By or Under License From SEGA ENTERPRISES,LTD.", 60);
    wr16(c, buf + 108, 0x01AE);              /* standby power 43 mA */
    wr16(c, buf + 110, 0x01F4);              /* max power 50 mA */
    return 28;                               /* data words */
}

static void frame_out(SH4 *c, uint32_t buf, uint32_t cmd, uint32_t to, uint32_t from, uint32_t words) {
    wr32(c, buf, (cmd & 0xFF) | ((to & 0xFF) << 8) | ((from & 0xFF) << 16) | (words << 24));
}

/* ---- the VMU in port A, slot 1 ---------------------------------------------------------------- */
static uint8_t vmu[256 * 512];
static FILE *vmu_file;
static int vmu_state = -1;                    /* -1 not opened yet, 0 unplugged, 1 plugged */
static const char *vmu_path;
static unsigned long vmu_reads, vmu_writes;

static void vmu_format(void) {
    memset(vmu, 0, sizeof vmu);
    uint8_t *root = vmu + 255 * 512;
    memset(root, 0x55, 16);                   /* "formatted" */
    root[0x10] = 1;                           /* use a custom colour: */
    root[0x11] = 0xFF; root[0x12] = 0xFF; root[0x13] = 0xFF; root[0x14] = 0xFF;   /* white */
    static const uint8_t date[8] = {0x19, 0x99, 0x09, 0x09, 0x00, 0x00, 0x00, 0x04};  /* BCD 1999-09-09 */
    memcpy(root + 0x30, date, 8);
    /* total blocks - 1, partition, root, FAT, FAT blocks, directory, directory blocks, icon, user blocks */
    static const uint16_t info[12] = {255, 0, 255, 254, 1, 253, 13, 0, 200, 31, 0, 0};
    memcpy(root + 0x40, info, sizeof info);
    uint16_t fat[256];
    for (int b = 0; b < 256; b++) fat[b] = 0xFFFC;
    fat[255] = fat[254] = 0xFFFA;
    for (int b = 253; b > 241; b--) fat[b] = (uint16_t)(b - 1);
    fat[241] = 0xFFFA;
    memcpy(vmu + 254 * 512, fat, sizeof fat);
}

static int vmu_plugged(void) {
    if (vmu_state >= 0) return vmu_state;
    vmu_path = getenv("M1_VMU");
    if (!vmu_path || !*vmu_path) vmu_path = "vmu_a1.bin";
    if (!strcmp(vmu_path, "off")) return vmu_state = 0;
    vmu_file = fopen(vmu_path, "r+b");
    if (vmu_file && fread(vmu, 1, sizeof vmu, vmu_file) == sizeof vmu) return vmu_state = 1;
    if (vmu_file) fclose(vmu_file);
    vmu_format();
    vmu_file = fopen(vmu_path, "w+b");
    if (vmu_file) { fwrite(vmu, 1, sizeof vmu, vmu_file); fflush(vmu_file); }
    hle_note("VMU %s: new blank card%s", vmu_path, vmu_file ? "" : " (can't write the file: saves are lost)");
    return vmu_state = 1;
}

/* a location word on the bus: partition, phase, block (16 bits), stored big-endian */
static uint32_t bswap(uint32_t v) { return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24); }

static void vmu_transfer(SH4 *c, uint32_t recv, uint32_t cmd, uint32_t sender, uint32_t me, uint32_t data, uint32_t words) {
    uint32_t func = words ? rd32(c, data) : 0;
    switch (cmd) {
    case CMD_DEVICE_INFO_REQ:
    case CMD_ALL_INFO_REQ: {
        uint32_t b = recv + 4;
        wr32(c, b + 0, FUNC_STORAGE | FUNC_LCD | FUNC_CLOCK);
        wr32(c, b + 4, 0x403F7E7Eu);          /* clock */
        wr32(c, b + 8, 0x00100500u);          /* LCD: 48 x 32 */
        wr32(c, b + 12, 0x00410F00u);         /* storage: 512-byte blocks, 4 write phases, 1 read */
        wr8(c, b + 16, 0xFF);
        wr8(c, b + 17, 0);
        put_str(c, b + 18, "Visual Memory", 30);
        put_str(c, b + 48, "Produced By or Under License From SEGA ENTERPRISES,LTD.", 60);
        wr16(c, b + 108, 0x007C);
        wr16(c, b + 110, 0x0082);
        if (cmd == CMD_ALL_INFO_REQ) {
            put_str(c, b + 112, "Version 1.005,1999/04/15,315-6208-03,SEGA Visual Memory System BIOS", 80);
            frame_out(c, recv, RESP_ALL_INFO, sender, me, 48);
        } else frame_out(c, recv, RESP_DEVICE_INFO, sender, me, 28);
        return;
    }
    case CMD_RESET: case CMD_KILL: case CMD_SET_CONDITION:
        frame_out(c, recv, RESP_OK, sender, me, 0);
        return;
    case CMD_GET_MEMINFO:
        if (func == FUNC_STORAGE) {
            wr32(c, recv + 4, FUNC_STORAGE);
            for (int i = 0; i < 24; i++) wr8(c, recv + 8 + i, vmu[255 * 512 + 0x40 + i]);
            frame_out(c, recv, RESP_DATA, sender, me, 7);
        } else if (func == FUNC_LCD) {
            wr32(c, recv + 4, FUNC_LCD);
            wr8(c, recv + 8, 47); wr8(c, recv + 9, 31); wr8(c, recv + 10, 0x10); wr8(c, recv + 11, 2);
            frame_out(c, recv, RESP_DATA, sender, me, 2);
        } else frame_out(c, recv, RESP_BAD_FUNC, sender, me, 0);
        return;
    case CMD_GET_CONDITION:
        if (func == FUNC_CLOCK) {             /* a fixed date, so runs repeat: 1999-09-09 00:00:00 */
            wr32(c, recv + 4, FUNC_CLOCK);
            wr16(c, recv + 8, 1999); wr8(c, recv + 10, 9); wr8(c, recv + 11, 9);
            wr32(c, recv + 12, 0);
            frame_out(c, recv, RESP_DATA, sender, me, 3);
        } else frame_out(c, recv, RESP_BAD_FUNC, sender, me, 0);
        return;
    case CMD_BLOCK_READ:
        if (func == FUNC_STORAGE && words >= 2) {
            uint32_t loc = rd32(c, data + 4), block = bswap(loc) & 0xFFFF;
            if (block > 255) { frame_out(c, recv, RESP_RESEND, sender, me, 0); return; }
            wr32(c, recv + 4, FUNC_STORAGE);
            wr32(c, recv + 8, loc);
            for (int i = 0; i < 512; i++) wr8(c, recv + 12 + i, vmu[block * 512 + i]);
            vmu_reads++;
            frame_out(c, recv, RESP_DATA, sender, me, 2 + 128);
        } else frame_out(c, recv, RESP_BAD_FUNC, sender, me, 0);
        return;
    case CMD_BLOCK_WRITE:
        if (func == FUNC_STORAGE && words >= 2) {
            uint32_t loc = bswap(rd32(c, data + 4)), block = loc & 0xFFFF, phase = (loc >> 16) & 0xFF;
            uint32_t at = block * 512 + phase * 128, len = (words - 2) * 4;
            if (block > 255 || at + len > sizeof vmu) { frame_out(c, recv, RESP_RESEND, sender, me, 0); return; }
            for (uint32_t i = 0; i < len; i++) vmu[at + i] = rd8(c, data + 8 + i);
            if (vmu_file && (fseek(vmu_file, (long)at, SEEK_SET) || fwrite(vmu + at, 1, len, vmu_file) != len))
                hle_note("VMU %s: write failed", vmu_path);
            vmu_writes++;
        }
        frame_out(c, recv, RESP_OK, sender, me, 0);   /* LCD and clock writes: accepted, nothing shown yet */
        return;
    case CMD_GET_LAST_ERROR:                  /* ends a block write */
        if (vmu_file) fflush(vmu_file);
        frame_out(c, recv, RESP_OK, sender, me, 0);
        return;
    default:
        hle_note("VMU command %u not handled", cmd);
        frame_out(c, recv, RESP_UNKNOWN_CMD, sender, me, 0);
        return;
    }
}

static void transfer(SH4 *c, uint32_t port, uint32_t recv, uint32_t hdr, uint32_t data) {
    uint32_t cmd = hdr & 0xFF, recipient = (hdr >> 8) & 0xFF, sender = (hdr >> 16) & 0xFF;
    n_frames[cmd]++;
    int sub = recipient & 0x1F;              /* 0 = the main device, bits 0-4 = expansion slots */
    int has_vmu = port == 0 && plugged[0] && vmu_plugged();
    if (sub == 1 && has_vmu) {
        vmu_transfer(c, recv, cmd, sender, (port << 6) | 1, data, hdr >> 24);
        return;
    }
    if (!plugged[port] || sub) { wr32(c, recv, 0xFFFFFFFFu); n_none++; return; }
    uint32_t me = (port << 6) | 0x20 | (uint32_t)has_vmu;   /* main device; bit 0: slot 1 is filled */
    switch (cmd) {
    case CMD_DEVICE_INFO_REQ:
    case CMD_ALL_INFO_REQ: {
        uint32_t n = device_info(c, recv + 4);
        frame_out(c, recv, cmd == CMD_DEVICE_INFO_REQ ? RESP_DEVICE_INFO : RESP_ALL_INFO, sender, me, n);
        break;
    }
    case CMD_RESET: case CMD_KILL:
        frame_out(c, recv, RESP_OK, sender, me, 0);
        break;
    case CMD_GET_CONDITION: {
        uint32_t func = rd32(c, data);
        if (func != FUNC_CONTROLLER) { frame_out(c, recv, RESP_BAD_FUNC, sender, me, 0); break; }
        Pad now = pad_now((int)port), *p = &now;
        uint16_t pressed = p->buttons;
        wr32(c, recv + 4, FUNC_CONTROLLER);
        wr16(c, recv + 8, (uint16_t)~pressed);  /* active low */
        wr8(c, recv + 10, p->rt);
        wr8(c, recv + 11, p->lt);
        wr8(c, recv + 12, p->jx);
        wr8(c, recv + 13, p->jy);
        wr8(c, recv + 14, 0x80);
        wr8(c, recv + 15, 0x80);
        frame_out(c, recv, RESP_DATA, sender, me, 3);
        break;
    }
    case CMD_SET_CONDITION:                    /* vibration etc.: accepted */
        frame_out(c, recv, RESP_OK, sender, me, 0);
        break;
    default:
        hle_note("maple command %u to port %u not handled", cmd, port);
        frame_out(c, recv, RESP_UNKNOWN_CMD, sender, me, 0);
        break;
    }
}

static void maple_done(void) { hw_set(0x005F6C18, 0); }   /* SB_MDST drops when the list is done */

/* run the command list at SB_MDSTAR; called when the game writes 1 to SB_MDST */
void maple_dma(SH4 *c) {
    uint32_t a = hw_get(0x005F6C04) & 0x1FFFFFE0u;
    n_dma++;
    for (int guard = 0; guard < 64; guard++) {
        uint32_t w0 = rd32(c, a), recv = rd32(c, a + 4);
        uint32_t len = w0 & 0xFF, port = (w0 >> 16) & 3, pattern = (w0 >> 8) & 7;
        if (pattern == 0) {
            uint32_t hdr = rd32(c, a + 8);
            transfer(c, port, recv, hdr, a + 12);
            a += 12 + len * 4;
        } else {
            a += 4;                             /* light-gun / NOP patterns: one word, no answer */
        }
        if (w0 & 0x80000000u) break;
    }
    hw_later(c, 0x005F6900, 1u << 12, 100000, maple_done);   /* about 0.5 ms on the bus */
}

void maple_report(FILE *out) {
    fprintf(out, "maple: %lu DMA lists; frames by command:", n_dma);
    for (int k = 0; k < 256; k++) if (n_frames[k]) fprintf(out, " %d x%lu", k, n_frames[k]);
    fprintf(out, "; answered 'no device' %lu times\n", n_none);
    if (vmu_state == 1) fprintf(out, "VMU (port A slot 1, %s): %lu block reads, %lu block writes\n", vmu_path, vmu_reads, vmu_writes);
}
