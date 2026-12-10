#!/usr/bin/env python3
"""Build Dreamcast-Studio-Windows-x64.zip (a folder with DreamcastStudio.exe) from Linux, using Wine.

usage: python3 -I build_windows.py [output folder, default ~/AppImages]

The first run sets up a Wine prefix in ~/.local/share/dreamcast-studio-winbuild with the official
Windows Python from python.org, then installs PySide6 and PyInstaller into it from PyPI.
On Windows itself, run instead:  py -m pip install pyside6-essentials pyinstaller
and then:  py -m PyInstaller --windowed --name DreamcastStudio --add-data "ghidra_scripts;ghidra_scripts" dc_studio.py
"""
import os
import shutil
import subprocess
import sys
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
WORK = Path.home() / ".local/share/dreamcast-studio-winbuild"
PREFIX = WORK / "prefix"
PY_VERSION = "3.13.17"
PY_URL = "https://www.python.org/ftp/python/%s/python-%s-amd64.exe" % (PY_VERSION, PY_VERSION)
WINPY = r"C:\Python313\python.exe"
ENV = dict(os.environ, WINEPREFIX=str(PREFIX), WINEDEBUG="-all", WINEDLLOVERRIDES="mscoree,mshtml=")


def wine(*args, check=True):
    print("wine", " ".join(args))
    return subprocess.run(["wine"] + list(args), env=ENV, check=check)


def setup():
    if (PREFIX / "drive_c/Python313/python.exe").is_file():
        return
    (WORK / "dl").mkdir(parents=True, exist_ok=True)
    inst = WORK / "dl" / Path(PY_URL).name
    if not inst.is_file():
        print("Downloading", PY_URL)
        urllib.request.urlretrieve(PY_URL, inst)
    subprocess.run(["wineboot", "-i"], env=ENV, check=False)
    wine(str(inst), "/quiet", "InstallAllUsers=0", r"TargetDir=C:\Python313", "Include_test=0",
         "Include_tcltk=0", "Include_launcher=0", "Include_doc=0", "PrependPath=0", check=False)
    if not (PREFIX / "drive_c/Python313/python.exe").is_file():
        sys.exit("Windows Python did not install into the Wine prefix")
    wine(WINPY, "-m", "pip", "install", "--disable-pip-version-check", "pyside6-essentials", "pyinstaller")


def main():
    out_dir = Path(sys.argv[1] if len(sys.argv) > 1 else Path.home() / "AppImages").expanduser()
    out_dir.mkdir(parents=True, exist_ok=True)
    setup()
    build = WORK / "build"
    shutil.rmtree(build, ignore_errors=True)
    src = build / "src"
    src.mkdir(parents=True)
    for f in ("dc_studio.py", "dcdisc.py", "dc_build.py", "LICENSE", "README.md"):
        shutil.copy2(HERE / f, src / f)
    shutil.copytree(HERE / "ghidra_scripts", src / "ghidra_scripts")
    os.chdir(src)
    wine(WINPY, "-m", "PyInstaller.utils.cliutils.makespec", "--windowed", "--name", "DreamcastStudio",
         "--add-data", "ghidra_scripts;ghidra_scripts", "--hidden-import", "dcdisc", "--hidden-import", "dc_build",
         "--exclude-module", "tkinter", "dc_studio.py")
    # run the exe in Python's UTF-8 mode, so Windows code pages never break text handling
    spec = src / "DreamcastStudio.spec"
    text = spec.read_text()
    old = "    a.scripts,\n    [],\n"
    if old not in text:
        sys.exit("unexpected spec layout from PyInstaller")
    spec.write_text(text.replace(old, "    a.scripts,\n    [('X utf8_mode=1', None, 'OPTION')],\n", 1))
    wine(WINPY, "-m", "PyInstaller", "--noconfirm", "--clean", "--distpath", "dist", "--workpath", "work",
         "DreamcastStudio.spec")
    dist = src / "dist" / "DreamcastStudio"
    if not (dist / "DreamcastStudio.exe").is_file():
        sys.exit("PyInstaller did not produce DreamcastStudio.exe")
    for f in ("LICENSE", "README.md"):
        shutil.copy2(src / f, dist / f)
    zipf = out_dir / "Dreamcast-Studio-Windows-x64.zip"
    zipf.unlink(missing_ok=True)
    subprocess.run(["7z", "a", "-tzip", "-mx=9", "-bso0", str(zipf), "DreamcastStudio"], cwd=dist.parent, check=True)
    print("Built %s (%.0f MB)" % (zipf, zipf.stat().st_size / 1e6))


if __name__ == "__main__":
    main()
