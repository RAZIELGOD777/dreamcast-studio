"""SH-4 -> C static translator (Dreamcast Studio, milestone M1).

usage: python3 sh4c.py <boot.bin> <functions.json> <out_dir> [--base 0x8C010000] [--extra entries.txt]
                       [--files 16]

Writes to out_dir:
  fn_00.c .. fn_NN.c   one C function per SH-4 function:  void f_8c0xxxxx(SH4 *c);
  dispatch.c           sorted address -> function table
  interp.c             the fallback interpreter, generated from the same instruction table
  report.json          what was translated and what was left to the interpreter

Control-flow model: a translated function returns when the SH-4 code executes rts (c->pc holds
the return address). Calls go straight to the callee's C function when the target is known,
otherwise through sh4_call(), which looks the address up and falls back to the interpreter, so
code that was not found statically still runs.
"""
import argparse
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sh4ops  # noqa: E402

ALL_CALLS_DISPATCHED = False   # --trace: every call goes through sh4_call, so the runtime sees it
FN = "f_"          # C name prefix of translated functions (one per program)
BRANCH_SLOT = {"bts", "bfs", "bra", "bsr", "braf", "bsrf", "jsr", "jmp", "rts", "rte"}
MAX_BODY = 60000


class Image:
    def __init__(self, data, base):
        self.data, self.base, self.end = data, base, base + len(data)

    def has(self, a, n=2):
        return self.base <= a and a + n <= self.end

    def u16(self, a):
        return struct.unpack_from("<H", self.data, a - self.base)[0]

    def u32(self, a):
        return struct.unpack_from("<I", self.data, a - self.base)[0]

    def s16(self, a):
        return struct.unpack_from("<h", self.data, a - self.base)[0]


def sx(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def canon(a):
    """Fold RAM mirrors (0x0C/0x8C/0xAC...) to the P1 address the tables use."""
    if a < 0xE0000000 and (a & 0x1C000000) == 0x0C000000:
        return 0x8C000000 | (a & 0x00FFFFFF)
    return a


class Insn:
    __slots__ = ("addr", "op", "name", "kind", "tmpl", "f")

    def __init__(self, addr, op, dec):
        self.addr, self.op = addr, op
        if dec is None:
            self.name, self.kind, self.tmpl, self.f = "undef", "op", "", {}
        else:
            self.name, self.kind, self.tmpl, self.f = dec


def branch_target(ins):
    n, a, f = ins.name, ins.addr, ins.f
    if n in ("bt", "bf", "bts", "bfs"):
        return a + 4 + sx(f["d"], 8) * 2
    if n in ("bra", "bsr"):
        return a + 4 + sx(f["d"], 12) * 2
    return None


class Translator:
    def __init__(self, img, entries):
        self.img = img
        self.entries = set(entries)
        self.cache = {}
        self.report = {"jmp_unresolved": [], "braf_unresolved": [], "undefined": [], "big": [],
                       "tables": 0, "slot_targets": 0}

    def insn(self, a):
        i = self.cache.get(a)
        if i is None:
            if not self.img.has(a):
                return None
            op = self.img.u16(a)
            i = Insn(a, op, sh4ops.decode(op))
            self.cache[a] = i
        return i

    # ---- static guesses -------------------------------------------------------------------
    def reg_const(self, at, reg, limit=24):
        """Value last loaded into reg by mov.l @(disp,PC) in the straight line before `at`."""
        a = at - 2
        for _ in range(limit):
            i = self.insn(a)
            if i is None:
                return None
            if i.name == "movl_pc" and i.f["n"] == reg:
                lit = ((a & ~3) + 4 + i.f["d"] * 4)
                return self.img.u32(lit) if self.img.has(lit, 4) else None
            if i.name == "movw_pc" and i.f["n"] == reg:
                lit = a + 4 + i.f["d"] * 2
                return (self.img.s16(lit) & 0xFFFFFFFF) if self.img.has(lit) else None
            if i.f.get("n") == reg and i.kind == "op" and i.name not in (
                    "movb_s", "movw_s", "movl_s", "movb_s0", "movw_s0", "movl_s0", "movl_sd",
                    "movb_s0d", "movw_s0d", "tst", "cmpeq", "cmphs", "cmpge", "cmphi", "cmpgt",
                    "cmppz", "cmppl", "cmpstr", "fmov_s", "fmov_s0", "pref", "movca", "ocbi",
                    "ocbp", "ocbwb", "tasb", "div0s", "mull", "dmulu", "dmuls", "muluw", "mulsw"):
                return None   # overwritten by something we can't follow
            if i.kind == "br" and a != at - 2:
                return None
            a -= 2
        return None

    def jump_table(self, br):
        """braf/jmp through a table: returns a sorted list of targets or None."""
        a = br.addr
        mova = None
        load = None
        for k in range(1, 10):
            i = self.insn(a - 2 * k)
            if i is None:
                break
            if load is None and br.name == "braf" and i.name == "movw_l0" and i.f["n"] == br.f["m"]:
                load = ("w", i)
            if load is None and br.name == "jmp" and i.name == "movl_l0" and i.f["n"] == br.f["n"]:
                load = ("l", i)
            if i.name == "mova":
                mova = (a - 2 * k + 0) & ~3
                mova = mova + 4 + i.f["d"] * 4
                break
            if i.kind == "br":
                break
        if mova is None or load is None:
            return None
        tb = mova
        targets = []
        lo_code = None
        for k in range(512):
            if br.name == "braf":
                ea = tb + 2 * k
                if not self.img.has(ea) or (lo_code is not None and ea >= lo_code):
                    break
                t = a + 4 + self.img.s16(ea)
            else:
                ea = tb + 4 * k
                if not self.img.has(ea, 4) or (lo_code is not None and ea >= lo_code):
                    break
                t = canon(self.img.u32(ea))
            if t & 1 or not self.img.has(t) or abs(t - a) > 0x40000 or self.insn(t).name == "undef":
                break
            targets.append(t)
            if t > tb and (lo_code is None or t < lo_code):
                lo_code = t
        if not targets:
            return None
        self.report["tables"] += 1
        return sorted(set(targets))

    # ---- body recovery ---------------------------------------------------------------------
    def recover(self, entry):
        body, slots, labels = {}, set(), {entry}
        tables, jmp_guess = {}, {}
        work = [entry]
        new_entries = set()
        while work:
            a = work.pop()
            while True:
                if a in body:
                    break
                if a != entry and a in self.entries:
                    break          # ran into another function: becomes a tail call at emit time
                i = self.insn(a)
                if i is None:
                    break
                body[a] = i
                if len(body) > MAX_BODY:
                    self.report["big"].append("%08x" % entry)
                    return None
                if i.kind == "op":
                    if i.name == "undef":
                        break
                    a += 2
                    continue
                n = i.name
                if n in BRANCH_SLOT:
                    slots.add(a + 2)
                    s = self.insn(a + 2)
                    if s is None:
                        break
                    body.setdefault(a + 2, s)
                t = branch_target(i)
                if n in ("bt", "bf"):
                    labels.add(t)
                    if t not in self.entries or t == entry:
                        work.append(t)
                    a += 2
                    continue
                if n in ("bts", "bfs"):
                    labels.add(t)
                    if t not in self.entries or t == entry:
                        work.append(t)
                    a += 4
                    continue
                if n == "bra":
                    labels.add(t)
                    if t not in self.entries or t == entry:
                        work.append(t)
                    break
                if n == "bsr":
                    if self.img.has(t):
                        new_entries.add(t)
                    a += 4
                    continue
                if n in ("bsrf",):
                    a += 4
                    continue
                if n == "jsr":
                    g = self.reg_const(a, i.f["n"])
                    if g is not None and self.img.has(canon(g)):
                        new_entries.add(canon(g))
                    a += 4
                    continue
                if n in ("braf", "jmp"):
                    tab = self.jump_table(i)
                    if tab:
                        tables[a] = tab
                        for t in tab:
                            labels.add(t)
                            if t not in self.entries or t == entry:
                                work.append(t)
                    elif n == "jmp":
                        g = self.reg_const(a, i.f["n"])
                        if g is not None:
                            g = canon(g)
                            if self.img.has(g) and g not in self.entries:
                                # a long branch inside the function (guarded at run time)
                                jmp_guess[a] = g
                                labels.add(g)
                                work.append(g)
                            elif g in self.entries:
                                jmp_guess[a] = g
                        else:
                            self.report["jmp_unresolved"].append("%08x" % a)
                    else:
                        self.report["braf_unresolved"].append("%08x" % a)
                    break
                # rts / rte
                break
        return body, slots, labels, tables, jmp_guess, new_entries

    def discover(self):
        """Grow the entry set with bsr/jsr targets until nothing new turns up."""
        bodies = {}
        todo = sorted(self.entries)
        while todo:
            nxt = set()
            for e in todo:
                r = self.recover(e)
                bodies[e] = r
                if r:
                    nxt |= {t for t in r[5] if t not in self.entries}
            # a new entry inside an already recovered body splits it: re-recover all once
            if nxt:
                self.entries |= nxt
                todo = sorted(self.entries)
                bodies = {}
                if len(self.entries) > 200000:
                    break
                continue
            todo = []
        # final pass with the complete entry set
        self.bodies = {e: self.recover(e) for e in sorted(self.entries)}
        return self.bodies

    # ---- emission ------------------------------------------------------------------------
    def emit(self, entry):
        r = self.bodies.get(entry)
        if not r:
            return None
        body, slots, labels, tables, jmp_guess, _ = r
        # the entry is always emitted, even when it is also the delay slot of a branch in the body
        order = sorted(a for a in body if a == entry or a not in slots or self._standalone(a, body, slots))
        emitted = set(order)
        L = []
        w = L.append
        fn = FN + "%08x" % entry
        w("void %s(SH4 *c) {" % fn)
        if order and order[0] != entry:
            w("  goto L_%08x;" % entry)

        def go(src, t, indent="  "):
            """C to continue at address t from the branch at src."""
            t = canon(t)
            back = "LOOP(c, 0x%08xu); " % src if t <= src else ""
            if t in emitted:
                return "%s%sgoto L_%08x;" % (indent, back, t)
            if t in self.entries:
                return "%s%s; return;" % (indent, self.callc(t))
            if t in slots:
                self.report["slot_targets"] += 1
            return "%ssh4_resume(c, 0x%08xu); return;" % (indent, t)

        def slot_code(a):
            s = body.get(a + 2)
            if s is None:
                return "  sh4_unimpl(c, 0x%08xu, 0);" % (a + 2)
            if s.kind == "br" or s.name == "undef":
                return "  sh4_unimpl(c, 0x%08xu, 0x%04x);" % (a + 2, s.op)
            return "  " + self.op_code(s)

        def after_call(a):
            ret = a + 4
            return ["  if (c->pc != 0x%08xu) { sh4_ret_mismatch(c, 0x%08xu); return; }" % (ret, ret)]

        prev_falls = None
        for idx, a in enumerate(order):
            if prev_falls is not None and prev_falls != a:
                w(go(prev_falls - 2, prev_falls))
            prev_falls = None
            i = body[a]
            w("L_%08x:" % a)
            n = i.name
            if i.kind == "op":
                if n == "undef":
                    w("  sh4_unimpl(c, 0x%08xu, 0x%04x); return;" % (a, i.op))
                    self.report["undefined"].append("%08x" % a)
                    continue
                w("  " + self.op_code(i))
                prev_falls = a + 2
                continue
            t = branch_target(i)
            if n == "bt":
                w("  if (c->t) {"); w(go(a, t, "    ")); w("  }")
                prev_falls = a + 2
            elif n == "bf":
                w("  if (!c->t) {"); w(go(a, t, "    ")); w("  }")
                prev_falls = a + 2
            elif n in ("bts", "bfs"):
                w("  { uint32_t cond_ = %sc->t;" % ("" if n == "bts" else "!"))
                w(slot_code(a))
                w("  if (cond_) {"); w(go(a, t, "    ")); w("  } }")
                prev_falls = a + 4
            elif n == "bra":
                w(slot_code(a))
                w(go(a, t))
            elif n == "bsr":
                w(slot_code(a))
                w("  c->pr = 0x%08xu;" % (a + 4))
                w("  " + self.callc(canon(t)) + ";")
                L.extend(after_call(a))
                prev_falls = a + 4
            elif n in ("jsr", "bsrf"):
                if n == "jsr":
                    w("  { uint32_t tgt_ = R(%d);" % i.f["n"])
                else:
                    w("  { uint32_t tgt_ = 0x%08xu + R(%d);" % (a + 4, i.f["m"]))
                w(slot_code(a))
                w("  c->pr = 0x%08xu;" % (a + 4))
                g = self.reg_const(a, i.f["n"]) if n == "jsr" else None
                if g is not None and canon(g) in self.entries:
                    w("  if (canon_(tgt_) == 0x%08xu) %s; else sh4_call(c, tgt_); }" % (canon(g), self.callc(canon(g))))
                else:
                    w("  sh4_call(c, tgt_); }")
                L.extend(after_call(a))
                prev_falls = a + 4
            elif n in ("braf", "jmp"):
                if n == "braf":
                    w("  { uint32_t tgt_ = 0x%08xu + R(%d);" % (a + 4, i.f["m"]))
                else:
                    w("  { uint32_t tgt_ = R(%d);" % i.f["n"])
                w(slot_code(a))
                cands = tables.get(a) or ([jmp_guess[a]] if a in jmp_guess else [])
                if cands:
                    w("  switch (canon_(tgt_)) {")
                    for t in cands:
                        w("  case 0x%08xu: %s" % (t, go(a, t, "").strip()))
                    w("  default: break; }")
                w("  sh4_jump(c, tgt_); return; }")
            elif n == "rts":
                w("  { uint32_t tgt_ = c->pr;")
                w(slot_code(a))
                w("  c->pc = tgt_; return; }")
            elif n == "rte":
                w("  { uint32_t tgt_ = c->spc, sr_ = c->ssr;")
                w(slot_code(a))
                w("  sh4_set_sr(c, sr_); c->pc = tgt_; return; }")
        if prev_falls is not None:
            w(go(prev_falls - 2, prev_falls))
        w("}")
        return "\n".join(L)

    def _standalone(self, a, body, slots):
        return False

    def callc(self, t):
        if t in self.entries and self.bodies.get(t) and not ALL_CALLS_DISPATCHED:
            return FN + "%08x(c)" % t
        return "sh4_call(c, 0x%08xu)" % t

    @staticmethod
    def op_code(i):
        return sh4ops.render(i.tmpl, i.f, "0x%08xu" % i.addr) if i.tmpl else ";"


# ---- interpreter generation ---------------------------------------------------------------
def gen_interp():
    L = []
    w = L.append
    w('/* generated by sh4c.py from sh4ops.py: the fallback interpreter */')
    w('#include "sh4rt.h"')
    w('#include "rt.h"')
    w('static uint8_t optab[65536];')
    w('enum {')
    w('  OP_UNDEF = 0,')
    for k, (_, _, name, _, _, _, _) in enumerate(sh4ops.TABLE):
        w('  OP_%s,' % name.upper())
    w('};')
    w('void interp_init(void) {')
    w('  static const struct { uint16_t mask, val; uint8_t id; } pats[] = {')
    for mask, val, name, _, _, _, _ in sh4ops.TABLE:
        w('    {0x%04x, 0x%04x, OP_%s},' % (mask, val, name.upper()))
    w('  };')
    w('  for (uint32_t op = 0; op < 65536; op++) {')
    w('    optab[op] = OP_UNDEF;')
    w('    for (unsigned k = 0; k < sizeof pats / sizeof pats[0]; k++)')
    w('      if ((op & pats[k].mask) == pats[k].val) { optab[op] = pats[k].id; break; }')
    w('  }')
    w('}')

    def fields(f):
        out = []
        for k, (lo, hi) in f.items():
            out.append("const uint32_t %s = (op >> %d) & 0x%x; (void)%s;" % (k, lo, (1 << (hi - lo + 1)) - 1, k))
        return " ".join(out)

    # ordinary instructions: one step; returns 0 if the opcode is a branch or undefined
    w('int interp_op(SH4 *c, uint32_t pc, uint32_t op) {')
    w('  (void)pc;')
    w('  switch (optab[op]) {')
    for _, _, name, kind, tmpl, f, _ in sh4ops.TABLE:
        if kind != "op":
            continue
        body = tmpl.format(PC="pc", n="n", m="m", i="i", d="d") if tmpl else ""
        w('  case OP_%s: { %s %s } return 1;' % (name.upper(), fields(f), body))
    w('  default: return 0;')
    w('  }')
    w('}')
    # the run loop with branches
    w(r'''
static uint32_t sx8(uint32_t v) { return (uint32_t)(int32_t)(int8_t)v; }
static uint32_t sx12(uint32_t v) { return (uint32_t)(((int32_t)(v << 20)) >> 20); }

static void slot(SH4 *c, uint32_t a) {
    uint32_t op = rd16(c, a);
    if (!interp_op(c, a, op)) sh4_unimpl(c, a, op);
}

/* run from pc until the code returns (rts/rte at this level); calls go through sh4_call */
void interp_run(SH4 *c, uint32_t pc) {
    for (;;) {
        uint32_t op = rd16(c, pc);
        if (interp_op(c, pc, op)) { pc += 2; c->cycles++; continue; }
        uint32_t n = (op >> 8) & 15, m = (op >> 4) & 15, t;
        switch (optab[op]) {
        case OP_BT:  if (c->t)  { t = pc + 4 + (sx8(op & 0xFF) << 1); if (t <= pc) LOOP(c, pc); pc = t; } else pc += 2; break;
        case OP_BF:  if (!c->t) { t = pc + 4 + (sx8(op & 0xFF) << 1); if (t <= pc) LOOP(c, pc); pc = t; } else pc += 2; break;
        case OP_BTS: { uint32_t cond = c->t; t = pc + 4 + (sx8(op & 0xFF) << 1); slot(c, pc + 2);
                       if (cond) { if (t <= pc) LOOP(c, pc); pc = t; } else pc += 4; break; }
        case OP_BFS: { uint32_t cond = !c->t; t = pc + 4 + (sx8(op & 0xFF) << 1); slot(c, pc + 2);
                       if (cond) { if (t <= pc) LOOP(c, pc); pc = t; } else pc += 4; break; }
        case OP_BRA: t = pc + 4 + (sx12(op & 0xFFF) << 1); slot(c, pc + 2); if (t <= pc) LOOP(c, pc); pc = t; break;
        case OP_BRAF: t = pc + 4 + R(n); slot(c, pc + 2); if (t <= pc) LOOP(c, pc); pc = t; break;
        case OP_JMP: t = R(n); slot(c, pc + 2); if (t <= pc) LOOP(c, pc); pc = t; break;
        case OP_BSR: t = pc + 4 + (sx12(op & 0xFFF) << 1); goto call;
        case OP_BSRF: t = pc + 4 + R(n); goto call;
        case OP_JSR: t = R(n); goto call;
        call:
            slot(c, pc + 2);
            c->pr = pc + 4;
            sh4_call(c, t);
            if (c->pc != pc + 4) { sh4_ret_mismatch(c, pc + 4); return; }   /* as translated code does */
            pc += 4;
            break;
        case OP_RTS: t = c->pr; slot(c, pc + 2); c->pc = t; return;
        case OP_RTE: { t = c->spc; uint32_t sr = c->ssr; slot(c, pc + 2); sh4_set_sr(c, sr); c->pc = t; return; }
        default:
            (void)m;
            sh4_unimpl(c, pc, op);
            return;
        }
    }
}
''')
    return "\n".join(L)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("boot")
    ap.add_argument("functions")
    ap.add_argument("out")
    ap.add_argument("--base", default="0x8C010000")
    ap.add_argument("--extra", default=None)
    ap.add_argument("--files", type=int, default=16)
    ap.add_argument("--tag", default="p0", help="program tag: C names f_<tag>_<addr>, table g_fns_<tag>")
    ap.add_argument("--trace", action="store_true", help="no direct calls: every call goes through the runtime")
    ap.add_argument("--interp", default=None, help="also write interp.c into this directory")
    ap.add_argument("--hooks", default=None, help="lines 'address c_function': the runtime takes over that function")
    args = ap.parse_args()
    base = int(args.base, 16)
    global FN, ALL_CALLS_DISPATCHED
    FN = "f_%s_" % args.tag
    ALL_CALLS_DISPATCHED = args.trace
    img = Image(open(args.boot, "rb").read(), base)
    fns = json.load(open(args.functions))
    entries = {canon(int(f["addr"], 16)) for f in fns}
    if args.extra and os.path.exists(args.extra):
        for line in open(args.extra):
            line = line.split("#")[0].strip()
            if line:
                entries.add(canon(int(line, 16)))
    entries = {e for e in entries if img.has(e) and not e & 1}
    hooks = {}
    if args.hooks and os.path.exists(args.hooks):
        for line in open(args.hooks):
            line = line.split("#")[0].split()
            if len(line) >= 2:
                hooks[canon(int(line[0], 16))] = line[1]
                entries.add(canon(int(line[0], 16)))
    # the Katana SDK's setjmp/longjmp pair, used by thread libraries: found by their code
    SAVE = (0x24f2, 0x14e1, 0x0e2a, 0x14e2)          # mov.l r15,@r4; mov.l r14,@(4,r4); sts pr,r14; ...
    RESTORE = (0x2052, 0x7450, 0xf049, 0xf149)       # mov.l r5,@r0; add #80,r4; fmov.s @r4+,fr0; ...
    for e in sorted(entries):
        if not img.has(e, 10):
            continue
        ops = tuple(img.u16(e + 2 * k) for k in range(5))
        if ops[:4] == SAVE and e not in hooks:
            hooks[e] = "thread_save"
        elif ops[1:5] == RESTORE and e not in hooks:
            hooks[e] = "thread_restore"
    if hooks:
        print("hooks: " + ", ".join("%08x %s" % kv for kv in sorted(hooks.items())))
    tr = Translator(img, entries)
    tr.discover()
    os.makedirs(args.out, exist_ok=True)
    good = [e for e in sorted(tr.entries) if tr.bodies.get(e)]
    codes = []
    for e in good:
        code = tr.emit(e)
        if e in hooks:
            # the original stays callable as fo_<addr>; f_<addr> hands it to the runtime's hook
            code = code.replace("void %s%08x(SH4 *c) {" % (FN, e), "void %so%08x(SH4 *c) {" % (FN, e), 1)
            code += "\nvoid %s%08x(SH4 *c) { %s(c, %so%08x); }" % (FN, e, hooks[e], FN, e)
        codes.append((e, code))
    nfiles = max(1, args.files)
    per = (sum(len(c) for _, c in codes) // nfiles) + 1
    hdr = '#include "sh4rt.h"\n#include "rt.h"\n#include "fns.h"\n\n'
    with open(os.path.join(args.out, "fns.h"), "w") as fh:
        fh.write("/* generated */\n")
        for e in good:
            fh.write("void %s%08x(SH4 *c);\n" % (FN, e))
        for e, name in sorted(hooks.items()):
            fh.write("void %s(SH4 *c, FnPtr orig);\n" % name)
    k, size, fh = 0, 0, None
    for e, code in codes:
        if fh is None or size > per:
            if fh:
                fh.close()
            fh = open(os.path.join(args.out, "fn_%02d.c" % k), "w")
            fh.write(hdr)
            k += 1
            size = 0
        fh.write(code + "\n\n")
        size += len(code)
    if fh:
        fh.close()
    with open(os.path.join(args.out, "dispatch.c"), "w") as fh:
        fh.write('#include "sh4rt.h"\n#include "rt.h"\n#include "fns.h"\n')
        fh.write("const FnEntry g_fns_%s[] = {\n" % args.tag)
        for e in good:
            fh.write("  {0x%08xu, %s%08x},\n" % (e, FN, e))
        fh.write("};\nconst unsigned g_nfns_%s = %d;\n" % (args.tag, len(good)))
    if args.interp:
        with open(os.path.join(args.interp, "interp.c"), "w") as fh:
            fh.write(gen_interp())
    rep = tr.report
    insns = sum(len(tr.bodies[e][0]) for e in good)
    rep.update({"functions_ghidra": len(fns), "functions": len(good), "instructions": insns,
                "files": k})
    for key in ("jmp_unresolved", "braf_unresolved", "undefined"):
        rep[key + "_count"] = len(rep[key])
    json.dump(rep, open(os.path.join(args.out, "report.json"), "w"), indent=1)
    print("translated %d functions (%d from Ghidra), %d instructions, %d files; "
          "jump tables %d, unresolved jmp %d, braf %d, undefined %d"
          % (len(good), len(fns), insns, k, rep["tables"], len(rep["jmp_unresolved"]),
             len(rep["braf_unresolved"]), len(rep["undefined"])))


if __name__ == "__main__":
    main()
