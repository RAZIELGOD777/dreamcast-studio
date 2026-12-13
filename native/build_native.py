"""Build and run a game's native M1 executable (headless boot).

usage: python3 native/build_native.py <project dir> [--run SECONDS] [--no-disc] [--cc gcc]

Writes everything under <project>/native/m1/ (never committed: Projects/ is ignored):
  ip.bin, 1st_read.bin   the boot files, loaded at 8C008000 / 8C010000
  disc.img, toc.txt      the high-density area as flat 2048-byte sectors (sparse), and the tracks
  trackNN.raw            each high-density audio track, raw CD audio (for the game's CD music)
  gen/                   translated C (sh4c.py)
  game_m1                the executable;  m1_report.txt after a run
  ../game                a launcher the studio's Play button uses (window, sound, no time limit)
Code the run had to interpret is written to m1_misses.txt and merged into
<project>/native/extra_entries.txt, so the next build translates it too.
"""
import argparse
import concurrent.futures as cf
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import dcdisc  # noqa: E402
import dc_build  # noqa: E402

# Inside the studio's AppImage this script runs on the bundled Python; the compiler, Ghidra, flac and the
# game itself get the system's own environment (without the AppImage's Python and library paths).
HOST = dc_build.host_env()

HD = 45000


def export_disc(disc_path, out):
    d = dcdisc.Disc(disc_path)
    img = out / "disc.img"
    toc = out / "toc.txt"
    stamp = out / "disc.src"
    src = "%s %d" % (disc_path, os.path.getsize(disc_path))
    with open(toc, "w") as f:
        for t in d.tracks:
            f.write("%d %d %d %s\n" % (t.number, t.lba, t.sectors, t.kind))
    # audio tracks in the high-density area, for CD audio playback: raw 2352-byte sectors, little-endian
    for t in d.tracks:
        raw = out / ("track%02d.raw" % t.number)
        if t.kind != "audio" or t.lba < HD or (raw.exists() and stamp.exists() and stamp.read_text() == src
                                                and raw.stat().st_size == t.sectors * 2352):
            continue
        with open(raw, "wb") as f:
            for at in range(0, t.sectors, 1024):
                f.write(t.read_audio(at, min(1024, t.sectors - at)))
        print("  %s: CD audio track, %d sectors" % (raw.name, t.sectors))
    if img.exists() and stamp.exists() and stamp.read_text() == src:
        return
    t0 = time.time()
    with open(img, "wb") as f:
        for t in d.tracks:
            if t.kind != "data" or t.lba < HD:
                continue
            f.seek((t.lba - HD) * 2048)
            done = 0
            while done < t.sectors:
                n = min(4096, t.sectors - done)
                f.write(d.read(t.lba + done, n * 2048))
                done += n
                if done % 65536 < 4096 or done == t.sectors:
                    print("\r  disc.img: track %d, %d/%d sectors" % (t.number, done, t.sectors), end="", flush=True)
    print("\r  disc.img written in %.0f s%s" % (time.time() - t0, " " * 30))
    ip = d.read(min(t.lba for t in d.tracks if t.lba >= HD and t.kind == "data"), 0x8000)
    (out / "ip.bin").write_bytes(ip)
    stamp.write_text(src)


def decompile_program(proj, meta, snap, log=print):
    """The game jumped into a program this build lacks: RAM was saved to snap. Find that program among the disc's
    .BIN files (most bytes in common), copy it to native/progs/<NAME>/ and export its C with Ghidra, as the studio
    does for the boot program. Returns the program's name, or None."""
    import dc_studio
    ram = snap.read_bytes()[:0x10000]
    disc = dcdisc.Disc(meta["disc"])
    best, best_score = None, 0.0
    for name, (lba, size) in disc.files().items():
        if not name.upper().endswith(".BIN") or size < 4096:
            continue
        data = disc.read_file(name)[:len(ram)]
        n = min(len(data), len(ram))
        score = sum(1 for a, b in zip(data[:n], ram[:n]) if a == b) / max(n, 1)
        if score > best_score:
            best, best_score = (name, data), score
    if not best or best_score < 0.8:
        log("  the loaded program matches no .BIN on the disc (best %.0f%%)" % (best_score * 100))
        return None
    name = Path(best[0]).name
    d = proj / "native" / "progs" / Path(name).stem
    d.mkdir(parents=True, exist_ok=True)
    (d / name).write_bytes(disc.read_file(best[0]))
    log("  the game loads %s (%.0f%% of its bytes match RAM): decompiling it with Ghidra …" % (best[0], best_score * 100))
    shutil.rmtree(d / "decomp", ignore_errors=True)
    (d / "ghidra").mkdir(exist_ok=True)
    cmd = [str(dc_studio.HEADLESS), str(d / "ghidra"), "game", "-import", str(d / name), "-overwrite",
           "-loader", "BinaryLoader", "-loader-baseAddr", hex(dc_studio.LOAD_ADDR), "-processor", dc_studio.LANGUAGE,
           "-scriptPath", str(dc_studio.SCRIPTS), "-postScript", "DcExportDecomp.java", str(d / "decomp")]
    t0 = time.time()
    with open(d / "ghidra.log", "w") as f:
        r = subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT, env=HOST)
    if r.returncode or not (d / "decomp" / "functions.json").exists():
        log("  Ghidra failed on %s (log: %s)" % (name, d / "ghidra.log"))
        return None
    log("  %s decompiled in %.0f s" % (name, time.time() - t0))
    return name


def sdl2_flags():
    """compile and link flags for SDL2 (the game window), or empty lists without it"""
    try:
        c = subprocess.run(["pkg-config", "--cflags", "sdl2"], capture_output=True, text=True, env=HOST)
        l = subprocess.run(["pkg-config", "--libs", "sdl2"], capture_output=True, text=True, env=HOST)
    except FileNotFoundError:
        return [], []
    if c.returncode or l.returncode:
        return [], []
    return ["-DHAVE_SDL"] + c.stdout.split(), l.stdout.split()


FAST = {"render", "display"}          # per-pixel code: built with -O2


def compile_all(srcs, objdir, cc, incs, extra=()):
    flags = ["-O1", "-ffp-contract=off", "-fno-strict-aliasing", "-fwrapv", "-w", "-g0", "-U_FORTIFY_SOURCE"] + ["-I" + str(i) for i in incs] + list(extra)
    objdir.mkdir(parents=True, exist_ok=True)

    def one(src):
        obj = objdir / (src.parent.name + "_" + src.stem + ".o")
        if obj.exists() and obj.stat().st_mtime > src.stat().st_mtime and \
                all(obj.stat().st_mtime > h.stat().st_mtime for i in incs for h in Path(i).glob("*.h")):
            return obj, None
        f = ["-O2" if x == "-O1" and src.stem in FAST and src.parent.name == "runtime" else x for x in flags]
        r = subprocess.run([cc] + f + ["-c", str(src), "-o", str(obj)], capture_output=True, text=True, env=HOST)
        return obj, (r.stderr if r.returncode else None)

    objs = []
    with cf.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
        for obj, err in ex.map(one, srcs):
            if err:
                sys.exit("compile failed:\n" + err[-4000:])
            objs.append(obj)
    return objs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("project")
    ap.add_argument("--run", type=int, default=0, help="run the boot for this many seconds")
    ap.add_argument("--no-disc", action="store_true", help="skip writing disc.img")
    ap.add_argument("--trace", action="store_true", help="every call through the runtime (for M1_TREE; slower)")
    ap.add_argument("--cc", default=os.environ.get("CC", "gcc"))
    ap.add_argument("--discover", type=int, default=0, metavar="SECONDS",
                    help="run the game headless this long; when it loads a program the build lacks, decompile that "
                         "program and build again (up to 6 times)")
    args = ap.parse_args()

    proj = Path(args.project).resolve()
    meta = json.loads((proj / "project.json").read_text())
    out = proj / "native" / "m1"
    out.mkdir(parents=True, exist_ok=True)
    print("== %s: native M1 build" % meta.get("title", proj.name))

    # a program the game loaded in an earlier run (in the window, say) that this build lacks: decompile it now
    snap = out / "snap_unknown.bin"
    exe_old = out / "game_m1"
    if snap.exists() and (not exe_old.exists() or snap.stat().st_mtime > exe_old.stat().st_mtime):
        decompile_program(proj, meta, snap)
        snap.unlink()
    boot = proj / "boot" / meta.get("boot", "1ST_READ.BIN")
    shutil.copyfile(boot, out / "1st_read.bin")
    # a Windows CE game: the runtime runs its .EXE (the program the studio decompiled), not the kernel it boots
    wce = None
    if boot.name.upper() == "0WINCEOS.BIN":
        exe_name = meta.get("game_exe")
        if not exe_name or not (proj / "boot" / exe_name).is_file():
            sys.exit("This is a Windows CE game: decompile it in the studio first (that finds its .EXE)")
        sys.path.insert(0, str(HERE))
        import wince
        wce = wince.prepare(proj / "boot" / exe_name, boot, out)
        print("  Windows CE program %s: base %08x, entry %08x, %d imports"
              % (exe_name, wce.base, wce.entry, len(wce.imports())))
    elif (out / "wince.txt").exists():
        (out / "wince.txt").unlink()
    if not args.no_disc:
        export_disc(meta["disc"], out)

    # the programs: the boot program, plus any it loads over itself later (native/progs/<NAME>/<NAME>.BIN with
    # its Ghidra export in native/progs/<NAME>/decomp); a loader's patches come back from the run as snap_<NAME>
    progs = [{"name": boot.name.upper(), "file": boot, "functions": proj / "decomp" / "functions.json",
              "extra": proj / "native" / "extra_entries.txt", "hooks": proj / "native" / "hooks.txt"}]
    if wce:
        progs[0].update(name=meta["game_exe"].upper(), file=out / "exe.bin", base=wce.base)
    for d in ([] if wce else sorted((proj / "native" / "progs").glob("*"))):
        bins = [b for b in d.glob("*.BIN") if b.is_file()] if d.is_dir() else []
        if bins and (d / "decomp" / "functions.json").exists():
            progs.append({"name": bins[0].name.upper(), "file": bins[0], "functions": d / "decomp" / "functions.json",
                          "extra": d / "extra_entries.txt", "hooks": d / "hooks.txt"})
    by_name = {p["name"]: p for p in progs}

    misses = out / "m1_misses.txt"
    if misses.exists():
        found = {}
        for line in misses.read_text().splitlines():
            parts = line.split()
            name, addr = (parts[0].upper(), parts[1]) if len(parts) == 2 else (progs[0]["name"], parts[0] if parts else "")
            if addr and name in by_name:
                found.setdefault(name, []).append(addr)
        for name, addrs in found.items():
            extra = by_name[name]["extra"]
            known = set(extra.read_text().split()) if extra.exists() else set()
            new = [a for a in addrs if a not in known]
            if new:
                with open(extra, "a") as f:
                    f.write("\n".join(new) + "\n")
                print("  %s: %d entry points found by the last run added to %s" % (name, len(new), extra.name))

    gen = out / "gen"
    if gen.exists():
        shutil.rmtree(gen)
    gen.mkdir()
    t0 = time.time()
    table = ['#include "rt.h"']
    rows = []
    for i, p in enumerate(progs):
        tag = "p%d" % i
        snap = out / ("snap_" + p["name"])
        image = snap if snap.exists() else p["file"]
        data = image.read_bytes()
        (out / ("prog_%s.bin" % tag)).write_bytes(data)
        base = p.get("base", 0x8C010000)
        cmd = [sys.executable, "-I", str(HERE / "sh4c.py"), str(image), str(p["functions"]), str(gen / tag),
               "--tag", tag, "--extra", str(p["extra"]), "--hooks", str(p["hooks"]), "--base", "0x%08x" % base]
        if i == 0:
            cmd += ["--interp", str(gen)]
        if args.trace:
            cmd += ["--trace"]
        print("  translating %s%s" % (p["name"], " (as patched by its loader)" if image == snap else ""))
        if subprocess.run(cmd, text=True).returncode:
            sys.exit("translation failed")
        words = [int.from_bytes(data[k:k + 4], "little") for k in range(0, 1024, 4)]
        table.append("extern const FnEntry g_fns_%s[]; extern const unsigned g_nfns_%s;" % (tag, tag))
        table.append("static const uint32_t head_%s[256] = {%s};" % (tag, ",".join("0x%08xu" % w for w in words)))
        rows.append('  {"%s", "prog_%s.bin", 0x%08xu, %du, head_%s, g_fns_%s, &g_nfns_%s},'
                    % (p["name"], tag, base, len(data), tag, tag, tag))
    table += ["const Program g_progs[] = {"] + rows + ["};", "const unsigned g_nprogs = %d;" % len(progs)]
    (gen / "programs.c").write_text("\n".join(table) + "\n")
    print("  translated %d program(s) in %.1f s" % (len(progs), time.time() - t0))

    t0 = time.time()
    rt = HERE / "runtime"
    srcs = sorted(gen.glob("**/*.c")) + sorted(rt.glob("*.c"))
    sdl_c, sdl_l = sdl2_flags()
    if not sdl_c:
        print("  (no SDL2 found: building without the game window)")
    objs = compile_all(srcs, out / "obj", args.cc, [rt], sdl_c)
    exe = out / "game_m1"
    r = subprocess.run([args.cc, "-o", str(exe)] + [str(o) for o in objs] + ["-lm"] + sdl_l, capture_output=True,
                       text=True, env=HOST)
    if r.returncode:
        sys.exit("link failed:\n" + r.stderr[-4000:])
    print("  compiled and linked in %.1f s -> %s" % (time.time() - t0, exe))
    if sdl_c and os.name != "nt":
        # native/game: what the studio's Play button launches (with the disc path, which the build has already)
        game = proj / "native" / "game"
        game.write_text('#!/bin/sh\n# Dreamcast Studio: play the native build in a window, no time limit\n'
                        'cd "$(dirname "$0")/m1" && M1_WINDOW=1 exec ./game_m1 . 0\n')
        game.chmod(0o755)
        print("  Play launcher -> %s" % game)

    if args.discover:
        rnd = int(os.environ.get("DCS_DISCOVER_ROUND", "0"))
        snap = out / "snap_unknown.bin"
        if snap.exists():
            snap.unlink()
        print("  checking for programs the game loads (running it headless for up to %d s) …" % args.discover)
        # Start every 5 s, as a player skipping intros would: many games load their main program after the intro
        presses = ",".join("start@%d:6" % f for f in range(600, args.discover * 120, 300))
        env = dict(HOST, M1_STALL="0", M1_PRESS=presses, M1_VMU="off")
        env.pop("M1_WINDOW", None)
        subprocess.run([str(exe), str(out), str(args.discover)], env=env, cwd=out,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if snap.exists() and rnd < 6:
            if decompile_program(proj, meta, snap):
                print("  building again with it …")
                env = dict(os.environ, DCS_DISCOVER_ROUND=str(rnd + 1))
                argv = [a for a in sys.argv[1:] if a != "--no-disc"] + ["--no-disc"]
                sys.stdout.flush()
                os.execve(sys.executable, [sys.executable, "-u", str(Path(__file__).resolve())] + argv, env)
        elif snap.exists():
            print("  still loading programs after 6 rounds; stopping here")
        else:
            print("  no untranslated programs were loaded")

    if args.run:
        print("  running the boot for up to %d s ..." % args.run)
        subprocess.run([str(exe), str(out), str(args.run)], env=HOST)
        rep = out / "m1_report.txt"
        if rep.exists():
            print("  report: %s" % rep)


if __name__ == "__main__":
    main()
