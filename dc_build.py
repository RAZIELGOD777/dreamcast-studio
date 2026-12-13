#!/usr/bin/env python3
"""Dreamcast Studio: turn a game's decompiled C into buildable source projects and compile them.

  export/c/      the decompiled C as a compilable project (one file per function)
  export/cpp/    the same code as a C++ project
  export/rust/   the C translated to Rust with c2rust
  build/<lang>-<linux|windows>/   compiled libraries and a report of what did not compile

This compiles the game's code for a PC; it does not make the game playable. The code still
reads and writes Dreamcast hardware (graphics, sound, disc, controllers) that a PC does not
have. The result is source and libraries to study and port by hand.

usage: dc_build.py <project> export-c | to-cpp | to-rust | build <c|cpp|rust> <linux|windows>
"""
import json
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

JOBS = max(2, os.cpu_count() or 4)
C_FLAGS = ["-std=gnu17", "-fpermissive", "-w", "-O1", "-fno-strict-aliasing", "-fwrapv"]
CXX_FLAGS = ["-std=gnu++20", "-fpermissive", "-w", "-O1", "-fno-strict-aliasing", "-fwrapv"]
CLANG_FLAGS = ["-std=gnu17", "-w", "-Wno-error=int-conversion", "-Wno-error=incompatible-pointer-types",
               "-Wno-error=implicit-function-declaration", "-Wno-error=return-mismatch",
               "-Wno-error=incompatible-function-pointer-types"]
WINDOWS = os.name == "nt"
# On Windows the MinGW-w64 compilers (MSYS2 or WinLibs) are usually called plain gcc / g++.
TOOLS = {
    ("c", "linux"): "gcc", ("c", "windows"): "x86_64-w64-mingw32-gcc",
    ("cpp", "linux"): "g++", ("cpp", "windows"): "x86_64-w64-mingw32-g++",
}
if WINDOWS:
    TOOLS = {("c", "windows"): shutil.which("x86_64-w64-mingw32-gcc") and "x86_64-w64-mingw32-gcc" or "gcc",
             ("cpp", "windows"): shutil.which("x86_64-w64-mingw32-g++") and "x86_64-w64-mingw32-g++" or "g++"}
RUST_TARGET = {"linux": "x86_64-unknown-linux-gnu", "windows": "x86_64-pc-windows-gnu"}
EXE = ".exe" if os.name == "nt" else ""
CARGO = shutil.which("cargo") or str(Path.home() / ".cargo" / "bin" / ("cargo" + EXE))
C2RUST = shutil.which("c2rust") or str(Path.home() / ".cargo" / "bin" / ("c2rust" + EXE))

KEYWORDS = set("""if else while for do return goto switch case break continue default sizeof struct union typedef
enum const static void volatile extern register signed unsigned char short int long float double""".split())
IDENT = re.compile(r"^[A-Za-z_]\w*$")
INOUT = re.compile(r"\b((?:in|unaff|extraout)_\w+|register0x[0-9a-fA-F]+)")
CALL = re.compile(r"(?<![\w.>*])([A-Za-z_]\w*)\s*\(")


class BuildError(Exception):
    pass


def host_env(**extra):
    """The environment for outside tools: without the AppImage's bundled Python and Qt paths."""
    env = dict(os.environ)
    for k in ("PYTHONHOME", "PYTHONPATH", "PYTHONDONTWRITEBYTECODE", "QT_PLUGIN_PATH", "QT_QPA_PLATFORM_PLUGIN_PATH"):
        env.pop(k, None)
    if "DC_ORIG_LD_LIBRARY_PATH" in env:
        orig = env.pop("DC_ORIG_LD_LIBRARY_PATH")
        if orig:
            env["LD_LIBRARY_PATH"] = orig
        else:
            env.pop("LD_LIBRARY_PATH", None)
    env.update(extra)
    return env


# ---------------------------------------------------------------- the Ghidra compatibility header
def compat_header():
    """Types and helper operations that Ghidra's decompiled C uses."""
    L = ["/* Ghidra's decompiler types and helper operations, for compiling its C on a PC. */",
         "#pragma once", "#include <stdint.h>", "#include <stddef.h>", "#include <string.h>",
         "#ifndef __cplusplus", "#include <stdbool.h>", "#endif", "",
         "typedef uint8_t undefined; typedef uint8_t undefined1; typedef uint16_t undefined2;",
         "typedef uint32_t undefined3; typedef uint32_t undefined4; typedef uint64_t undefined5;",
         "typedef uint64_t undefined6; typedef uint64_t undefined7; typedef uint64_t undefined8;",
         "typedef uint8_t byte; typedef int8_t sbyte; typedef uint16_t word; typedef uint32_t dword;",
         "typedef uint64_t qword; typedef uint32_t uint; typedef uint16_t ushort; typedef uint8_t uchar;",
         "typedef uint32_t ulong; typedef int64_t longlong; typedef uint64_t ulonglong;",
         "typedef uint32_t uint3; typedef int32_t int3; typedef uint64_t uint5; typedef int64_t int5;",
         "typedef uint64_t uint6; typedef int64_t int6; typedef uint64_t uint7; typedef int64_t int7;",
         "typedef long double float10; typedef uint16_t wchar16; typedef uint32_t wchar32;",
         "/* Ghidra's string data types (Windows CE programs use them for their text) */",
         "typedef char string[1]; typedef uint16_t unicode[1]; typedef uint32_t unicode32[1];",
         "typedef char TerminatedCString[1]; typedef uint16_t TerminatedUnicode[1]; typedef uint32_t ImageBaseOffset32;",
         "#ifdef __cplusplus", "typedef uint code(...);", "#else", "typedef uint code();", "#endif", "typedef void *pointer; typedef uint32_t pointer32;", "",
         "#ifdef __cplusplus", "#define DC_ANYARGS ...", "#define DC_C extern \"C\"", "#else",
         "#define DC_ANYARGS", "#define DC_C", "#endif", "",
         "/* Called in place of code that does not exist on a PC (see dc_runtime.c). */",
         "DC_C void dc_unimplemented(const char *what);", "DC_C void halt_baddata(void);",
         "DC_C void halt_unimplemented(void);", ""]
    sizes = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}
    ssizes = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}

    def ut(n):
        return sizes.get(n, "uint64_t")

    def st(n):
        return ssizes.get(n, "int64_t")
    for a in range(1, 9):
        for b in range(1, 9):
            if a + b <= 8:
                mask = "0x%XULL" % ((1 << (8 * b)) - 1) if b < 8 else "0xFFFFFFFFFFFFFFFFULL"
                L.append("#define CONCAT%d%d(a, b) ((%s)((((uint64_t)(a)) << %d) | (((uint64_t)(b)) & %s)))"
                         % (a, b, ut(a + b), 8 * b, mask))
            if b < a:
                L.append("#define SUB%d%d(v, off) ((%s)(((uint64_t)(v)) >> ((off) * 8)))" % (a, b, ut(b)))
            if b > a:
                L.append("#define ZEXT%d%d(v) ((%s)(%s)(v))" % (a, b, ut(b), ut(a)))
                L.append("#define SEXT%d%d(v) ((%s)(%s)(v))" % (a, b, st(b), st(a)))
    for n in (1, 2, 4, 8):
        u, s = ut(n), st(n)
        L.append("#define CARRY%d(a, b) ((%s)((%s)(a) + (%s)(b)) < (%s)(a))" % (n, u, u, u, u))
        L.append("#define SCARRY%d(a, b) ((((%s)(a) ^ (%s)((%s)(a) + (%s)(b))) & ((%s)(b) ^ (%s)((%s)(a) + (%s)(b)))) < 0)"
                 % (n, s, s, u, u, s, s, u, u))
        L.append("#define SBORROW%d(a, b) ((((%s)(a) ^ (%s)(b)) & ((%s)(a) ^ (%s)((%s)(a) - (%s)(b)))) < 0)"
                 % (n, s, s, s, s, u, u))
    L += ["#define POPCOUNT(v) __builtin_popcountll((uint64_t)(v))",
          "#define LZCOUNT(v) ((v) ? __builtin_clzll((uint64_t)(v)) : 64)", ""]
    return "\n".join(L) + "\n"


COMPAT_NAMES = re.compile(r"^(CONCAT\d\d|SUB\d\d|ZEXT\d\d|SEXT\d\d|CARRY\d|SCARRY\d|SBORROW\d|POPCOUNT|LZCOUNT|"
                          r"halt_baddata|halt_unimplemented|dc_unimplemented)$")

RUNTIME_C = r"""/* What the compiled code calls when it reaches something a PC does not have. */
#include <stdio.h>
#include "ghidra.h"

DC_C void dc_unimplemented(const char *what)
{
    static int shown;
    if (shown++ < 50)
        fprintf(stderr, "[dreamcast] not available on PC: %s\n", what);
}

DC_C void halt_baddata(void) { dc_unimplemented("halt_baddata (Ghidra could not decode this code)"); }
DC_C void halt_unimplemented(void) { dc_unimplemented("halt_unimplemented (an SH-4 instruction Ghidra cannot model)"); }
"""


# ---------------------------------------------------------------- reading the decompiled C
def in_type(name):
    """The type to give a register or flag the decompiler read but never declared."""
    n = name.split("_", 1)[1] if "_" in name else name
    if re.match(r"(fr|xf|fpul)\d*", n):
        return "float"
    if re.match(r"(dr|xd)\d*", n):
        return "double"
    return "undefined4"


def load_decomp(proj):
    dd = proj / "decomp"
    fj, gj = dd / "functions.json", dd / "globals.json"
    if not fj.is_file():
        raise BuildError("Decompile the game first.")
    if not gj.is_file():
        raise BuildError("NEEDS_GLOBALS")
    return json.loads(fj.read_text()), json.loads(gj.read_text()), dd


def split_function(text):
    """Return (signature, declaration lines, body lines after the declarations) or None."""
    lines = text.splitlines()
    try:
        open_i = next(i for i, l in enumerate(lines) if l.strip() == "{")
    except StopIteration:
        return None
    sig = " ".join(l.strip() for l in lines[:open_i] if l.strip() and not l.strip().startswith(("/*", "*", "//")))
    decls, i = [], open_i + 1
    while i < len(lines) and lines[i].strip():
        decls.append(lines[i]); i += 1
    return sig, lines[:open_i + 1], decls, lines[i:]


def prepare(proj, log=print):
    """Collect everything the source projects need from the decompiled C."""
    funcs, globs, dd = load_decomp(proj)
    names, units, failed_decomp = {}, [], []
    for f in funcs:
        if not IDENT.match(f["name"]) or f["name"] in names:
            continue
        text = (dd / f["file"]).read_text(errors="replace")
        parts = split_function(text) if f.get("sig") else None
        if not parts:
            failed_decomp.append(f)
            continue
        names[f["name"]] = f
        units.append((f, text, parts))
    fnames = set(names)
    # Ghidra sometimes types a function void although callers use its result (Windows CE import stubs,
    # "Ordinal_2001", always): give such functions a 32-bit result so the callers compile
    body_text = "\n".join("\n".join(u[2][3]) for u in units)
    as_value = set(re.findall(r"=\s*\(?\s*(?:\([^()]*\)\s*)?([A-Za-z_]\w*)\s*\(", body_text))
    as_value |= set(re.findall(r"\breturn\s+([A-Za-z_]\w*)\s*\(", body_text))
    for k, (f, text, (sig, head, decls, body)) in enumerate(units):
        n = f["name"]
        if n in as_value and re.match(r"^void\s+" + re.escape(n) + r"\s*\(", sig):
            sig = re.sub(r"^void\s+", "undefined4 ", sig, count=1)
            head = [re.sub(r"^void(\s+" + re.escape(n) + r"\s*\()", r"undefined4\1", l, count=1) for l in head]
            units[k] = (f, text, (sig, head, decls, body))
    gl = {}
    for g in globs:
        n = g["name"]
        if IDENT.match(n) and n not in fnames and n not in gl:
            gl[n] = g
    # Ghidra names a global it reads at another size than it gave it with a leading "_" (DAT_x -> _DAT_x):
    # declare those too, as 32-bit values (the usual access)
    for f, text, parts in units:
        for m in re.finditer(r"\b(_(?:DAT|UNK|PTR|BYTE|WORD|DWORD)_([0-9a-fA-F]{6,16}))\b", "\n".join(parts[3])):
            n = m.group(1)
            if n not in gl and n not in fnames:
                gl[n] = {"name": n, "addr": m.group(2), "type": "undefined4", "size": 4}
    # functions that are called but are not in the program (calls into the BIOS or to raw addresses)
    externals = set()
    for f, text, (sig, head, decls, body) in units:
        local = {m.group(1) for d in decls for m in re.finditer(r"([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*;", d)}
        for m in CALL.finditer("\n".join(body)):
            n = m.group(1)
            if n in KEYWORDS or n in fnames or n in gl or n in local or COMPAT_NAMES.match(n):
                continue
            if n.startswith(("in_", "unaff_", "extraout_")) or n in ("code", "pointer"):
                continue
            externals.add(n)
    # named data the decompiler printed without listing it among its globals
    named = re.compile(r"\b((?:PTR|DAT|LAB|s|u|switchdataD|BYTE|WORD|DWORD|FLOAT|DOUBLE)_\w*?[0-9a-f]{8})\b")
    for f, text, (sig, head, decls, body) in units:
        for m in named.finditer("\n".join(body)):
            n = m.group(1)
            if n not in gl and n not in fnames:
                t = "undefined *" if n.startswith("PTR_") else "char[1]" if n.startswith(("s_", "u_")) else "undefined4"
                gl[n] = {"name": n, "addr": n[-8:], "type": t, "size": 4}
    for f in failed_decomp:
        if IDENT.match(f["name"]) and f["name"] not in fnames:
            externals.add(f["name"])
    types_h = (dd / "types.h").read_text(errors="replace") if (dd / "types.h").is_file() else ""
    log("%d functions, %d globals, %d outside calls (BIOS or unknown code), %d the decompiler could not finish"
        % (len(units), len(gl), len(externals), len(failed_decomp)))
    return {"units": units, "globals": gl, "externals": sorted(externals), "types_h": types_h,
            "failed_decomp": failed_decomp}


def declare(gtype, name):
    m = re.match(r"^(.*?)\s*((?:\[\d+\])+)$", gtype)
    if m:
        return "%s %s%s" % (m.group(1), name, m.group(2))
    if gtype.strip() == "code":
        return None
    return "%s %s" % (gtype, name)


PROMOTED = re.compile(r"\b(char|short|ushort|uchar|byte|sbyte|bool|float|word|undefined1|undefined2|undefined|wchar16)\b(?!\s*\*)")


def loose_prototype(sig, lang):
    """In C, declare a function without its parameter list when that is allowed, because Ghidra
    often disagrees with itself about how many arguments a function takes."""
    if lang != "c":
        return sig
    m = re.match(r"^(.*?\b[A-Za-z_]\w*)\s*\((.*)\)$", sig)
    if not m or PROMOTED.search(m.group(2)) or "..." in m.group(2):
        return sig
    return m.group(1) + "()"


def own_types(types_h):
    """The program's own types from Ghidra's types.h, without the basic typedefs ghidra.h already has."""
    out = []
    for line in types_h.splitlines():
        if re.match(r"^typedef\s+(unsigned|signed)?\s*(char|short|int|long|long long|float|double)\b[^;{]*\s+\w+;\s*$",
                    line.strip()):
            continue
        out.append(line)
    # Ghidra's DataTypeWriter can write the same struct/union/enum body twice (seen with the PE header types
    # of Windows CE programs): keep the first one
    kept, seen, skip = [], set(), False
    for line in out:
        m = re.match(r"^(struct|union|enum)\s+(\w+)\s*\{", line)
        if m and not skip:
            key = (m.group(1), m.group(2))
            if key in seen:
                skip = True
                continue
            seen.add(key)
        if skip:
            if re.match(r"^\}.*;\s*$", line):
                skip = False
            continue
        kept.append(line)
    text = "\n".join(kept).strip()
    return text + "\n" if text else ""


def fix_function(f, text, parts):
    """The function's C with declarations added for registers and flags it reads but never declares."""
    sig, head, decls, body = parts
    declared = {m.group(1) for d in decls for m in re.finditer(r"([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*;", d)}
    used = []
    for m in INOUT.finditer("\n".join(body) + "\n" + "\n".join(decls)):
        n = m.group(1)
        if n not in declared and n not in used and n not in sig:
            used.append(n)
    extra = ["  %s %s = 0;" % (in_type(n), n) for n in used]
    return "\n".join(head + extra + decls + body) + "\n"


# ---------------------------------------------------------------- source projects
def write(p, text):
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(text)


def write_project(proj, lang, info, log=print, folder=None):
    """export/c or export/cpp: include/ghidra.h, include/game.h, src/*.c(pp), build files.
    lang "c-strict" is C with full prototypes, which c2rust needs."""
    strict = lang == "c-strict"
    lang = "c" if strict else lang
    ext = "c" if lang == "c" else "cpp"
    root = proj / "export" / (folder or lang)
    shutil.rmtree(root, ignore_errors=True)
    inc, src = root / "include", root / "src"
    write(inc / "ghidra.h", compat_header())
    H = ["/* %s: every function, global and outside call of the game's program. */" % proj.name,
         "#pragma once", '#include "ghidra.h"', "", own_types(info["types_h"]),
         "/* globals: the names are their Dreamcast addresses */"]
    G = ['#include "game.h"', "/* storage for the game's globals (on the Dreamcast these live at fixed addresses) */"]
    for n, g in sorted(info["globals"].items()):
        d = declare(g["type"], n)
        if d:
            H.append("extern %s;" % d)
            G.append("%s;" % d)
    H += ["", "/* calls outside the program: BIOS calls, or code Ghidra could not decompile */"]
    for n in info["externals"]:
        H.append("DC_C uint %s(DC_ANYARGS);" % n)
    H += ["", "/* the game's functions */"]
    for f, text, parts in info["units"]:
        H.append("%s;" % loose_prototype(parts[0].rstrip(";"), "c-strict" if strict else lang))
    write(inc / "game.h", "\n".join(H) + "\n")
    write(src / ("globals." + ext), "\n".join(G) + "\n")
    S = ['#include "game.h"', "/* stand-ins for code outside the program */"]
    for n in info["externals"]:
        S.append('DC_C uint %s(DC_ANYARGS) { dc_unimplemented("%s"); return 0; }' % (n, n))
    write(src / ("outside_calls." + ext), "\n".join(S) + "\n")
    write(src / ("dc_runtime." + ext), RUNTIME_C)
    for f, text, parts in info["units"]:
        write(src / "fn" / ("fn_%s.%s" % (f["addr"], ext)),
              '#include "game.h"\n/* %s, at 0x%s on the Dreamcast */\n%s' % (f["name"], f["addr"], fix_function(f, text, parts)))
    flags = C_FLAGS if lang == "c" else CXX_FLAGS
    write(root / "CMakeLists.txt",
          "cmake_minimum_required(VERSION 3.16)\nproject(game %s)\n"
          "file(GLOB_RECURSE SOURCES src/*.%s)\nadd_library(game SHARED ${SOURCES})\n"
          "target_include_directories(game PRIVATE include)\ntarget_compile_options(game PRIVATE %s)\n"
          % ("C" if lang == "c" else "CXX", ext, " ".join(flags)))
    cc = "clang"
    write(root / "compile_commands.json", json.dumps([
        {"directory": str(root), "file": str(p),
         "arguments": [cc] + CLANG_FLAGS + ["-I", str(inc), "-c", str(p)]}
        for p in sorted(src.rglob("*.c"))], indent=1) if lang == "c" else "[]\n")
    write(root / "README.txt",
          "%s, decompiled by Ghidra and exported by Dreamcast Studio.\n\n"
          "src/fn/<address>.%s  one file per function, named by its Dreamcast address\n"
          "include/game.h       every global, outside call and function of the program\n"
          "include/ghidra.h     the types and operations Ghidra's C uses\n\n"
          "This compiles for a PC but is not a working game: the code still talks to Dreamcast\n"
          "hardware (PowerVR graphics, AICA sound, GD-ROM, Maple controllers) that a PC does not have.\n"
          "Build with cmake, or with the Build buttons in Dreamcast Studio.\n" % (proj.name, ext))
    log("Wrote %s (%d files)" % (root, sum(1 for _ in src.rglob("*.%s" % ext))))
    return root


def export_c(proj, log=print):
    return write_project(proj, "c", prepare(proj, log), log)


def to_cpp(proj, log=print):
    root = write_project(proj, "cpp", prepare(proj, log), log)
    return root


# ---------------------------------------------------------------- building
def compile_all(root, lang, target, out, log, progress=None):
    """Compile every file; files that fail are replaced by a stand-in so the library still links."""
    ext = "c" if lang == "c" else "cpp"
    if (lang, target) not in TOOLS:
        raise BuildError("Building for Linux needs a Linux computer (or WSL); this one can build for Windows.")
    tool = TOOLS[(lang, target)]
    if not shutil.which(tool):
        raise BuildError("%s is not installed" % tool)
    flags = (C_FLAGS if lang == "c" else CXX_FLAGS) + (["-fPIC"] if target == "linux" else [])
    obj = out / "obj"
    shutil.rmtree(out, ignore_errors=True)
    obj.mkdir(parents=True)
    srcs = sorted((root / "src").rglob("*." + ext))
    failed, done = {}, [0]

    def cc(p):
        o = obj / (p.stem + ".o")
        r = subprocess.run([tool] + flags + ["-I", str(root / "include"), "-c", str(p), "-o", str(o)],
                           capture_output=True, text=True, env=host_env())
        done[0] += 1
        if progress:
            progress(done[0], len(srcs))
        if r.returncode != 0:
            errs = [l for l in r.stderr.splitlines() if "error" in l]
            failed[p] = errs[0].split("error:", 1)[-1].strip() if errs else r.stderr.strip()[:200]
    log("Compiling %d %s files with %s …" % (len(srcs), "C" if lang == "c" else "C++", tool))
    with ThreadPoolExecutor(JOBS) as ex:
        list(ex.map(cc, srcs))
    if any(p.parent.name != "fn" for p in failed):
        bad = [p.name for p in failed if p.parent.name != "fn"]
        raise BuildError("The support files did not compile (%s): %s" % (", ".join(bad), list(failed.values())[0]))
    # stand-ins for the functions that did not compile
    sigs = {}
    for line in (root / "include" / "game.h").read_text().splitlines():
        m = re.match(r"^(.*\b(FUN_\w+|[A-Za-z_]\w*)\s*\(.*\));$", line)
        if m and "DC_ANYARGS" not in line:
            sigs[m.group(2)] = m.group(1)
    stub = ['#include "game.h"', "/* functions that did not compile: they report themselves when called */"]
    for p in failed:
        head = (p.read_text(errors="replace").splitlines()[1:2] or [""])[0]
        name = re.search(r"/\* (\S+),", head)
        name = name.group(1) if name else p.stem
        if name in sigs:
            stub.append('%s { dc_unimplemented("%s (did not compile)"); }' % (sigs[name], name))
    sf = out / ("failed_functions." + ext)
    sf.write_text("\n".join(stub) + "\n")
    r = subprocess.run([tool] + flags + ["-I", str(root / "include"), "-c", str(sf), "-o", str(obj / "failed_functions.o")],
                       capture_output=True, text=True, env=host_env())
    if r.returncode != 0:
        raise BuildError("The stand-ins for failed functions did not compile: " + r.stderr[-400:])
    ok = len(srcs) - len(failed)
    fn_total = sum(1 for p in srcs if p.parent.name == "fn")
    fn_ok = fn_total - len(failed)
    rep = ["%s build for %s" % ("C" if lang == "c" else "C++", target),
           "%d of %d functions compiled (%.0f%%)" % (fn_ok, fn_total, 100.0 * fn_ok / max(1, fn_total)), "",
           "Functions that did not compile (each is replaced by a stand-in that reports itself):"]
    rep += ["  %s: %s" % (p.stem, e) for p, e in sorted(failed.items())]
    (out / "report.txt").write_text("\n".join(rep) + "\n")
    log("%d of %d functions compiled; %d replaced by stand-ins" % (fn_ok, fn_total, len(failed)))
    return sorted(obj.glob("*.o")), fn_ok, fn_total


def link(objs, lang, target, out, log):
    tool = TOOLS[(lang, target)]
    rsp = out / "objects.rsp"
    rsp.write_text("\n".join('"%s"' % o for o in objs))
    if target == "linux":
        subprocess.run([shutil.which("ar") or "ar", "rcs", str(out / "libgame.a"), "@" + str(rsp)], check=True, env=host_env())
        r = subprocess.run([tool, "-shared", "-o", str(out / "libgame.so"), "@" + str(rsp)], capture_output=True, text=True, env=host_env())
        made = ["libgame.so", "libgame.a"]
    else:
        r = subprocess.run([tool, "-shared", "-o", str(out / "game.dll"), "@" + str(rsp),
                            "-Wl,--out-implib," + str(out / "libgame.dll.a"), "-static-libgcc"]
                           + (["-static-libstdc++"] if lang == "cpp" else []), capture_output=True, text=True, env=host_env())
        made = ["game.dll", "libgame.dll.a"]
    if r.returncode != 0:
        raise BuildError("Linking failed: " + r.stderr[-800:])
    shutil.rmtree(out / "obj", ignore_errors=True)
    rsp.unlink()
    for m in made:
        log("Built %s (%.1f MB)" % (out / m, (out / m).stat().st_size / 1e6))
    return [out / m for m in made]


def export_stale(proj, root):
    """True when an export is older than the decompile it was made from, or than this generator."""
    gh = root / "include" / "game.h"
    if not gh.is_file():
        return False
    src = [proj / "decomp" / "functions.json", Path(__file__)]
    newest = max((p.stat().st_mtime for p in src if p.is_file()), default=0)
    return gh.stat().st_mtime < newest


def build(proj, lang, target, log=print, progress=None):
    out = proj / "build" / ("%s-%s" % (lang, target))
    if lang == "rust":
        return build_rust(proj, target, out, log, progress)
    root = proj / "export" / lang
    if root.is_dir() and export_stale(proj, root):
        # made from an older decompile or by an older studio: write it again (the old one is kept, in case
        # functions were fixed by hand in it)
        prev = proj / "export" / (lang + "-previous")
        shutil.rmtree(prev, ignore_errors=True)
        root.rename(prev)
        log("The %s export is older than the decompiled code or this studio: writing it again "
            "(the old one is in %s)" % (lang.upper(), prev))
    if not (root / "include" / "game.h").is_file():
        root = export_c(proj, log) if lang == "c" else to_cpp(proj, log)
    objs, ok, total = compile_all(root, lang, target, out, log, progress)
    made = link(objs, lang, target, out, log)
    log("Report: %s" % (out / "report.txt"))
    return {"files": [str(m) for m in made], "ok": ok, "total": total, "out": str(out)}


# ---------------------------------------------------------------- Rust
def have_c2rust():
    return Path(C2RUST).is_file() or bool(shutil.which("c2rust"))


def to_rust(proj, log=print, progress=None):
    if not have_c2rust():
        raise BuildError("c2rust is not installed, so C cannot be translated to Rust yet.")
    croot = write_project(proj, "c-strict", prepare(proj, log), log, folder="c-for-rust")
    # c2rust translates what clang can read; leave out files clang rejects
    srcs = sorted((croot / "src").rglob("*.c"))
    bad, done = {}, [0]

    def check(p):
        r = subprocess.run(["clang"] + CLANG_FLAGS + ["-Werror=incompatible-pointer-types", "-fsyntax-only",
                            "-I", str(croot / "include"), str(p)], capture_output=True, text=True, env=host_env())
        done[0] += 1
        if progress:
            progress(done[0], len(srcs))
        if r.returncode != 0:
            errs = [l for l in r.stderr.splitlines() if "error" in l]
            bad[p] = errs[0].split("error:", 1)[-1].strip() if errs else "clang could not read it"
    log("Checking %d files with clang …" % len(srcs))
    with ThreadPoolExecutor(JOBS) as ex:
        list(ex.map(check, srcs))
    good = [p for p in srcs if p not in bad]

    def commands(files, path):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps([{"directory": str(croot), "file": str(p),
                                     "arguments": ["clang"] + CLANG_FLAGS + ["-I", str(croot / "include"), "-c", str(p)]}
                                    for p in files], indent=1))
        return path
    rroot = proj / "export" / "rust"
    tmp = proj / "export" / ".c2rust-check"
    (proj / "logs").mkdir(exist_ok=True)

    def transpile(files, out, cc_name):
        shutil.rmtree(out, ignore_errors=True)
        out.parent.mkdir(parents=True, exist_ok=True)
        cc = commands(files, croot / ".cc" / cc_name / "compile_commands.json")
        return subprocess.run([C2RUST, "transpile", str(cc), "--emit-build-files", "-o", str(out)],
                              capture_output=True, text=True, env=host_env())
    log("Translating %d files to Rust with c2rust (%d left out because clang could not read them) …"
        % (len(good), len(bad)))
    r = transpile(good, rroot, "all")
    if r.returncode != 0:
        # find the files c2rust cannot translate, one at a time, and leave them out
        log("c2rust stopped on a file it cannot translate; checking each file on its own …")
        done[0] = 0

        def one(p):
            rr = transpile([p], tmp / p.stem, p.stem)
            shutil.rmtree(croot / ".cc" / p.stem, ignore_errors=True)
            shutil.rmtree(tmp / p.stem, ignore_errors=True)
            done[0] += 1
            if progress:
                progress(done[0], len(good))
            if rr.returncode != 0:
                lines = [l for l in rr.stderr.splitlines() if "panicked" in l or "error" in l.lower()]
                nxt = rr.stderr.split("panicked", 1)[-1].splitlines()[1:2] if "panicked" in rr.stderr else []
                bad[p] = "c2rust: " + ((nxt[0].strip() if nxt else "") or (lines[0] if lines else "failed"))
        with ThreadPoolExecutor(JOBS) as ex:
            list(ex.map(one, good))
        shutil.rmtree(tmp, ignore_errors=True)
        good = [p for p in good if p not in bad]
        log("%d more files left out; translating the other %d …" % (sum(1 for v in bad.values() if v.startswith("c2rust")), len(good)))
        r = transpile(good, rroot, "all")
    (proj / "logs" / "c2rust.log").write_text(r.stdout + r.stderr)
    if r.returncode != 0 or not (rroot / "Cargo.toml").is_file():
        raise BuildError("c2rust failed; see %s\n%s" % (proj / "logs" / "c2rust.log", r.stderr[-600:]))
    ct = rroot / "Cargo.toml"
    ct.write_text(ct.read_text().replace('name = "rust"', 'name = "game"'))
    rep = ["C to Rust: %d of %d files translated" % (len(good), len(srcs)), "",
           "Left out because clang could not read them:"] + ["  %s: %s" % (p.stem, e) for p, e in sorted(bad.items())]
    (rroot / "TRANSLATION_REPORT.txt").write_text("\n".join(rep) + "\n")
    nrs = sum(1 for _ in rroot.rglob("*.rs"))
    log("Wrote %s (%d Rust files)" % (rroot, nrs))
    return rroot


def build_rust(proj, target, out, log, progress=None):
    rroot = proj / "export" / "rust"
    if not (rroot / "Cargo.toml").is_file():
        to_rust(proj, log)
    out.mkdir(parents=True, exist_ok=True)
    if WINDOWS and target == "linux":
        raise BuildError("Building for Linux needs a Linux computer (or WSL); this one can build for Windows.")
    tgt = RUST_TARGET[target]
    env = host_env(CARGO_TARGET_DIR=str(out / "cargo"), RUSTFLAGS="-A warnings")
    lib = rroot / "lib.rs"
    left_out = {}
    for attempt in range(40):
        log("cargo build --release --target %s …" % tgt)
        r = subprocess.run([CARGO, "build", "--release", "--target", tgt], cwd=rroot, env=env,
                           capture_output=True, text=True)
        (out / "cargo.log").write_text(r.stdout + r.stderr)
        if r.returncode == 0:
            break
        # set aside the translated functions that rustc rejects, then try again
        bad = {}
        blocks = re.split(r"\n(?=error)", r.stderr)
        for b in blocks:
            if not b.startswith("error"):
                continue
            m = re.search(r"--> (?:\./)?src/fn/(fn_\w+)\.rs", b)
            if m:
                bad.setdefault(m.group(1), b.splitlines()[0])
        if not bad:
            errs = [l for l in r.stderr.splitlines() if l.startswith("error")]
            raise BuildError("The Rust build failed; see %s\n%s" % (out / "cargo.log", "\n".join(errs[:5])))
        text = lib.read_text()
        for name, err in bad.items():
            text = re.sub(r"(?m)^(\s*)pub mod %s;" % name, r"\1// left out, did not compile: pub mod %s;" % name, text)
            left_out[name] = err
        lib.write_text(text)
        log("  %d translated functions did not compile as Rust; left out, trying again" % len(bad))
    else:
        raise BuildError("The Rust build still fails after setting aside %d functions" % len(left_out))
    text = lib.read_text()
    total = len(re.findall(r"pub mod fn_\w+;", text))
    for name in re.findall(r"// left out, did not compile: pub mod (fn_\w+);", text):
        left_out.setdefault(name, "set aside by an earlier build (see that build's report)")
    rep = ["Rust build for %s" % target,
           "%d of %d translated functions compiled" % (total - len(left_out), total), "",
           "Left out because they did not compile as Rust:"] + ["  %s: %s" % kv for kv in sorted(left_out.items())]
    (out / "report.txt").write_text("\n".join(rep) + "\n")
    log("%d of %d translated functions compiled as Rust" % (total - len(left_out), total))
    made = []
    for f in (out / "cargo" / tgt / "release").iterdir():
        if f.is_file() and f.suffix in (".so", ".a", ".dll", ".rlib", ".lib", ""):
            if f.suffix or os.access(f, os.X_OK):
                shutil.copy2(f, out / f.name)
                made.append(out / f.name)
                log("Built %s (%.1f MB)" % (out / f.name, f.stat().st_size / 1e6))
    return {"files": [str(m) for m in made], "out": str(out)}


def main():
    a = sys.argv[1:]
    if len(a) < 2:
        sys.exit(__doc__)
    proj = Path(a[0]).resolve()
    try:
        if a[1] == "export-c":
            export_c(proj)
        elif a[1] == "to-cpp":
            to_cpp(proj)
        elif a[1] == "to-rust":
            to_rust(proj)
        elif a[1] == "build" and len(a) == 4:
            print(json.dumps(build(proj, a[2], a[3]), indent=1))
        else:
            sys.exit(__doc__)
    except BuildError as e:
        sys.exit("error: %s" % e)


if __name__ == "__main__":
    main()
