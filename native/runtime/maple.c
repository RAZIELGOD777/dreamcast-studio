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
 * M2's next step) or from the M1_PRESS script, e.g. M1_PRESS="start@300:10,a@400"
 * (button @ frame : frames held). */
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

static Pad pads[4];
static int plugged[4] = {1, 0, 0, 0};
static unsigned long n_dma, n_frames[256], n_none;

void maple_set_pad(int port, const Pad *p) { if (port >= 0 && port < 4) pads[port] = *p; }

/* ---- scripted presses: "name@frame[:hold],..." ------------------------------------------------- */
typedef struct { uint16_t bit; uint64_t from, to; } Press;
static Press script[64];
static int nscript;
static const struct { const char *name; uint16_t bit; } bnames[] = {
    {"c", 1u << 0}, {"b", 1u << 1}, {"a", 1u << 2}, {"start", 1u << 3}, {"up", 1u << 4}, {"down", 1u << 5},
    {"left", 1u << 6}, {"right", 1u << 7}, {"z", 1u << 8}, {"y", 1u << 9}, {"x", 1u << 10}, {"d", 1u << 11},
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

static uint16_t pad_buttons(int port) {
    uint16_t b = pads[port].buttons;
    if (port == 0) {
        uint64_t f = hw_vblanks();
        for (int i = 0; i < nscript; i++) if (f >= script[i].from && f < script[i].to) b |= script[i].bit;
    }
    return b;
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

static void transfer(SH4 *c, uint32_t port, uint32_t recv, uint32_t hdr, uint32_t data) {
    uint32_t cmd = hdr & 0xFF, recipient = (hdr >> 8) & 0xFF, sender = (hdr >> 16) & 0xFF;
    n_frames[cmd]++;
    int sub = recipient & 0x1F;              /* 0 = the main device, bits 0-4 = expansion slots */
    if (!plugged[port] || sub) { wr32(c, recv, 0xFFFFFFFFu); n_none++; return; }
    uint32_t me = (port << 6) | 0x20;        /* main device, no expansion units */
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
        Pad *p = &pads[port];
        uint16_t pressed = pad_buttons((int)port);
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
}
