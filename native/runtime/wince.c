/* Dreamcast Studio native runtime: Windows CE games. MIT licence.
 *
 * A Windows CE Dreamcast disc boots Microsoft's kernel, which runs the game as a Windows CE program
 * (a PE .EXE). The runtime does not run that kernel. It does what the kernel's loader would do and
 * then stands in for the system:
 *   - the program's memory (its "slot", addresses 0x00000000-0x01FFFFFF) is a host buffer, g_vm;
 *   - the build translated the .EXE at its own base address and wrote exe.bin (the loaded image),
 *     wince.txt (base, entry, stack) and imports.txt (the import slots with DLL, ordinal and name);
 *   - each import slot is filled with an address in THUNK_BASE.. that the code never has, so calling
 *     an import lands in sh4_call, which hands it to wince_api(): the function written here for it.
 *
 * Calling convention (Microsoft SH-4): arguments in r4-r7, then on the stack after a 16-byte home
 * area (argument n >= 4 at @(4n, r15) on entry); results in r0 (r0:r1 for 64 bits); float arguments
 * in fr4.., doubles in dr4, dr6; float results in fr0, double results in dr0.
 *
 * Unknown functions are logged (wince_report, in m1_report.txt) and return 0: the list of what the
 * game called and which of those are missing is the to-do list for this layer. */
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "sh4rt.h"
#include "rt.h"
#include "m1.h"
#include "wince.h"
#include "aica.h"

uint8_t *g_vm;
int g_wince;
extern SH4 g_cpu;

#define HEAP_LO   0x00400000u
#define HEAP_HI   0x01C00000u
#define STACK_TOP 0x01FFFF00u
#define THUNK_MAX 8192

static uint32_t exe_base, exe_entry, exe_size;
static char exe_name[128];

/* ---- guest memory helpers -------------------------------------------------------------------- */
static uint8_t *P(uint32_t a) {
    if (a < VM_SIZE) return g_vm + a;
    if (IS_RAM(a)) return g_ram + RAM_OFF(a);
    return NULL;
}
#define ARG(n) ((n) < 4 ? c->r[4 + (n)] : rd32(c, c->r[15] + 4u * (n)))
static double DARG(SH4 *c, int k) {        /* k-th double argument: dr4, dr6, dr8, dr10 */
    uint64_t v = ((uint64_t)c->fr[4 + 2 * k] << 32) | c->fr[5 + 2 * k];
    double d; memcpy(&d, &v, 8); return d;
}
static void DRET(SH4 *c, double d) {
    uint64_t v; memcpy(&v, &d, 8);
    c->fr[0] = (uint32_t)(v >> 32); c->fr[1] = (uint32_t)v;
}
static float FARG(SH4 *c, int k) { float f; memcpy(&f, &c->fr[4 + k], 4); return f; }
static void FRET(SH4 *c, float f) { memcpy(&c->fr[0], &f, 4); }

static size_t gstrlen(uint32_t a) { size_t n = 0; while (rd8(&g_cpu, a + n)) n++; return n; }
/* a guest narrow string, copied (bounded) */
static void gstr(uint32_t a, char *out, size_t max) {
    size_t i = 0;
    if (a) for (; i + 1 < max; i++) { char ch = (char)rd8(&g_cpu, a + i); if (!ch) break; out[i] = ch; }
    out[i] = 0;
}
/* a guest wide string as UTF-8 (Latin-1 range is enough for paths and names) */
static void gwstr(uint32_t a, char *out, size_t max) {
    size_t o = 0;
    if (a) for (uint32_t i = 0; o + 3 < max; i += 2) {
        uint32_t ch = rd16(&g_cpu, a + i);
        if (!ch) break;
        if (ch < 0x80) out[o++] = (char)ch;
        else if (ch < 0x800) { out[o++] = (char)(0xC0 | ch >> 6); out[o++] = (char)(0x80 | (ch & 63)); }
        else { out[o++] = (char)(0xE0 | ch >> 12); out[o++] = (char)(0x80 | ((ch >> 6) & 63)); out[o++] = (char)(0x80 | (ch & 63)); }
    }
    out[o] = 0;
}
static void put_wstr(uint32_t a, const char *s, size_t max_chars) {
    size_t i = 0;
    for (; s[i] && i + 1 < max_chars; i++) wr16(&g_cpu, a + 2 * i, (uint8_t)s[i]);
    wr16(&g_cpu, a + 2 * i, 0);
}

/* ---- heap: first fit over free ranges kept on the host side ------------------------------------ */
#define NRANGE 65536
static struct Range { uint32_t a, n; } freer[NRANGE];
static int nfree;
static struct Blk { uint32_t a, n; } used[NRANGE];
static int nused;
static uint32_t heap_peak, heap_now;

static void heap_init(uint32_t lo, uint32_t hi) { freer[0].a = lo; freer[0].n = hi - lo; nfree = 1; }
static int used_find(uint32_t a) {
    int lo = 0, hi = nused - 1;
    while (lo <= hi) { int m = (lo + hi) / 2; if (used[m].a == a) return m; if (used[m].a < a) lo = m + 1; else hi = m - 1; }
    return -1;
}
static uint32_t gmalloc(uint32_t n) {
    if (!n) n = 1;
    n = (n + 15) & ~15u;
    for (int i = 0; i < nfree; i++) {
        if (freer[i].n < n) continue;
        uint32_t a = freer[i].a;
        freer[i].a += n; freer[i].n -= n;
        if (!freer[i].n) { memmove(&freer[i], &freer[i + 1], (size_t)(nfree - i - 1) * sizeof *freer); nfree--; }
        if (nused >= NRANGE) return 0;
        int k = nused;
        while (k > 0 && used[k - 1].a > a) { used[k] = used[k - 1]; k--; }
        used[k].a = a; used[k].n = n; nused++;
        heap_now += n; if (heap_now > heap_peak) heap_peak = heap_now;
        return a;
    }
    hle_note("Windows CE heap full: %u bytes asked, %u in use", n, heap_now);
    return 0;
}
static uint32_t gsize(uint32_t a) { int k = used_find(a); return k < 0 ? 0 : used[k].n; }
static int gfree(uint32_t a) {
    int k = used_find(a);
    if (k < 0) return 0;
    uint32_t n = used[k].n;
    memmove(&used[k], &used[k + 1], (size_t)(nused - k - 1) * sizeof *used); nused--;
    heap_now -= n;
    int i = 0;
    while (i < nfree && freer[i].a < a) i++;
    /* merge with the previous and next free ranges */
    if (i > 0 && freer[i - 1].a + freer[i - 1].n == a) {
        freer[i - 1].n += n;
        if (i < nfree && freer[i - 1].a + freer[i - 1].n == freer[i].a) {
            freer[i - 1].n += freer[i].n;
            memmove(&freer[i], &freer[i + 1], (size_t)(nfree - i - 1) * sizeof *freer); nfree--;
        }
        return 1;
    }
    if (i < nfree && a + n == freer[i].a) { freer[i].a = a; freer[i].n += n; return 1; }
    if (nfree >= NRANGE) return 1;
    memmove(&freer[i + 1], &freer[i], (size_t)(nfree - i) * sizeof *freer);
    freer[i].a = a; freer[i].n = n; nfree++;
    return 1;
}
static uint32_t grealloc(uint32_t a, uint32_t n) {
    if (!a) return gmalloc(n);
    uint32_t old = gsize(a);
    if (!old) return 0;
    if (((n + 15) & ~15u) <= old) return a;
    uint32_t b = gmalloc(n);
    if (!b) return 0;
    memcpy(g_vm + b, g_vm + a, old);
    gfree(a);
    return b;
}

/* ---- handles ------------------------------------------------------------------------------------- */
enum { H_FREE, H_DISCFILE, H_HOSTFILE, H_EVENT, H_MUTEX, H_FIND, H_WINDOW, H_KEY, H_THREAD, H_OTHER };
typedef struct {
    int type;
    uint32_t lba, size, pos;          /* disc file */
    FILE *f;                          /* host file */
    int signaled, manual;             /* event */
    char path[512];                   /* find: directory; key: path */
    int find_idx;
    char pattern[128];
} Handle;
#define NH 1024
static Handle hs[NH];
#define HBASE 0x00001000u
static uint32_t h_new(int type) {
    for (int i = 1; i < NH; i++) if (hs[i].type == H_FREE) { memset(&hs[i], 0, sizeof hs[i]); hs[i].type = type; return HBASE + 4u * i; }
    return 0;
}
static Handle *h_get(uint32_t h) {
    if (h < HBASE + 4 || h >= HBASE + 4u * NH || (h & 3)) return NULL;
    Handle *x = &hs[(h - HBASE) / 4];
    return x->type == H_FREE ? NULL : x;
}
#define INVALID_HANDLE 0xFFFFFFFFu
static uint32_t last_error;

/* ---- the disc (ISO 9660 in the high-density area, exported as disc.img from sector 45000) -------- */
static FILE *disc;
#define HD_LBA0 45000u
static int disc_read(uint32_t lba, uint32_t off, void *buf, uint32_t n) {
    if (!disc || lba < HD_LBA0) return -1;
    if (fseeko(disc, (off_t)(lba - HD_LBA0) * 2048 + off, SEEK_SET)) return -1;
    return fread(buf, 1, n, disc) == n ? 0 : -1;
}
typedef struct { char name[128]; uint32_t lba, size; int dir; } DirEnt;
/* the entries of a directory; returns the count (at most max) */
static int iso_list(uint32_t lba, uint32_t size, DirEnt *out, int max) {
    int n = 0;
    uint8_t *d = malloc(size);
    if (!d || disc_read(lba, 0, d, size)) { free(d); return 0; }
    for (uint32_t pos = 0; pos < size && n < max;) {
        uint8_t ln = d[pos];
        if (!ln) { pos = (pos / 2048 + 1) * 2048; continue; }
        uint8_t nl = d[pos + 32];
        if (!(nl == 1 && (d[pos + 33] == 0 || d[pos + 33] == 1))) {
            DirEnt *e = &out[n++];
            int k = 0;
            for (; k < nl && k < 127 && d[pos + 33 + k] != ';'; k++) e->name[k] = (char)d[pos + 33 + k];
            e->name[k] = 0;
            if (k && e->name[k - 1] == '.') e->name[k - 1] = 0;     /* "README." -> "README" */
            memcpy(&e->lba, d + pos + 2, 4);
            memcpy(&e->size, d + pos + 10, 4);
            e->dir = (d[pos + 25] & 2) != 0;
        }
        pos += ln;
    }
    free(d);
    return n;
}
static int iso_root(uint32_t *lba, uint32_t *size) {
    uint8_t s[2048];
    for (uint32_t i = 16; i < 32; i++) {
        if (disc_read(HD_LBA0 + i, 0, s, 2048)) return -1;
        if (s[0] == 1 && !memcmp(s + 1, "CD001", 5)) { memcpy(lba, s + 156 + 2, 4); memcpy(size, s + 156 + 10, 4); return 0; }
    }
    return -1;
}
/* path on the disc ("DATA/TRACK1.BIN", '/' or '\\') -> entry; 0 when found */
static int iso_find(const char *path, DirEnt *found) {
    uint32_t lba, size;
    if (iso_root(&lba, &size)) return -1;
    DirEnt cur = {"", lba, size, 1};
    char comp[128];
    const char *p = path;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        int k = 0;
        while (*p && *p != '/' && *p != '\\' && k < 127) comp[k++] = *p++;
        comp[k] = 0;
        if (!cur.dir) return -1;
        static DirEnt ents[4096];
        int n = iso_list(cur.lba, cur.size, ents, 4096), hit = -1;
        for (int i = 0; i < n; i++) if (!strcasecmp(ents[i].name, comp)) { hit = i; break; }
        if (hit < 0) return -1;
        cur = ents[hit];
    }
    *found = cur;
    return 0;
}

/* Windows CE path -> where it is: on the disc ("\CD-ROM\..." or the game's own folder), else a host
 * folder that stands in for the console's RAM file system (native/m1/wce_files) */
static int on_disc(const char *wpath, const char **rest) {
    const char *p = wpath;
    while (*p == '\\' || *p == '/') p++;
    if (!strncasecmp(p, "CD-ROM", 6) && (p[6] == '\\' || p[6] == '/' || !p[6])) { *rest = p + 6; return 1; }
    if (!strncasecmp(p, "CDROM", 5) && (p[5] == '\\' || p[5] == '/' || !p[5])) { *rest = p + 5; return 1; }
    return 0;
}
static void host_path(const char *wpath, char *out, size_t max) {
    char rel[512];
    size_t o = 0;
    for (const char *p = wpath; *p && o + 1 < sizeof rel; p++) rel[o++] = *p == '\\' ? '/' : *p;
    rel[o] = 0;
    snprintf(out, max, "%s/wce_files/%s", g_dir, rel[0] == '/' ? rel + 1 : rel);
}
static void mkdirs_for(const char *path) {
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
}

/* ---- registry (in memory for now) ----------------------------------------------------------------- */
#define NREG 256
static struct { char key[256], name[128]; uint32_t type, len; uint8_t data[512]; } reg[NREG];
static int nreg;

/* ---- windows and messages --------------------------------------------------------------------------- */
static uint32_t wndproc_of_class[32]; static char class_name[32][64]; static int nclass;
static uint32_t main_hwnd, main_wndproc;
#define NQ 256
static struct { uint32_t hwnd, msg, wp, lp; } q[NQ];
static int qhead, qtail;
static void post(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if ((qtail + 1) % NQ == qhead) return;
    q[qtail].hwnd = hwnd; q[qtail].msg = msg; q[qtail].wp = wp; q[qtail].lp = lp; qtail = (qtail + 1) % NQ;
}

/* call a function of the game from here (a window procedure, a callback): its result */
#define GUEST_RET 0x7DFFFFF0u
uint32_t wince_call(SH4 *c, uint32_t fn, int n, const uint32_t *a) {
    uint32_t save_pr = c->pr, save_sp = c->r[15], save_r[8];
    memcpy(save_r, c->r, sizeof save_r);
    uint32_t sp = save_sp - (n > 4 ? 4u * (uint32_t)n : 16u);
    sp &= ~7u;
    for (int i = 0; i < n; i++) {
        if (i < 4) c->r[4 + i] = a[i];
        else wr32(c, sp + 4u * i, a[i]);
    }
    c->r[15] = sp;
    c->pr = GUEST_RET;
    sh4_call(c, fn);
    uint32_t r0 = c->r[0];
    c->r[15] = save_sp;
    c->pr = save_pr;
    memcpy(c->r, save_r, sizeof save_r);
    c->r[0] = r0;
    return r0;
}
static uint32_t send(SH4 *c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (!main_wndproc) return 0;
    uint32_t a[4] = {hwnd, msg, wp, lp};
    return wince_call(c, main_wndproc, 4, a);
}

/* ---- printf for the game's format strings -------------------------------------------------------- */
typedef struct { SH4 *c; int idx; uint32_t va; } Args;     /* va: a va_list (guest pointer), else 0 */
static uint32_t next32(Args *A) {
    SH4 *c = A->c;
    if (A->va) { uint32_t v = rd32(c, A->va); A->va += 4; return v; }
    uint32_t v = ARG(A->idx); A->idx++; return v;
}
static double next_double(Args *A) {
    uint32_t lo = next32(A), hi = next32(A);
    uint64_t v = ((uint64_t)hi << 32) | lo; double d; memcpy(&d, &v, 8); return d;
}
static int gformat(char *out, size_t max, uint32_t fmt, Args *A) {
    SH4 *c = A->c;
    size_t o = 0;
    char spec[32], tmp[512];
    for (uint32_t p = fmt;; p++) {
        char ch = (char)rd8(c, p);
        if (!ch) break;
        if (ch != '%') { if (o + 1 < max) out[o++] = ch; continue; }
        int k = 0;
        spec[k++] = '%';
        p++;
        ch = (char)rd8(c, p);
        if (ch == '%') { if (o + 1 < max) out[o++] = '%'; continue; }
        while (strchr("-+ #0", ch) && k < 20) { spec[k++] = ch; ch = (char)rd8(c, ++p); }
        if (ch == '*') { k += snprintf(spec + k, 12, "%d", (int)next32(A)); ch = (char)rd8(c, ++p); }
        while (isdigit((unsigned char)ch) && k < 20) { spec[k++] = ch; ch = (char)rd8(c, ++p); }
        if (ch == '.') {
            spec[k++] = ch; ch = (char)rd8(c, ++p);
            if (ch == '*') { k += snprintf(spec + k, 12, "%d", (int)next32(A)); ch = (char)rd8(c, ++p); }
            while (isdigit((unsigned char)ch) && k < 24) { spec[k++] = ch; ch = (char)rd8(c, ++p); }
        }
        int wide = 0, big = 0;
        while (strchr("hlLwI", ch)) {
            if (ch == 'l' || ch == 'w') wide = 1;
            if (ch == 'I' && rd8(c, p + 1) == '6' && rd8(c, p + 2) == '4') { big = 1; p += 2; }
            if (ch == 'L') big = 1;
            ch = (char)rd8(c, ++p);
        }
        tmp[0] = 0;
        switch (ch) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c':
            if (big) {
                uint32_t lo = next32(A), hi = next32(A);
                spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = ch; spec[k] = 0;
                snprintf(tmp, sizeof tmp, spec, ((uint64_t)hi << 32) | lo);
            } else {
                spec[k++] = ch; spec[k] = 0;
                snprintf(tmp, sizeof tmp, spec, next32(A));
            }
            break;
        case 'p':
            snprintf(tmp, sizeof tmp, "%08X", next32(A));
            break;
        case 'f': case 'e': case 'E': case 'g': case 'G':
            spec[k++] = ch; spec[k] = 0;
            snprintf(tmp, sizeof tmp, spec, next_double(A));
            break;
        case 's': case 'S': {
            uint32_t s = next32(A);
            char str[400];
            if (!s) strcpy(str, "(null)");
            else if ((ch == 'S') != wide) gwstr(s, str, sizeof str);     /* %S / %ls: the other width */
            else gstr(s, str, sizeof str);
            spec[k++] = 's'; spec[k] = 0;
            snprintf(tmp, sizeof tmp, spec, str);
            break;
        }
        default:
            snprintf(tmp, sizeof tmp, "%%%c", ch);
        }
        for (char *t = tmp; *t && o + 1 < max; t++) out[o++] = *t;
    }
    out[o] = 0;
    return (int)o;
}
static void put_str(uint32_t a, const char *s) {
    size_t n = strlen(s);
    for (size_t i = 0; i <= n; i++) wr8(&g_cpu, a + (uint32_t)i, (uint8_t)s[i]);
}

/* ---- the system functions -------------------------------------------------------------------------- */
typedef void (*ApiFn)(SH4 *c);
static unsigned long long vtime_ms(SH4 *c) { return c->cycles / 200000ull; }       /* 200 MHz */
static void advance_ms(SH4 *c, uint32_t ms) {
    uint64_t n = (uint64_t)ms * 200000ull;
    for (uint64_t done = 0; done < n; done += 200000) { c->cycles += 200000; hw_tick(c, 200000); }
}

#define API(name) static void api_##name(SH4 *c)
#define RET(v) (c->r[0] = (uint32_t)(v))

/* memory */
API(LocalAlloc) { uint32_t a = gmalloc(ARG(1)); if (a && (ARG(0) & 0x40)) memset(g_vm + a, 0, ARG(1)); RET(a); }
API(LocalFree) { gfree(ARG(0)); RET(0); }
API(LocalReAlloc) { RET(grealloc(ARG(0), ARG(1))); }
API(LocalSize) { RET(gsize(ARG(0))); }
API(malloc) { RET(gmalloc(ARG(0))); }
API(calloc) { uint32_t n = ARG(0) * ARG(1), a = gmalloc(n); if (a) memset(g_vm + a, 0, n); RET(a); }
API(free) { gfree(ARG(0)); RET(0); }
API(realloc) { RET(grealloc(ARG(0), ARG(1))); }
API(HeapAlloc) { uint32_t a = gmalloc(ARG(2)); if (a && (ARG(1) & 8)) memset(g_vm + a, 0, ARG(2)); RET(a); }
API(HeapFree) { RET(gfree(ARG(2))); }
API(HeapReAlloc) { RET(grealloc(ARG(2), ARG(3))); }
API(HeapSize) { RET(gsize(ARG(2))); }
API(GetProcessHeap) { RET(0x00000F00u); }
API(VirtualAlloc) {
    uint32_t a = ARG(0), n = ARG(1);
    if (a && a < VM_SIZE) { RET(a); return; }          /* committing reserved memory: it is all there */
    a = gmalloc((n + 0xFFF) & ~0xFFFu);
    if (a) memset(g_vm + a, 0, n);
    RET(a);
}
API(VirtualFree) { if (ARG(2) & 0x8000) gfree(ARG(0)); RET(1); }
API(memset) { uint32_t d = ARG(0), v = ARG(1) & 0xFF, n = ARG(2); for (uint32_t i = 0; i < n; i++) wr8(c, d + i, v); RET(d); }
API(memcpy) {
    uint32_t d = ARG(0), s = ARG(1), n = ARG(2);
    uint8_t *pd = P(d), *ps = P(s);
    if (pd && ps && P(d + n - 1) && P(s + n - 1)) memmove(pd, ps, n);
    else for (uint32_t i = 0; i < n; i++) wr8(c, d + i, rd8(c, s + i));
    RET(d);
}
API(memcmp) {
    uint32_t a = ARG(0), b = ARG(1), n = ARG(2);
    int r = 0;
    for (uint32_t i = 0; i < n && !r; i++) r = (int)rd8(c, a + i) - (int)rd8(c, b + i);
    RET(r);
}
/* strings */
API(strlen) { RET(gstrlen(ARG(0))); }
API(strcpy) { uint32_t d = ARG(0), s = ARG(1), i = 0; uint32_t ch; do { ch = rd8(c, s + i); wr8(c, d + i, ch); i++; } while (ch); RET(d); }
API(strncpy) {
    uint32_t d = ARG(0), s = ARG(1), n = ARG(2), i = 0;
    for (; i < n; i++) { uint32_t ch = rd8(c, s + i); wr8(c, d + i, ch); if (!ch) break; }
    for (; i < n; i++) wr8(c, d + i, 0);
    RET(d);
}
API(strcat) { uint32_t d = ARG(0), s = ARG(1), e = d + (uint32_t)gstrlen(d), i = 0, ch; do { ch = rd8(c, s + i); wr8(c, e + i, ch); i++; } while (ch); RET(d); }
API(strncat) {
    uint32_t d = ARG(0), s = ARG(1), n = ARG(2), e = d + (uint32_t)gstrlen(d), i = 0;
    for (; i < n; i++) { uint32_t ch = rd8(c, s + i); if (!ch) break; wr8(c, e + i, ch); }
    wr8(c, e + i, 0);
    RET(d);
}
API(strcmp) {
    uint32_t a = ARG(0), b = ARG(1);
    for (uint32_t i = 0;; i++) {
        int x = (int)rd8(c, a + i), y = (int)rd8(c, b + i);
        if (x != y || !x) { RET(x - y); return; }
    }
}
API(strstr) {
    char h[4096], n[512];
    gstr(ARG(0), h, sizeof h); gstr(ARG(1), n, sizeof n);
    char *f = strstr(h, n);
    RET(f ? ARG(0) + (uint32_t)(f - h) : 0);
}
API(atoi) { char s[64]; gstr(ARG(0), s, sizeof s); RET(atoi(s)); }
API(toupper) { RET(toupper((int)ARG(0))); }
API(tolower) { RET(tolower((int)ARG(0))); }
API(abs) { RET(abs((int32_t)ARG(0))); }
API(iswctype) {
    uint32_t ch = ARG(0) & 0xFFFF, m = ARG(1) & 0xFFFF, r = 0;
    if (ch < 128) {
        if ((m & 0x01) && isupper((int)ch)) r |= 0x01;
        if ((m & 0x02) && islower((int)ch)) r |= 0x02;
        if ((m & 0x04) && isdigit((int)ch)) r |= 0x04;
        if ((m & 0x08) && isspace((int)ch)) r |= 0x08;
        if ((m & 0x10) && ispunct((int)ch)) r |= 0x10;
        if ((m & 0x20) && iscntrl((int)ch)) r |= 0x20;
        if ((m & 0x80) && isxdigit((int)ch)) r |= 0x80;
        if ((m & 0x100) && isalpha((int)ch)) r |= 0x100;
    }
    RET(r);
}
API(wcscpy) { uint32_t d = ARG(0), s = ARG(1), i = 0, ch; do { ch = rd16(c, s + i); wr16(c, d + i, ch); i += 2; } while (ch); RET(d); }
API(wcslen) { uint32_t s = ARG(0), n = 0; while (rd16(c, s + 2 * n)) n++; RET(n); }
static uint32_t rand_state = 1;
API(rand) { rand_state = rand_state * 214013u + 2531011u; RET((rand_state >> 16) & 0x7FFF); }
API(srand) { rand_state = ARG(0); RET(0); }
API(sprintf) { char b[4096]; Args A = {c, 2, 0}; int n = gformat(b, sizeof b, ARG(1), &A); put_str(ARG(0), b); RET(n); }
API(vsprintf) { char b[4096]; Args A = {c, 0, ARG(2)}; int n = gformat(b, sizeof b, ARG(1), &A); put_str(ARG(0), b); RET(n); }
API(_vsnprintf) {
    char b[4096]; Args A = {c, 0, ARG(3)};
    int n = gformat(b, sizeof b, ARG(2), &A);
    uint32_t max = ARG(1);
    if ((uint32_t)n >= max) { b[max] = 0; n = -1; }
    put_str(ARG(0), b);
    RET(n);
}
static FILE *game_log;
static void glog(const char *s) {
    if (!game_log) { char p[1200]; snprintf(p, sizeof p, "%s/wce_debug.txt", g_dir); game_log = fopen(p, "w"); }
    if (game_log) { fputs(s, game_log); fflush(game_log); }
}
API(printf) { char b[4096]; Args A = {c, 1, 0}; int n = gformat(b, sizeof b, ARG(0), &A); glog(b); RET(n); }
API(OutputDebugStringW) { char b[2048]; gwstr(ARG(0), b, sizeof b); glog(b); RET(0); }
/* stdio on the game's own files: mapped to the same paths as CreateFile */
API(fopen) {
    char p[512], m[16], hp[1200];
    gstr(ARG(0), p, sizeof p); gstr(ARG(1), m, sizeof m);
    host_path(p, hp, sizeof hp);
    if (strchr(m, 'w') || strchr(m, 'a')) mkdirs_for(hp);
    FILE *f = fopen(hp, m);
    if (!f) { RET(0); return; }
    uint32_t h = h_new(H_HOSTFILE);
    if (!h) { fclose(f); RET(0); return; }
    h_get(h)->f = f;
    RET(h);
}
API(fclose) { Handle *h = h_get(ARG(0)); if (h && h->f) fclose(h->f); if (h) h->type = H_FREE; RET(0); }
API(fflush) { Handle *h = h_get(ARG(0)); if (h && h->f) fflush(h->f); RET(0); }
API(fputs) { Handle *h = h_get(ARG(1)); char b[4096]; gstr(ARG(0), b, sizeof b); if (h && h->f) fputs(b, h->f); else glog(b); RET(0); }
API(fprintf) { char b[4096]; Args A = {c, 2, 0}; int n = gformat(b, sizeof b, ARG(1), &A); Handle *h = h_get(ARG(0)); if (h && h->f) fputs(b, h->f); else glog(b); RET(n); }
API(vfprintf) { char b[4096]; Args A = {c, 0, ARG(2)}; int n = gformat(b, sizeof b, ARG(1), &A); Handle *h = h_get(ARG(0)); if (h && h->f) fputs(b, h->f); else glog(b); RET(n); }

/* compiler helpers: integer division, 64-bit shifts and multiplies, float conversions */
API(_divls) { int32_t a = (int32_t)ARG(0), b = (int32_t)ARG(1); RET(b ? (b == -1 ? (uint32_t)-(int64_t)a : (uint32_t)(a / b)) : 0); }
API(_divlu) { uint32_t b = ARG(1); RET(b ? ARG(0) / b : 0); }
API(_modls) { int32_t a = (int32_t)ARG(0), b = (int32_t)ARG(1); RET(b && b != -1 ? (uint32_t)(a % b) : 0); }
API(_modlu) { uint32_t b = ARG(1); RET(b ? ARG(0) % b : 0); }
static uint64_t a64(SH4 *c, int k) { return ((uint64_t)ARG(k + 1) << 32) | ARG(k); }
static void ret64(SH4 *c, uint64_t v) { c->r[0] = (uint32_t)v; c->r[1] = (uint32_t)(v >> 32); }
API(_muli64) { ret64(c, a64(c, 0) * a64(c, 2)); }
API(_rshi64) { ret64(c, (uint64_t)((int64_t)a64(c, 0) >> (ARG(2) & 63))); }
API(_rshu64) { ret64(c, a64(c, 0) >> (ARG(2) & 63)); }
API(_lshi64) { ret64(c, a64(c, 0) << (ARG(2) & 63)); }
API(_itos) { FRET(c, (float)(int32_t)ARG(0)); }
API(_utos) { FRET(c, (float)ARG(0)); }
API(_stoi) { RET((int32_t)FARG(c, 0)); }
API(_stou) { float f = FARG(c, 0); RET(f <= 0 ? 0u : (uint32_t)f); }
API(_muld) { DRET(c, DARG(c, 0) * DARG(c, 1)); }
API(_divd) { DRET(c, DARG(c, 0) / DARG(c, 1)); }
API(_addd) { DRET(c, DARG(c, 0) + DARG(c, 1)); }
API(_subd) { DRET(c, DARG(c, 0) - DARG(c, 1)); }
API(_ned) { RET(DARG(c, 0) != DARG(c, 1)); }
API(_eqd) { RET(DARG(c, 0) == DARG(c, 1)); }
/* maths (doubles in dr4, dr6; result dr0) */
API(acos) { DRET(c, acos(DARG(c, 0))); }
API(asin) { DRET(c, asin(DARG(c, 0))); }
API(atan) { DRET(c, atan(DARG(c, 0))); }
API(atan2) { DRET(c, atan2(DARG(c, 0), DARG(c, 1))); }
API(cos) { DRET(c, cos(DARG(c, 0))); }
API(sin) { DRET(c, sin(DARG(c, 0))); }
API(tan) { DRET(c, tan(DARG(c, 0))); }
API(sqrt) { DRET(c, sqrt(DARG(c, 0))); }
API(pow) { DRET(c, pow(DARG(c, 0), DARG(c, 1))); }
API(fmod) { DRET(c, fmod(DARG(c, 0), DARG(c, 1))); }
API(floor) { DRET(c, floor(DARG(c, 0))); }
API(ceil) { DRET(c, ceil(DARG(c, 0))); }
API(fabs) { DRET(c, fabs(DARG(c, 0))); }

/* time */
API(GetTickCount) { RET(vtime_ms(c)); }
API(timeGetTime) { RET(vtime_ms(c)); }
API(Sleep) { advance_ms(c, ARG(0) ? ARG(0) : 1); RET(0); }
API(QueryPerformanceFrequency) { wr32(c, ARG(0), 1000000); wr32(c, ARG(0) + 4, 0); RET(1); }
API(QueryPerformanceCounter) { uint64_t us = c->cycles / 200; wr32(c, ARG(0), (uint32_t)us); wr32(c, ARG(0) + 4, (uint32_t)(us >> 32)); RET(1); }
API(GetLastError) { RET(last_error); }
API(SetLastError) { last_error = ARG(0); RET(0); }

/* files */
static uint32_t open_path(SH4 *c, const char *path, uint32_t access, uint32_t disp) {
    const char *rest;
    if (!strncasecmp(path, "\\Device\\", 8)) {          /* a driver (\Device\CDROM0): DeviceIoControl only */
        uint32_t h = h_new(H_OTHER);
        return h;
    }
    if (on_disc(path, &rest)) {
        DirEnt e;
        if (iso_find(rest, &e) || e.dir) { last_error = 2; return INVALID_HANDLE; }
        uint32_t h = h_new(H_DISCFILE);
        Handle *x = h_get(h);
        x->lba = e.lba; x->size = e.size; x->pos = 0;
        return h;
    }
    char hp[1200];
    host_path(path, hp, sizeof hp);
    const char *mode = "rb";
    int write = (access & 0x40000000u) != 0;
    struct stat st;
    int exists = stat(hp, &st) == 0;
    if (write) {
        mkdirs_for(hp);
        if (disp == 1 && exists) { last_error = 80; return INVALID_HANDLE; }     /* CREATE_NEW */
        if (disp == 3 && !exists) { last_error = 2; return INVALID_HANDLE; }     /* OPEN_EXISTING */
        mode = (disp == 2 || disp == 1 || (disp == 4 && !exists) || disp == 5) ? "w+b" : "r+b";
        if (disp == 4 && !exists) mode = "w+b";
    } else if (!exists) {
        /* not written by the game: maybe a file of the game's own folder on the disc */
        const char *p = path;
        while (*p == '\\') p++;
        DirEnt e;
        if (!iso_find(p, &e) && !e.dir) {
            uint32_t h = h_new(H_DISCFILE);
            Handle *x = h_get(h);
            x->lba = e.lba; x->size = e.size;
            return h;
        }
        last_error = 2;
        return INVALID_HANDLE;
    }
    FILE *f = fopen(hp, mode);
    if (!f) { last_error = 5; return INVALID_HANDLE; }
    uint32_t h = h_new(H_HOSTFILE);
    h_get(h)->f = f;
    (void)c;
    return h;
}
static unsigned long files_opened, files_missing;
API(CreateFileW) {
    char path[512];
    gwstr(ARG(0), path, sizeof path);
    uint32_t h = open_path(c, path, ARG(1), ARG(4));
    if (h == INVALID_HANDLE) { if (files_missing++ < 40) hle_note("CreateFileW %s: not found", path); }
    else files_opened++;
    RET(h);
}
API(ReadFile) {
    Handle *h = h_get(ARG(0));
    uint32_t buf = ARG(1), n = ARG(2), got = 0;
    if (h && h->type == H_DISCFILE) {
        if (h->pos < h->size) {
            got = n < h->size - h->pos ? n : h->size - h->pos;
            uint8_t *dst = P(buf);
            uint8_t *tmp = (dst && P(buf + got - 1)) ? dst : malloc(got);
            uint32_t abs = h->pos;
            if (disc_read(h->lba + abs / 2048, abs % 2048, tmp, got)) got = 0;
            if (tmp != dst) { for (uint32_t i = 0; i < got; i++) wr8(c, buf + i, tmp[i]); free(tmp); }
            h->pos += got;
        }
    } else if (h && h->type == H_HOSTFILE) {
        uint8_t *tmp = malloc(n ? n : 1);
        got = (uint32_t)fread(tmp, 1, n, h->f);
        for (uint32_t i = 0; i < got; i++) wr8(c, buf + i, tmp[i]);
        free(tmp);
    } else { RET(0); return; }
    if (ARG(3)) wr32(c, ARG(3), got);
    RET(1);
}
API(WriteFile) {
    Handle *h = h_get(ARG(0));
    uint32_t buf = ARG(1), n = ARG(2);
    if (!h || h->type != H_HOSTFILE) { RET(0); return; }
    for (uint32_t i = 0; i < n; i++) fputc((int)rd8(c, buf + i), h->f);
    if (ARG(3)) wr32(c, ARG(3), n);
    RET(1);
}
API(SetFilePointer) {
    Handle *h = h_get(ARG(0));
    int32_t d = (int32_t)ARG(1);
    uint32_t how = ARG(3);
    if (h && h->type == H_DISCFILE) {
        int64_t p = how == 0 ? d : how == 1 ? (int64_t)h->pos + d : (int64_t)h->size + d;
        if (p < 0) p = 0;
        h->pos = (uint32_t)p; RET(h->pos); return;
    }
    if (h && h->type == H_HOSTFILE) { fseek(h->f, d, how == 0 ? SEEK_SET : how == 1 ? SEEK_CUR : SEEK_END); RET(ftell(h->f)); return; }
    RET(0xFFFFFFFFu);
}
API(GetFileSize) {
    Handle *h = h_get(ARG(0));
    if (ARG(1)) wr32(c, ARG(1), 0);
    if (h && h->type == H_DISCFILE) { RET(h->size); return; }
    if (h && h->type == H_HOSTFILE) { long cur = ftell(h->f); fseek(h->f, 0, SEEK_END); long n = ftell(h->f); fseek(h->f, cur, SEEK_SET); RET(n); return; }
    RET(0xFFFFFFFFu);
}
API(CloseHandle) {
    Handle *h = h_get(ARG(0));
    if (h && h->type == H_HOSTFILE && h->f) fclose(h->f);
    if (h) h->type = H_FREE;
    RET(1);
}
API(DeleteFileW) { char p[512], hp[1200]; gwstr(ARG(0), p, sizeof p); host_path(p, hp, sizeof hp); RET(remove(hp) == 0); }
API(CreateDirectoryW) { char p[512], hp[1200]; gwstr(ARG(0), p, sizeof p); host_path(p, hp, sizeof hp); mkdirs_for(hp); RET(mkdir(hp, 0755) == 0); }
API(CopyFileW) {
    char a[512], b[512], hb[1200];
    gwstr(ARG(0), a, sizeof a); gwstr(ARG(1), b, sizeof b); host_path(b, hb, sizeof hb);
    uint32_t h = open_path(c, a, 0x80000000u, 3);
    Handle *x = h_get(h);
    if (!x) { RET(0); return; }
    mkdirs_for(hb);
    FILE *o = fopen(hb, "wb");
    if (o) {
        if (x->type == H_DISCFILE) {
            uint8_t *buf = malloc(x->size ? x->size : 1);
            if (!disc_read(x->lba, 0, buf, x->size)) fwrite(buf, 1, x->size, o);
            free(buf);
        } else { int ch; while ((ch = fgetc(x->f)) != EOF) fputc(ch, o); fclose(x->f); }
        fclose(o);
    }
    x->type = H_FREE;
    RET(o != NULL);
}
/* WIN32_FIND_DATAW: attributes, 3 FILETIMEs, size high, size low, oid, name[260] */
static int wildmatch(const char *pat, const char *s) {
    if (!*pat) return !*s;
    if (*pat == '*') return wildmatch(pat + 1, s) || (*s && wildmatch(pat, s + 1));
    if (*pat == '?' ) return *s && wildmatch(pat + 1, s + 1);
    if (*pat == '.' && !*s && !strcmp(pat, ".*")) return 1;
    return tolower((unsigned char)*pat) == tolower((unsigned char)*s) && wildmatch(pat + 1, s + 1);
}
static int find_next(SH4 *c, Handle *h, uint32_t out) {
    const char *rest;
    if (!on_disc(h->path, &rest)) return 0;
    DirEnt dir, ents[1024];
    if (iso_find(rest, &dir) || !dir.dir) return 0;
    int n = iso_list(dir.lba, dir.size, ents, 1024);
    while (h->find_idx < n) {
        DirEnt *e = &ents[h->find_idx++];
        if (!wildmatch(h->pattern, e->name)) continue;
        for (uint32_t i = 0; i < 40; i += 4) wr32(c, out + i, 0);
        wr32(c, out, e->dir ? 0x10 : 0x01);              /* directory / read-only */
        wr32(c, out + 32, e->size);
        put_wstr(out + 40, e->name, 260);
        return 1;
    }
    return 0;
}
API(FindFirstFileW) {
    char p[512];
    gwstr(ARG(0), p, sizeof p);
    uint32_t hh = h_new(H_FIND);
    Handle *h = h_get(hh);
    char *slash = strrchr(p, '\\');
    if (slash) { snprintf(h->pattern, sizeof h->pattern, "%s", slash + 1); *slash = 0; snprintf(h->path, sizeof h->path, "%s", p); }
    else { snprintf(h->pattern, sizeof h->pattern, "%s", p); h->path[0] = 0; }
    if (!find_next(c, h, ARG(1))) { h->type = H_FREE; last_error = 2; RET(INVALID_HANDLE); return; }
    RET(hh);
}
API(FindNextFileW) { Handle *h = h_get(ARG(0)); RET(h && h->type == H_FIND && find_next(c, h, ARG(1))); }
API(FindClose) { Handle *h = h_get(ARG(0)); if (h) h->type = H_FREE; RET(1); }
/* the CD-ROM driver (\Device\CDROM0): table of contents, volume and CD audio. Codes are
 * CTL_CODE(FILE_DEVICE_CD_ROM, function, METHOD_BUFFERED, FILE_READ_ACCESS) = 0x24000 | function << 2. */
static uint32_t cd_volume = 0xFFFFFFFFu;
static void msf(SH4 *c, uint32_t at, uint32_t lba) {
    uint32_t f = lba + 150;
    wr8(c, at, 0); wr8(c, at + 1, (uint8_t)(f / 4500)); wr8(c, at + 2, (uint8_t)(f / 75 % 60)); wr8(c, at + 3, (uint8_t)(f % 75));
}
API(DeviceIoControl) {
    uint32_t code = ARG(1), in = ARG(2), insz = ARG(3), out = ARG(4), outsz = ARG(5), done = ARG(6);
    uint32_t n = 0;
    switch (code) {
    case 0x24000: {                                  /* READ_TOC: CDROM_TOC, tracks as MSF, then the lead-out */
        int num, data, k = 0, first = 0, last = 0;
        uint32_t lba, sectors, end = 0;
        for (uint32_t i = 0; i < 804 && i < outsz; i += 4) wr32(c, out + i, 0);
        for (int i = 0; hle_cd_track(i, &num, &lba, &sectors, &data) && k < 99; i++, k++) {
            uint32_t t = out + 4 + 8u * (uint32_t)k;
            wr8(c, t + 1, (uint8_t)(0x10 | (data ? 4 : 0)));
            wr8(c, t + 2, (uint8_t)num);
            msf(c, t + 4, lba);
            if (!first) first = num;
            last = num;
            end = lba + sectors;
        }
        uint32_t t = out + 4 + 8u * (uint32_t)k;
        wr8(c, t + 1, 0x14); wr8(c, t + 2, 0xAA); msf(c, t + 4, end);
        uint32_t len = 2 + 8u * (uint32_t)(k + 1);
        wr8(c, out, (uint8_t)(len >> 8)); wr8(c, out + 1, (uint8_t)len);
        wr8(c, out + 2, (uint8_t)first); wr8(c, out + 3, (uint8_t)last);
        n = 804;
        break;
    }
    case 0x24014: if (outsz >= 4) wr32(c, out, cd_volume); n = 4; break;               /* GET_VOLUME */
    case 0x24028: if (insz >= 4) cd_volume = rd32(c, in); break;                       /* SET_VOLUME */
    case 0x24008: hle_cd_stop(); break;                                                /* STOP_AUDIO */
    case 0x25020:                                    /* play audio tracks {first, last, repeats} */
        if (insz >= 12) hle_cd_play_tracks((int)rd32(c, in), (int)rd32(c, in + 4), (int)rd32(c, in + 8));
        break;
    default: {
        static int logged;
        if (logged++ < 20)
            hle_note("DeviceIoControl(%08X, code %08X, in %08X/%u, out %08X/%u) not handled", ARG(0), code, in, insz, out, outsz);
        RET(0);
        return;
    }
    }
    if (done) wr32(c, done, n);
    RET(1);
}

/* synchronisation: one game thread for now, so waits only check the state */
API(CreateEventW) { uint32_t h = h_new(H_EVENT); Handle *x = h_get(h); x->manual = ARG(1) != 0; x->signaled = ARG(2) != 0; RET(h); }
API(EventModify) {                       /* 1 pulse, 2 reset, 3 set */
    Handle *h = h_get(ARG(0));
    if (h) {
        if (ARG(1) == 3) h->signaled = 1;
        else if (ARG(1) == 2) h->signaled = 0;
        else if (ARG(1) == 1) h->signaled = 0;      /* nobody else waits: a pulse ends at once */
    }
    RET(h != NULL);
}
API(CreateMutexW) { uint32_t h = h_new(H_MUTEX); h_get(h)->signaled = ARG(1) == 0; RET(h); }
API(ReleaseMutex) { Handle *h = h_get(ARG(0)); if (h) h->signaled = 1; RET(1); }
static unsigned long waits_timed_out;
API(WaitForSingleObject) {
    Handle *h = h_get(ARG(0));
    uint32_t ms = ARG(1);
    if (!h) { RET(0xFFFFFFFFu); return; }
    if (h->type == H_MUTEX) { h->signaled = 0; RET(0); return; }
    if (h->type == H_EVENT) {
        if (h->signaled) { if (!h->manual) h->signaled = 0; RET(0); return; }
        /* nothing can set it while this thread waits: let the time pass, then time out */
        if (ms != 0xFFFFFFFFu) { advance_ms(c, ms); RET(0x102); return; }
        if (waits_timed_out++ < 8) hle_note("WaitForSingleObject(%08X, INFINITE) on an event nobody sets (from %08X): returned", ARG(0), c->pr);
        advance_ms(c, 16);
        RET(0);
        return;
    }
    RET(0);
}
API(InitializeCriticalSection) { RET(0); }
API(DeleteCriticalSection) { RET(0); }
API(EnterCriticalSection) { RET(0); }
API(LeaveCriticalSection) { RET(0); }
API(GetCurrentThreadId) { RET(0x00000100u); }
API(GetCurrentProcessId) { RET(0x00000200u); }

/* windows */
API(RegisterClassW) {
    uint32_t wc = ARG(0);
    if (nclass < 32) {
        wndproc_of_class[nclass] = rd32(c, wc + 4);
        gwstr(rd32(c, wc + 36), class_name[nclass], sizeof class_name[0]);
        nclass++;
    }
    RET(0xC000 + nclass);
}
API(CreateWindowExW) {
    char cls[64], title[128];
    gwstr(ARG(1), cls, sizeof cls); gwstr(ARG(2), title, sizeof title);
    uint32_t proc = 0;
    for (int i = 0; i < nclass; i++) if (!strcasecmp(class_name[i], cls)) proc = wndproc_of_class[i];
    if (!proc && nclass) proc = wndproc_of_class[nclass - 1];
    uint32_t h = h_new(H_WINDOW);
    if (!main_hwnd) { main_hwnd = h; main_wndproc = proc; }
    hle_note("window \"%s\" (class %s, %dx%d)", title, cls, (int)ARG(6), (int)ARG(7));
    /* CREATESTRUCT-less WM_CREATE (lParam 0 would crash some code, so give it a zeroed one) */
    uint32_t cs = gmalloc(48);
    if (cs) { memset(g_vm + cs, 0, 48); wr32(c, cs + 4, ARG(10)); }
    if (proc) {
        uint32_t a[4] = {h, 0x0001, 0, cs};                     /* WM_CREATE */
        uint32_t r = wince_call(c, proc, 4, a);
        if (r == 0xFFFFFFFFu) { h_get(h)->type = H_FREE; if (main_hwnd == h) main_hwnd = 0; RET(0); return; }
    }
    post(h, 0x0006, 1, 0);                                      /* WM_ACTIVATE */
    post(h, 0x0007, 0, 0);                                      /* WM_SETFOCUS */
    RET(h);
}
API(DestroyWindow) { if (ARG(0) == main_hwnd) { send(c, main_hwnd, 0x0002, 0, 0); } RET(1); }   /* WM_DESTROY */
API(ShowWindow) { RET(1); }
API(UpdateWindow) { RET(1); }
API(SetActiveWindow) { RET(main_hwnd); }
API(GetActiveWindow) { RET(main_hwnd); }
API(GetForegroundWindow) { RET(main_hwnd); }
API(SetForegroundWindow) { RET(1); }
API(SetFocus) { RET(main_hwnd); }
API(GetSystemMetrics) { uint32_t i = ARG(0); RET(i == 0 ? 640 : i == 1 ? 480 : 0); }
API(GetKeyState) { RET(0); }
API(DefWindowProcW) { RET(0); }
API(PostQuitMessage) { post(0, 0x0012, ARG(0), 0); RET(0); }                /* WM_QUIT */
API(PostMessageW) { post(ARG(0), ARG(1), ARG(2), ARG(3)); RET(1); }
API(SendMessageW) { RET(send(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
static unsigned long peeks;
API(PeekMessageW) {
    uint32_t msg = ARG(0), remove = ARG(4);
    peeks++;
    if (qhead == qtail) {
        /* a game loop that only polls messages: let a little time pass so frames and timers move on */
        if (peeks % 64 == 0) advance_ms(c, 1);
        RET(0);
        return;
    }
    wr32(c, msg, q[qhead].hwnd); wr32(c, msg + 4, q[qhead].msg); wr32(c, msg + 8, q[qhead].wp);
    wr32(c, msg + 12, q[qhead].lp); wr32(c, msg + 16, (uint32_t)vtime_ms(c)); wr32(c, msg + 20, 0); wr32(c, msg + 24, 0);
    if (remove & 1) qhead = (qhead + 1) % NQ;
    RET(1);
}
API(GetMessageW) {
    if (qhead == qtail) { advance_ms(c, 16); post(main_hwnd, 0x0000, 0, 0); }       /* WM_NULL: keep it moving */
    wr32(c, ARG(0), q[qhead].hwnd); wr32(c, ARG(0) + 4, q[qhead].msg); wr32(c, ARG(0) + 8, q[qhead].wp);
    wr32(c, ARG(0) + 12, q[qhead].lp);
    uint32_t m = q[qhead].msg;
    qhead = (qhead + 1) % NQ;
    RET(m != 0x0012);
}
API(TranslateMessage) { RET(0); }
API(DispatchMessageW) {
    uint32_t m = ARG(0);
    uint32_t hwnd = rd32(c, m);
    RET(send(c, hwnd ? hwnd : main_hwnd, rd32(c, m + 4), rd32(c, m + 8), rd32(c, m + 12)));
}
API(SetRect) { wr32(c, ARG(0), ARG(1)); wr32(c, ARG(0) + 4, ARG(2)); wr32(c, ARG(0) + 8, ARG(3)); wr32(c, ARG(0) + 12, ARG(4)); RET(1); }
/* GDI text over a surface: not drawn yet */
API(SetBkColor) { RET(0); }
API(SetBkMode) { RET(1); }
API(SetTextColor) { RET(0); }
API(ExtTextOutW) { RET(1); }

/* resources: the program's resource section (none of this game's needs it yet) */
API(FindResourceW) { RET(0); }
API(LoadResource) { RET(0); }

/* registry, in memory */
API(RegOpenKeyExW) {
    char k[256]; gwstr(ARG(1), k, sizeof k);
    for (int i = 0; i < nreg; i++) if (!strcasecmp(reg[i].key, k)) {
        uint32_t h = h_new(H_KEY); snprintf(h_get(h)->path, sizeof h_get(h)->path, "%s", k); wr32(c, ARG(4), h); RET(0); return;
    }
    RET(2);                                                      /* ERROR_FILE_NOT_FOUND */
}
API(RegCreateKeyExW) {
    char k[256]; gwstr(ARG(1), k, sizeof k);
    uint32_t h = h_new(H_KEY); snprintf(h_get(h)->path, sizeof h_get(h)->path, "%s", k);
    wr32(c, ARG(7), h);
    if (ARG(8)) wr32(c, ARG(8), 1);                              /* REG_CREATED_NEW_KEY */
    RET(0);
}
API(RegCloseKey) { Handle *h = h_get(ARG(0)); if (h) h->type = H_FREE; RET(0); }
API(RegQueryValueExW) {
    Handle *h = h_get(ARG(0)); char n[128]; gwstr(ARG(1), n, sizeof n);
    for (int i = 0; h && i < nreg; i++) if (!strcasecmp(reg[i].key, h->path) && !strcasecmp(reg[i].name, n)) {
        if (ARG(3)) wr32(c, ARG(3), reg[i].type);
        uint32_t cap = ARG(5) ? rd32(c, ARG(5)) : 0;
        if (ARG(5)) wr32(c, ARG(5), reg[i].len);
        if (ARG(4)) { if (cap < reg[i].len) { RET(234); return; } for (uint32_t k = 0; k < reg[i].len; k++) wr8(c, ARG(4) + k, reg[i].data[k]); }
        RET(0); return;
    }
    RET(2);
}
API(RegSetValueExW) {
    Handle *h = h_get(ARG(0)); char n[128]; gwstr(ARG(1), n, sizeof n);
    if (!h) { RET(6); return; }
    int i = 0;
    for (; i < nreg; i++) if (!strcasecmp(reg[i].key, h->path) && !strcasecmp(reg[i].name, n)) break;
    if (i == nreg) { if (nreg == NREG) { RET(14); return; } nreg++; }
    snprintf(reg[i].key, sizeof reg[i].key, "%s", h->path); snprintf(reg[i].name, sizeof reg[i].name, "%s", n);
    reg[i].type = ARG(3); reg[i].len = ARG(5) > 512 ? 512 : ARG(5);
    for (uint32_t k = 0; k < reg[i].len; k++) reg[i].data[k] = (uint8_t)rd8(c, ARG(4) + k);
    RET(0);
}

/* the console: firmware settings, back to the boot menu */
API(SetFirmwareValues) { RET(1); }
API(ResetToFirmware) { m1_stop(c, "the game asked to go back to the Dreamcast menu (ResetToFirmware)", c->pr); }
API(ExitThread) { m1_stop(c, "the game's thread exited", c->pr); }
API(TerminateProcess) { m1_stop(c, "the game ended its process", c->pr); }

/* DirectX and the controllers: answered in the next steps (W2 graphics, W3 sound, W4 input) */
#define E_FAIL 0x80004005u
API(MapleEnumerateDevices) { RET(0); }
API(MapleCreateDevice) { RET(E_FAIL); }

static const struct { const char *name; ApiFn fn; } apis[] = {
#define A(n) {#n, api_##n}
    A(LocalAlloc), A(LocalFree), A(LocalReAlloc), A(LocalSize), A(malloc), A(calloc), A(free), A(realloc),
    A(HeapAlloc), A(HeapFree), A(HeapReAlloc), A(HeapSize), A(GetProcessHeap), A(VirtualAlloc), A(VirtualFree),
    A(memset), A(memcpy), {"memmove", api_memcpy}, A(memcmp),
    A(strlen), A(strcpy), A(strncpy), A(strcat), A(strncat), A(strcmp), A(strstr), A(atoi), A(toupper),
    A(tolower), A(abs), A(iswctype), A(wcscpy), A(wcslen), A(rand), A(srand), A(sprintf), A(vsprintf),
    A(_vsnprintf), A(printf), A(OutputDebugStringW), A(fopen), A(fclose), A(fflush), A(fputs), A(fprintf),
    A(vfprintf),
    A(_divls), A(_divlu), A(_modls), A(_modlu), A(_muli64), A(_rshi64), A(_rshu64), A(_lshi64), A(_itos),
    A(_utos), A(_stoi), A(_stou), A(_muld), A(_divd), A(_addd), A(_subd), A(_ned), A(_eqd),
    A(acos), A(asin), A(atan), A(atan2), A(cos), A(sin), A(tan), A(sqrt), A(pow), A(fmod), A(floor), A(ceil),
    A(fabs),
    A(GetTickCount), A(timeGetTime), A(Sleep), A(QueryPerformanceFrequency), A(QueryPerformanceCounter),
    A(GetLastError), A(SetLastError),
    A(CreateFileW), A(ReadFile), A(WriteFile), A(SetFilePointer), A(GetFileSize), A(CloseHandle),
    A(DeleteFileW), A(CreateDirectoryW), A(CopyFileW), A(FindFirstFileW), A(FindNextFileW), A(FindClose),
    A(DeviceIoControl),
    A(CreateEventW), A(EventModify), A(CreateMutexW), A(ReleaseMutex), A(WaitForSingleObject),
    A(InitializeCriticalSection), A(DeleteCriticalSection), A(EnterCriticalSection), A(LeaveCriticalSection),
    A(GetCurrentThreadId), A(GetCurrentProcessId),
    A(RegisterClassW), A(CreateWindowExW), A(DestroyWindow), A(ShowWindow), A(UpdateWindow),
    A(SetActiveWindow), A(GetActiveWindow), A(GetForegroundWindow), A(SetForegroundWindow), A(SetFocus),
    A(GetSystemMetrics), A(GetKeyState), A(DefWindowProcW), A(PostQuitMessage), A(PostMessageW),
    A(SendMessageW), A(PeekMessageW), A(GetMessageW), A(TranslateMessage), A(DispatchMessageW), A(SetRect),
    A(SetBkColor), A(SetBkMode), A(SetTextColor), A(ExtTextOutW), A(FindResourceW), A(LoadResource),
    A(RegOpenKeyExW), A(RegCreateKeyExW), A(RegCloseKey), A(RegQueryValueExW), A(RegSetValueExW),
    A(SetFirmwareValues), A(ResetToFirmware), A(ExitThread), A(TerminateProcess),
    {"DirectDrawCreate", wce_DirectDrawCreate}, {"DirectSoundCreate", wce_DirectSoundCreate}, {"DirectSoundEnumerateW", wce_DirectSoundEnumerateW}, {"DirectInputCreateW", wce_DirectInputCreateW},
    A(MapleEnumerateDevices), A(MapleCreateDevice),
#undef A
};

/* ---- the import thunks ------------------------------------------------------------------------------- */
static struct Thunk { char dll[24], name[48]; int ord; ApiFn fn; unsigned long calls; uint32_t first_pr, ret; } th[THUNK_MAX];
static int nth;

/* for d3d.c and the other system stand-ins */
uint32_t wce_alloc(uint32_t n) { uint32_t a = gmalloc(n); if (a) memset(g_vm + a, 0, n); return a; }
void wce_free(uint32_t a) { gfree(a); }
uint8_t *wce_ptr(uint32_t a) { return P(a); }
void wce_advance_ms(SH4 *c, uint32_t ms) { advance_ms(c, ms); }
void wce_event_set(uint32_t h) { Handle *x = h_get(h); if (x && x->type == H_EVENT) x->signaled = 1; }
uint32_t wce_time_ms(SH4 *c) { return (uint32_t)vtime_ms(c); }
/* a thunk for a function written in C (a COM method, say): unwritten ones (fn NULL) return ret */
uint32_t wince_thunk_fn(const char *dll, const char *name, void (*fn)(SH4 *c), uint32_t ret) {
    if (nth >= THUNK_MAX) return 0;
    struct Thunk *t = &th[nth];
    snprintf(t->dll, sizeof t->dll, "%s", dll);
    snprintf(t->name, sizeof t->name, "%s", name);
    t->ord = -1; t->fn = fn; t->ret = ret;
    return THUNK_BASE + 4u * (uint32_t)nth++;
}

static ApiFn find_api(const char *name) {
    for (size_t i = 0; i < sizeof apis / sizeof apis[0]; i++) if (!strcmp(apis[i].name, name)) return apis[i].fn;
    return NULL;
}
uint32_t wince_thunk(const char *dll, const char *name, int ord) {
    if (nth >= THUNK_MAX) return 0;
    struct Thunk *t = &th[nth];
    snprintf(t->dll, sizeof t->dll, "%s", dll);
    snprintf(t->name, sizeof t->name, "%s", name);
    t->ord = ord;
    t->fn = find_api(name);
    return THUNK_BASE + 4u * (uint32_t)nth++;
}

static uint32_t entry_args[4];
int wince_init(const char *dir) {
    char path[1200];
    snprintf(path, sizeof path, "%s/wince.txt", dir);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[256];
    uint32_t stack = 0x10000;
    while (fgets(line, sizeof line, f)) {
        char key[32], val[160];
        if (sscanf(line, "%31s %159s", key, val) != 2 || key[0] == '#') continue;
        if (!strcmp(key, "exe")) snprintf(exe_name, sizeof exe_name, "%s", val);
        else if (!strcmp(key, "base")) exe_base = (uint32_t)strtoul(val, NULL, 16);
        else if (!strcmp(key, "entry")) exe_entry = (uint32_t)strtoul(val, NULL, 16);
        else if (!strcmp(key, "stack")) stack = (uint32_t)strtoul(val, NULL, 16);
    }
    fclose(f);
    (void)stack;
    g_vm = calloc(1, VM_SIZE);
    g_wince = 1;
    snprintf(path, sizeof path, "%s/exe.bin", dir);
    if (!(f = fopen(path, "rb"))) { fprintf(stderr, "missing %s\n", path); exit(1); }
    exe_size = (uint32_t)fread(g_vm + exe_base, 1, VM_SIZE - exe_base, f);
    fclose(f);
    snprintf(path, sizeof path, "%s/disc.img", dir);
    disc = fopen(path, "rb");
    heap_init(HEAP_LO, HEAP_HI);
    /* fill the import slots */
    snprintf(path, sizeof path, "%s/imports.txt", dir);
    if ((f = fopen(path, "r"))) {
        while (fgets(line, sizeof line, f)) {
            char dll[64], ords[16], name[96];
            unsigned slot;
            if (line[0] == '#' || sscanf(line, "%x %63s %15s %95s", &slot, dll, ords, name) != 4) continue;
            if (!strcmp(name, "?")) snprintf(name, sizeof name, "%s#%s", dll, ords);
            uint32_t t = wince_thunk(dll, name, ords[0] == '-' ? -1 : atoi(ords));
            memcpy(g_vm + slot, &t, 4);
        }
        fclose(f);
    }
    return 1;
}

void wince_start(SH4 *c) {
    aica_default_levels();                 /* what the kernel's sound driver sets up: CD audio audible */
    c->r[15] = STACK_TOP;
    sh4_set_sr(c, 0x000000F0u);          /* user mode */
    c->fpscr = 0x00040001u;
    c->pr = STOP_ADDR;
    /* WinMainCRTStartup(hInstance, hPrevInstance, lpCmdLine, nCmdShow) */
    uint32_t cmd = gmalloc(4);
    wr32(c, cmd, 0);
    entry_args[0] = exe_base; entry_args[1] = 0; entry_args[2] = cmd; entry_args[3] = 1;
    for (int i = 0; i < 4; i++) c->r[4 + i] = entry_args[i];
    c->r[15] -= 16;
    fprintf(stderr, "M1: Windows CE program %s, %u bytes at %08X, entry %08X, %d imports\n", exe_name, exe_size,
            exe_base, exe_entry, nth);
    hle_note("Windows CE program %s started at %08X", exe_name, exe_entry);
    sh4_call(c, exe_entry);
}

/* Implicit kernel calls: Windows CE headers turn some functions into calls to fixed addresses,
 * FIRST_METHOD - ((api set << 8) | method) * 2 with FIRST_METHOD 0xFFFFFE01 on SH; the kernel takes them
 * from the instruction fetch fault. Sets: 0 Win32, 1 current thread, 2 current process. */
#define FIRST_METHOD 0xFFFFFE01u
static struct { uint32_t set, method; unsigned long calls; uint32_t first_pr; } implicit[64];
static int nimplicit;
static unsigned long implicit_logged;
int wince_implicit(SH4 *c, uint32_t a) {
    if (!g_wince || a < 0xF0000000u || a > FIRST_METHOD || ((FIRST_METHOD - a) & 1)) return 0;
    uint32_t id = (FIRST_METHOD - a) / 2, set = id >> 8, method = id & 0xFF;
    int k = 0;
    for (; k < nimplicit; k++) if (implicit[k].set == set && implicit[k].method == method) break;
    if (k == nimplicit && nimplicit < 64) { implicit[k].set = set; implicit[k].method = method; implicit[k].first_pr = c->pr; nimplicit++; }
    if (k < 64) implicit[k].calls++;
    if (set == 2 && method == 2) {                       /* TerminateProcess(hProcess, exit code) */
        char why[96];
        snprintf(why, sizeof why, "the game ended itself (TerminateProcess, exit code %d)", (int)c->r[5]);
        m1_stop(c, why, c->pr);
    }
    if (implicit_logged++ < 32)
        hle_note("implicit kernel call: set %u method %u at %08X not written yet: returned 0 (args %08X %08X %08X %08X, from %08X)",
                 set, method, a, c->r[4], c->r[5], c->r[6], c->r[7], c->pr);
    c->r[0] = 0;
    c->pc = c->pr;
    return 1;
}

static unsigned long unknown_logged;
void wince_api(SH4 *c, uint32_t a) {
    if (a == GUEST_RET) return;
    int k = (int)((a - THUNK_BASE) / 4);
    if (k < 0 || k >= nth) { m1_stop(c, "a call into the Windows CE system at an unknown address", a); }
    struct Thunk *t = &th[k];
    if (!t->calls++) t->first_pr = c->pr;
    if (t->fn) { t->fn(c); return; }
    if (unknown_logged++ < 64)
        hle_note("%s %s not written yet: returned %X (args %08X %08X %08X %08X, from %08X)", t->dll, t->name,
                 t->ret, c->r[4], c->r[5], c->r[6], c->r[7], c->pr);
    c->r[0] = t->ret;
}

void wince_report(FILE *out) {
    if (!g_wince) return;
    d3d_report(out);
    dinput_report(out);
    dsound_report(out);
    fprintf(out, "\nWindows CE program %s: heap %u KB in use (peak %u KB), %lu files opened, %lu not found\n",
            exe_name, heap_now / 1024, heap_peak / 1024, files_opened, files_missing);
    fprintf(out, "system functions the game called (* = not written yet):\n");
    for (int i = 0; i < nth; i++) {
        if (!th[i].calls) continue;
        fprintf(out, "  %c %-10s %-24s %8lu calls  first from %08X\n", th[i].fn ? ' ' : '*', th[i].dll, th[i].name,
                th[i].calls, th[i].first_pr);
    }
    unsigned missing = 0;
    for (int i = 0; i < nth; i++) missing += !th[i].fn;
    fprintf(out, "imports without code: %u of %d\n", missing, nth);
    for (int i = 0; i < nimplicit; i++)
        fprintf(out, "  implicit kernel call set %u method %u: %lu calls, first from %08X\n", implicit[i].set,
                implicit[i].method, implicit[i].calls, implicit[i].first_pr);
}
