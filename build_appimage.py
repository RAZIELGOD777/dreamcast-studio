#!/usr/bin/env python3
"""Build Dreamcast-Studio-x86_64.AppImage: Python, PySide6 (Qt Widgets), the studio and its Ghidra script.

usage: python3 -I build_appimage.py [output folder, default ~/AppImages]

Ghidra itself is not bundled (it is ~1 GB and needs Java); the studio uses /opt/ghidra.
"""
import os
import shutil
import subprocess
import sys
import sysconfig
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(Path.home() / ".local/share/appimage-maker"))
import appimage_maker as am  # noqa: E402  (library bundling + AppImage runtime)

PYVER = "%d.%d" % sys.version_info[:2]
STDLIB = Path(sysconfig.get_paths()["stdlib"])
SITE = Path(sysconfig.get_paths()["purelib"])
QT_PLUGINS = Path("/usr/lib/qt6/plugins")
QT_MODULES = ["QtCore", "QtGui", "QtWidgets", "QtDBus"]
PLUGIN_DIRS = ["platforms", "platformthemes", "platforminputcontexts", "imageformats", "iconengines",
               "xcbglintegrations", "wayland-shell-integration", "wayland-graphics-integration-client",
               "wayland-decoration-client", "egldeviceintegrations"]
SKIP_STDLIB = {"test", "idlelib", "tkinter", "turtledemo", "ensurepip", "lib2to3", "site-packages",
               "__pycache__", "pydoc_data", "unittest"}
APP_FILES = ["dc_studio.py", "dcdisc.py", "dc_build.py"]

APPRUN = """#!/bin/sh
HERE="$(dirname "$(readlink -f "$0")")"
export PYTHONHOME="$HERE/usr"
export PYTHONPATH="$HERE/usr/lib/python%(v)s/site-packages"
export PYTHONDONTWRITEBYTECODE=1
export DC_ORIG_LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}"
export LD_LIBRARY_PATH="$HERE/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export QT_PLUGIN_PATH="$HERE/usr/plugins"
export QT_QPA_PLATFORM_PLUGIN_PATH="$HERE/usr/plugins/platforms"
exec "$HERE/usr/bin/python3" "$HERE/usr/share/dreamcast-studio/dc_studio.py" "$@"
""" % {"v": PYVER}

ICON = """<svg xmlns="http://www.w3.org/2000/svg" width="256" height="256" viewBox="0 0 256 256">
<defs><linearGradient id="g" x1="0" y1="0" x2="1" y2="1"><stop offset="0" stop-color="#ff6d00"/>
<stop offset="1" stop-color="#d81b60"/></linearGradient></defs>
<rect width="256" height="256" rx="56" fill="#121a33"/>
<path d="M128 44a84 84 0 1 0 84 84h-34a50 50 0 1 1-50-50z" fill="url(#g)"/>
<circle cx="128" cy="128" r="22" fill="#fff"/></svg>"""


def copytree(src, dst, skip=()):
    def ignore(d, names):
        return [n for n in names if n in skip or n == "__pycache__" or n.endswith((".pyc", ".pyo"))]
    shutil.copytree(src, dst, ignore=ignore, symlinks=False, dirs_exist_ok=True)


def main():
    out_dir = Path(sys.argv[1] if len(sys.argv) > 1 else Path.home() / "AppImages").expanduser()
    out_dir.mkdir(parents=True, exist_ok=True)
    out = out_dir / "Dreamcast-Studio-x86_64.AppImage"
    with tempfile.TemporaryDirectory(prefix="dcstudio-appimage-") as tmp:
        ad = Path(tmp) / "AppDir"
        usr = ad / "usr"
        (usr / "bin").mkdir(parents=True)
        py = Path(os.path.realpath(sys.executable))
        shutil.copy2(py, usr / "bin" / "python3")
        print("Python %s" % PYVER)
        libpy = usr / "lib" / ("python" + PYVER)
        copytree(STDLIB, libpy, SKIP_STDLIB)
        site = libpy / "site-packages"
        site.mkdir(exist_ok=True)
        # PySide6 with only the Qt modules the studio uses
        pyside = SITE / "PySide6"
        dst = site / "PySide6"
        dst.mkdir()
        for f in pyside.iterdir():
            keep = f.is_file() and (f.suffix == ".py" or f.name.startswith("libpyside") or
                                    any(f.name.startswith(m + ".") for m in QT_MODULES))
            if keep:
                shutil.copy2(f, dst / f.name)
        for sub in ("support",):
            if (pyside / sub).is_dir():
                copytree(pyside / sub, dst / sub)
        copytree(SITE / "shiboken6", site / "shiboken6")
        # the studio
        share = usr / "share" / "dreamcast-studio"
        share.mkdir(parents=True)
        for f in APP_FILES:
            shutil.copy2(HERE / f, share / f)
        copytree(HERE / "ghidra_scripts", share / "ghidra_scripts")
        # the native PC builder: translator + runtime (exactly the files in git, so no build output or game code)
        tracked = subprocess.run(["git", "ls-files", "native"], cwd=HERE, capture_output=True, text=True).stdout.split()
        if not tracked:
            sys.exit("native/: no tracked files (build the AppImage from the git checkout)")
        for f in tracked:
            (share / f).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(HERE / f, share / f)
        # Qt plugins
        plugins = usr / "plugins"
        for d in PLUGIN_DIRS:
            if (QT_PLUGINS / d).is_dir():
                copytree(QT_PLUGINS / d, plugins / d)
        # libraries needed by python, the Python extension modules, PySide6 and the plugins
        elves = [usr / "bin" / "python3"]
        elves += [p for p in usr.rglob("*") if p.is_file() and not p.is_symlink() and am.is_elf(p)]
        print("Finding libraries for %d programs and modules …" % len(elves))
        am.bundle_libs(elves, usr / "lib", print)
        # launcher, desktop entry, icon
        (ad / "AppRun").write_text(APPRUN)
        (ad / "AppRun").chmod(0o755)
        (ad / "dreamcast-studio.svg").write_text(ICON)
        shutil.copy2(ad / "dreamcast-studio.svg", ad / ".DirIcon")
        (ad / "dreamcast-studio.desktop").write_text(
            "[Desktop Entry]\nType=Application\nName=Dreamcast Studio\n"
            "Comment=Import Dreamcast discs, decompile them with Ghidra, read the C\n"
            "Exec=AppRun %F\nIcon=dreamcast-studio\nCategories=Development;Game;\nTerminal=false\n")
        print("Compressing …")
        sq = Path(tmp) / "app.squashfs"
        subprocess.run(["mksquashfs", str(ad), str(sq), "-root-owned", "-noappend", "-comp", "zstd",
                        "-Xcompression-level", "19", "-quiet"], check=True)
        # write next to the old file and swap it in, so a copy that is running keeps working
        tmp_out = out.with_name(out.name + ".new")
        with open(tmp_out, "wb") as fo:
            fo.write(am.RUNTIME.read_bytes())
            with open(sq, "rb") as fi:
                shutil.copyfileobj(fi, fo)
        tmp_out.chmod(0o755)
        tmp_out.replace(out)
    print("Built %s (%.0f MB)" % (out, out.stat().st_size / 1e6))


if __name__ == "__main__":
    main()
