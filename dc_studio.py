#!/usr/bin/env python3
"""Dreamcast Studio: import a Dreamcast disc, decompile its program with Ghidra, read the C.

  dc-studio                         open the window
  dc-studio --import <disc.gdi|cue> import a disc (reads IP.BIN, extracts the boot program)
  dc-studio --decompile <project>   run Ghidra analysis + C export without the window
  dc-studio --convert <project> cpp|rust          C to C++ or Rust
  dc-studio --build <project> c|cpp|rust linux|windows   compile the game's code

Projects live in Projects/<product>_<title>/:
  project.json   disc path and IP.BIN header
  boot/          the boot program (1ST_READ.BIN), loaded at 0x8C010000
  files/         the disc's files, when "Extract all files" is used
  ghidra/        the Ghidra project (open it with "Open in Ghidra")
  decomp/        functions.json and c/<address>.c from the C export
  logs/          import and Ghidra logs
"""
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import dcdisc  # noqa: E402
import dc_build  # noqa: E402

# Projects live outside the program, so the studio also works when packed as a read-only AppImage.
WINDOWS = os.name == "nt"
STUDIO_HOME = Path(os.environ.get("DC_STUDIO_HOME", Path.home() / ("Dreamcast Studio" if WINDOWS
                                                                    else "N64 Recomp Studio/Dreamcast Studio")))
PROJECTS = STUDIO_HOME / "Projects"
SCRIPTS = HERE / "ghidra_scripts"
def find_ghidra():
    """GHIDRA_INSTALL_DIR, else /opt/ghidra on Linux, else the newest ghidra_* folder in the usual Windows places."""
    if os.environ.get("GHIDRA_INSTALL_DIR"):
        return Path(os.environ["GHIDRA_INSTALL_DIR"])
    if not WINDOWS:
        return Path("/opt/ghidra")
    found = []
    for base in (Path("C:/"), Path(os.environ.get("ProgramFiles", "C:/Program Files")), Path.home(),
                 Path.home() / "Downloads", Path("C:/Tools")):
        try:
            found += [p for p in base.glob("ghidra*") if (p / "support" / "analyzeHeadless.bat").is_file()]
        except OSError:
            pass
    return sorted(found)[-1] if found else Path("C:/ghidra")


GHIDRA_HOME = find_ghidra()
HEADLESS = GHIDRA_HOME / "support" / ("analyzeHeadless.bat" if WINDOWS else "analyzeHeadless")
GHIDRA_GUI = str(GHIDRA_HOME / "ghidraRun.bat") if WINDOWS else (shutil.which("ghidra") or str(GHIDRA_HOME / "ghidraRun"))
LOAD_ADDR = 0x8C010000
LANGUAGE = "SuperH4:LE:32:default"
DC_LIBRARY = Path(os.environ.get("DC_LIBRARY", Path.home() / "Dreamcast" if WINDOWS else "/mnt/6TB/Sega Dreamcast"))  # folder "Import my Dreamcast folder" scans


def safe(s):
    return re.sub(r"[^A-Za-z0-9]+", "_", s).strip("_") or "game"


def name_match(path, title):
    """How well a disc file name matches a title: 1 if the title's letters appear in the name."""
    key = re.sub(r"[^a-z0-9]", "", title.lower())
    name = re.sub(r"[^a-z0-9]", "", Path(path).stem.lower())
    return 1 if key and key in name else 0


def nice_title(t):
    """'QUAKE III ARENA' -> 'Quake III Arena' (keeps Roman numerals and short codes in capitals)."""
    out = []
    for w in t.split():
        if re.fullmatch(r"[IVX]+|[0-9A-Z]{1,3}[0-9][A-Z0-9]*", w):
            out.append(w)
        else:
            out.append(w[:1].upper() + w[1:].lower())
    return " ".join(out)


# ---------------------------------------------------------------- project steps
def import_disc(disc_path, log=print):
    if Path(disc_path).suffix.lower() == ".gdi":       # a .gdi is only a list: its track files must be there
        missing = [l.split()[4] for l in Path(disc_path).read_text(errors="replace").splitlines()[1:]
                   if len(l.split()) >= 5 and not (Path(disc_path).parent / l.split()[4]).is_file()]
        if missing:
            raise dcdisc.DiscError("%s is missing %d of its track files (%s …): copy them next to it"
                                   % (Path(disc_path).name, len(missing), ", ".join(missing[:3])))
    d = dcdisc.Disc(disc_path)
    ip = d.ip()
    title = nice_title(ip["title"]) or Path(disc_path).stem
    proj = PROJECTS / ("%s_%s" % (safe(ip["product"]), safe(title)))
    # Several disc images can claim to be the same game when their track files are shared or
    # mixed up. Keep the one whose file name matches the game's own title.
    old = proj / "project.json"
    if old.is_file():
        prev = json.loads(old.read_text())
        if prev.get("disc") != str(Path(disc_path).resolve()) and \
                name_match(prev.get("disc", ""), title) >= name_match(str(disc_path), title):
            same_dir = Path(prev.get("disc", "")).parent == Path(disc_path).resolve().parent
            if same_dir and Path(disc_path).suffix.lower() == ".gdi":
                raise dcdisc.DiscError(
                    "%s does not hold its own game: its track files (track01.bin, track03.bin …) are shared "
                    "with %s in the same folder, so it reads %s. Put each .gdi game in its own folder with its "
                    "own track files." % (Path(disc_path).name, Path(prev["disc"]).name, title))
            raise dcdisc.DiscError("this image contains %s, which is already imported from %s"
                                   % (title, Path(prev["disc"]).name))
    (proj / "boot").mkdir(parents=True, exist_ok=True)
    (proj / "logs").mkdir(exist_ok=True)
    log("Disc: %s (%s %s, %s)" % (title, ip["product"], ip["version"], ip["date"]))
    files = d.files()
    log("File system: %d files" % len(files))
    boot = ip["boot"]
    if boot not in files:
        raise dcdisc.DiscError("The boot program %s is not on the disc" % boot)
    data = d.read_file(boot)
    (proj / "boot" / boot).write_bytes(data)
    log("Boot program %s: %d KB, loads at 0x%08X" % (boot, len(data) // 1024, LOAD_ADDR))
    info = {"title": title, "disc": str(Path(disc_path).resolve()), "ip": ip, "boot": boot,
            "boot_size": len(data), "files": len(files), "imported": time.time()}
    (proj / "project.json").write_text(json.dumps(info, indent=1))
    (proj / "logs" / "import.log").write_text("imported %s\n%s\n" % (time.ctime(), json.dumps(ip, indent=1)))
    return proj


def wince_game_exe(proj, info):
    """A Windows CE game's own program: the biggest Windows CE SH-4 .EXE on the disc (0WINCEOS.BIN is only
    Microsoft's kernel). Copied into boot/ (from files/ when extracted, else from the disc); None if not found."""
    if info.get("game_exe") and (proj / "boot" / info["game_exe"]).is_file():
        return info["game_exe"]

    def sh4_pe(b):
        if b[:2] != b"MZ" or len(b) < 0x40:
            return False
        o = int.from_bytes(b[0x3C:0x40], "little")
        return b[o:o + 4] == b"PE\0\0" and int.from_bytes(b[o + 4:o + 6], "little") in (0x1A6, 0x1A2, 0x1A3, 0x1A4)

    cands = {}
    fdir = proj / "files"
    for f in (fdir.rglob("*") if fdir.is_dir() else []):
        if f.is_file() and f.suffix.upper() == ".EXE" and sh4_pe(f.read_bytes()[:4096]):
            cands[f.name] = f.read_bytes()
    if not cands and Path(info.get("disc", "")).exists():
        try:
            d = dcdisc.Disc(info["disc"])
            for name in d.files():
                if name.upper().endswith(".EXE"):
                    data = d.read_file(name)
                    if sh4_pe(data[:4096]):
                        cands[Path(name).name] = data
        except Exception:
            pass
    if not cands:
        return None
    name = max(cands, key=lambda n: len(cands[n]))
    (proj / "boot").mkdir(exist_ok=True)
    (proj / "boot" / name).write_bytes(cands[name])
    info["game_exe"] = name
    (proj / "project.json").write_text(json.dumps(info, indent=1))
    return name


def ghidra_program(proj, info):
    """The file Ghidra decompiles: the boot program, or for Windows CE games the game's .EXE."""
    if is_wince(info):
        exe = wince_game_exe(proj, info)
        if exe:
            return exe
    return info["boot"]


def headless_cmd(proj):
    info = json.loads((proj / "project.json").read_text())
    (proj / "ghidra").mkdir(exist_ok=True)
    prog = ghidra_program(proj, info)
    if prog != info["boot"]:
        # a Windows CE program (PE): Ghidra's own loader places its sections and finds its imports
        return [str(HEADLESS), str(proj / "ghidra"), "game", "-import", str(proj / "boot" / prog), "-overwrite",
                "-scriptPath", str(SCRIPTS), "-postScript", "DcExportDecomp.java", str(proj / "decomp")]
    return [str(HEADLESS), str(proj / "ghidra"), "game", "-import", str(proj / "boot" / info["boot"]),
            "-overwrite", "-loader", "BinaryLoader", "-loader-baseAddr", hex(LOAD_ADDR), "-processor", LANGUAGE,
            "-scriptPath", str(SCRIPTS), "-postScript", "DcExportDecomp.java", str(proj / "decomp")]


def play_cmd(proj, disc):
    """How to play the game: its native build (native/game), or None until one is built."""
    native = proj / "native" / ("game.exe" if WINDOWS else "game")
    if native.is_file():
        return [str(native), disc], "native build"
    return None, None


def is_wince(info):
    """Windows CE games boot Microsoft's kernel (0WINCEOS.BIN) and run a .EXE under it. The native runtime
    runs the .EXE itself and provides the Windows CE functions it calls (DirectDraw, Direct3D, DirectInput …)."""
    return str(info.get("boot", "")).upper() == "0WINCEOS.BIN"


WINCE_NOTE = ("%s is a Windows CE game: on the console Microsoft's Windows CE kernel (0WINCEOS.BIN) runs the "
              "game as a Windows program (.EXE). The native build runs that program directly, with its graphics "
              "(Direct3D), controller (DirectInput), sound (DirectSound) and CD music done by the studio's "
              "runtime. Not done yet: VMU saves, so it cannot save.")


def native_stale(proj):
    """True when the native build predates the runtime or translator: fixes made since need a rebuild."""
    exe = proj / "native" / "m1" / ("game_m1.exe" if WINDOWS else "game_m1")
    if not exe.is_file():
        return False
    built = exe.stat().st_mtime
    snap = proj / "native" / "m1" / "snap_unknown.bin"          # the game loaded a program the build lacks
    if snap.is_file() and snap.stat().st_mtime > built:
        return True
    src = [p for p in (HERE / "native" / "runtime").glob("*.[ch]")] + list((HERE / "native").glob("*.py"))
    return any(p.stat().st_mtime > built for p in src)


def reexport_cmd(proj):
    """Run only the C export again on an analysed project (adds globals and types for building)."""
    info = json.loads((proj / "project.json").read_text())
    return [str(HEADLESS), str(proj / "ghidra"), "game", "-process", ghidra_program(proj, info), "-noanalysis", "-readOnly",
            "-scriptPath", str(SCRIPTS), "-postScript", "DcExportDecomp.java", str(proj / "decomp")]


def ghidra_busy(proj):
    """True while any Ghidra (headless or the full window) has this game's project open."""
    gdir = str(proj / "ghidra")
    if WINDOWS:          # no pgrep; Ghidra keeps a lock file while a project is open
        return (proj / "ghidra" / "game.lock").exists()
    try:
        out = subprocess.run(["pgrep", "-af", "analyzeHeadless|ghidra"], capture_output=True, text=True,
                             env=dc_build.host_env()).stdout
    except OSError:
        out = ""
    return gdir in out or (proj / "ghidra" / "game.lock").exists()


def project_state(proj):
    """Which steps are done: imported, analysed (Ghidra project exists), exported (C available)."""
    return {
        "imported": (proj / "project.json").is_file(),
        "analysed": (proj / "ghidra" / "game.gpr").is_file(),
        "exported": (proj / "decomp" / "functions.json").is_file(),
        "extracted": (proj / "files").is_dir() and any((proj / "files").iterdir()),
        "cpp": (proj / "export" / "cpp" / "include" / "game.h").is_file(),
        "rust": (proj / "export" / "rust" / "Cargo.toml").is_file(),
        "built": (proj / "build").is_dir() and any((proj / "build").glob("*/report.txt")),
        "native": (proj / "native" / ("game.exe" if WINDOWS else "game")).is_file(),
    }


def with_globals(proj, fn, log):
    """Run fn(); when the decompile predates the build features, re-run the C export once first."""
    try:
        return fn()
    except dc_build.BuildError as e:
        if str(e) != "NEEDS_GLOBALS":
            raise
    if ghidra_busy(proj):
        raise dc_build.BuildError("Ghidra is working on this game right now; try again when it has finished.")
    log("This game was decompiled before building was added; exporting its globals and types from Ghidra "
        "(no new analysis, this takes a moment) …")
    r = subprocess.run(reexport_cmd(proj), capture_output=True, text=True, env=dc_build.host_env())
    (proj / "logs").mkdir(exist_ok=True)
    (proj / "logs" / "ghidra-reexport.log").write_text(r.stdout + r.stderr)
    if r.returncode != 0 or not (proj / "decomp" / "globals.json").is_file():
        raise dc_build.BuildError("Ghidra could not export the globals; see %s" % (proj / "logs" / "ghidra-reexport.log"))
    return fn()


def list_projects():
    if not PROJECTS.is_dir():
        return []
    out = []
    for p in sorted(PROJECTS.iterdir()):
        if (p / "project.json").is_file():
            try:
                out.append((p, json.loads((p / "project.json").read_text())))
            except Exception:
                pass
    return out


# ---------------------------------------------------------------- window
STYLE = """
* { font-family: "Cantarell", "Noto Sans", "Segoe UI"; color: #e9e7f2; }
#root { background: qlineargradient(x1:0, y1:0, x2:1, y2:1, stop:0 #0b1020, stop:0.5 #121a33, stop:1 #26123a); }
#sidebar { background: rgba(6, 8, 20, 0.6); border-right: 1px solid rgba(255,255,255,0.06); }
#brand { font-size: 20px; font-weight: 800; letter-spacing: 3px; color: white; padding: 20px 18px 0 18px; }
#brandSub { font-size: 11px; color: #8f9bc0; padding: 2px 18px 14px 18px; }
QListWidget#games { background: transparent; border: none; outline: 0; padding: 4px 10px; }
QListWidget#games::item { padding: 10px 12px; margin: 3px 0; border-radius: 12px; color: #c8cde4; }
QListWidget#games::item:hover { background: rgba(255,255,255,0.06); }
QListWidget#games::item:selected { background: qlineargradient(x1:0,y1:0,x2:1,y2:0, stop:0 #ff6d00, stop:1 #d81b60);
    color: white; font-weight: 700; }
QPushButton { background: rgba(255,255,255,0.07); border: 1px solid rgba(255,255,255,0.12); border-radius: 14px;
    padding: 9px 16px; font-weight: 700; }
QPushButton:hover { background: rgba(255,255,255,0.16); border: 1px solid rgba(255,255,255,0.35); }
QPushButton:pressed { background: rgba(255,255,255,0.24); }
QPushButton:disabled { color: #5d6482; border-color: rgba(255,255,255,0.05); }
QPushButton#primary { background: qlineargradient(x1:0,y1:0,x2:1,y2:0, stop:0 #ff6d00, stop:1 #d81b60); border: none;
    color: white; font-size: 14px; padding: 12px 22px; }
QPushButton#primary:hover { background: qlineargradient(x1:0,y1:0,x2:1,y2:0, stop:0 #ff9100, stop:1 #ff4081); }
QPushButton#ghidra { background: qlineargradient(x1:0,y1:0,x2:1,y2:0, stop:0 #c62828, stop:1 #6a1b9a); border: none;
    color: white; font-size: 14px; padding: 12px 22px; }
QPushButton#linux { background: rgba(67,160,71,0.22); border: 1px solid #43a047; }
QPushButton#linux:hover { background: rgba(67,160,71,0.45); border: 1px solid #81c784; }
QPushButton#windows { background: rgba(30,136,229,0.22); border: 1px solid #1e88e5; }
QPushButton#windows:hover { background: rgba(30,136,229,0.45); border: 1px solid #64b5f6; }
QPushButton#cpp { background: rgba(0,172,193,0.20); border: 1px solid #00acc1; }
QPushButton#cpp:hover { background: rgba(0,172,193,0.42); border: 1px solid #4dd0e1; }
QPushButton#rust { background: rgba(244,81,30,0.20); border: 1px solid #f4511e; }
QPushButton#rust:hover { background: rgba(244,81,30,0.42); border: 1px solid #ff8a65; }
QPushButton::menu-indicator { width: 0; image: none; }
QPushButton#play { background: qlineargradient(x1:0,y1:0,x2:1,y2:0, stop:0 #00c853, stop:1 #00bfa5); border: none;
    color: white; font-size: 14px; padding: 12px 26px; }
QPushButton#play:hover { background: qlineargradient(x1:0,y1:0,x2:1,y2:0, stop:0 #00e676, stop:1 #1de9b6); }
QPushButton#ghidra:hover { background: qlineargradient(x1:0,y1:0,x2:1,y2:0, stop:0 #ef5350, stop:1 #8e24aa); }
#card { background: rgba(255,255,255,0.045); border: 1px solid rgba(255,255,255,0.07); border-radius: 22px; }
#title { font-size: 30px; font-weight: 800; color: white; }
#meta { color: #aab3d4; font-size: 13px; }
#stepOn { background: rgba(102, 187, 106, 0.18); border: 1px solid #66bb6a; border-radius: 13px; padding: 5px 12px;
    color: #c8f7c5; font-weight: 700; }
#stepOff { background: rgba(255,255,255,0.04); border: 1px solid rgba(255,255,255,0.12); border-radius: 13px;
    padding: 5px 12px; color: #8f9bc0; font-weight: 700; }
#stepRun { background: rgba(255, 145, 0, 0.2); border: 1px solid #ff9100; border-radius: 13px; padding: 5px 12px;
    color: #ffd8a8; font-weight: 700; }
QTabWidget::pane { border: none; }
QTabBar::tab { background: transparent; color: #8f9bc0; padding: 9px 18px; font-weight: 700; border-bottom: 2px solid transparent; }
QTabBar::tab:hover { color: white; }
QTabBar::tab:selected { color: white; border-bottom: 2px solid #ff6d00; }
QLineEdit { background: rgba(255,255,255,0.07); border: 1px solid rgba(255,255,255,0.12); border-radius: 14px;
    padding: 7px 14px; selection-background-color: #d81b60; }
QLineEdit:focus { border: 1px solid #ff9100; }
QListWidget#funcs, QTreeWidget, QPlainTextEdit { background: rgba(0,0,0,0.28); border: 1px solid rgba(255,255,255,0.07);
    border-radius: 14px; padding: 6px; selection-background-color: #d81b60; }
QListWidget#funcs::item { padding: 4px 6px; border-radius: 6px; }
QListWidget#funcs::item:hover { background: rgba(255,255,255,0.07); }
QHeaderView { background: transparent; border: none; }
QHeaderView::section { background: transparent; color: #8f9bc0; border: none; padding: 6px; font-weight: 700; }
QProgressBar { background: rgba(255,255,255,0.08); border: none; border-radius: 6px; height: 12px; text-align: center;
    color: white; font-size: 10px; }
QProgressBar::chunk { border-radius: 6px; background: qlineargradient(x1:0,y1:0,x2:1,y2:0, stop:0 #ff6d00, stop:1 #d81b60); }
QScrollBar:vertical, QScrollBar:horizontal { background: transparent; width: 10px; height: 10px; margin: 2px; }
QScrollBar::handle { background: rgba(255,255,255,0.18); border-radius: 5px; min-height: 30px; min-width: 30px; }
QScrollBar::add-line, QScrollBar::sub-line { height: 0; width: 0; }
QToolTip { background: #1a1530; color: #e9e7f2; border: 1px solid #ff6d00; border-radius: 6px; padding: 6px; }
QMenu { background: #1a1530; border: 1px solid rgba(255,255,255,0.1); border-radius: 10px; padding: 6px; }
QMenu::item { padding: 7px 18px; border-radius: 6px; }
QMenu::item:selected { background: #d81b60; }
"""


def run_gui():
    from PySide6.QtCore import (Property, QEasingCurve, QProcess, QPropertyAnimation, QRegularExpression, Qt,
                                QThread, QTimer, Signal)
    from PySide6.QtGui import (QColor, QFont, QFontDatabase, QIcon, QSyntaxHighlighter, QTextCharFormat)
    from PySide6.QtWidgets import (QApplication, QFileDialog, QFrame, QGraphicsDropShadowEffect, QHBoxLayout,
                                   QLabel, QLineEdit, QListWidget, QListWidgetItem, QMainWindow, QMessageBox,
                                   QPlainTextEdit, QProgressBar, QPushButton, QSplitter, QTabWidget, QTreeWidget,
                                   QTreeWidgetItem, QVBoxLayout, QWidget)

    app = QApplication.instance()
    app.setStyleSheet(STYLE)
    mono = QFontDatabase.systemFont(QFontDatabase.FixedFont)
    mono.setPointSize(10)

    # ---------------- glowing buttons
    class GlowButton(QPushButton):
        """A button that glows and lifts when the mouse is over it."""

        def __init__(self, text, kind=None, color="#ff6d00", tip=None):
            super().__init__(text)
            if kind:
                self.setObjectName(kind)
            self.setCursor(Qt.PointingHandCursor)
            if tip:
                self.setToolTip(tip)
            self._color = QColor(color)
            self._glow = QGraphicsDropShadowEffect(self)
            self._glow.setOffset(0, 0)
            self._glow.setBlurRadius(0)
            self._glow.setEnabled(False)      # no shadow at all until the mouse is over the button
            self.setGraphicsEffect(self._glow)
            self._anim = QPropertyAnimation(self, b"glow", self)
            self._anim.setDuration(220)
            self._anim.setEasingCurve(QEasingCurve.OutCubic)

        def get_glow(self):
            return self._glow.blurRadius()

        def set_glow(self, v):
            c = QColor(self._color)
            c.setAlpha(int(min(1.0, v / 34.0) * 230))
            self._glow.setColor(c)
            self._glow.setBlurRadius(v)
            self._glow.setOffset(0, v / 10)
            self._glow.setEnabled(v > 0.5)

        glow = Property(float, get_glow, set_glow)

        def _to(self, v):
            self._anim.stop()
            self._anim.setStartValue(self._glow.blurRadius())
            self._anim.setEndValue(v)
            self._anim.start()

        def enterEvent(self, e):
            if self.isEnabled():
                self._to(34.0)
            super().enterEvent(e)

        def leaveEvent(self, e):
            self._to(0.0)
            super().leaveEvent(e)

    # ---------------- C syntax colouring
    class CHighlighter(QSyntaxHighlighter):
        def __init__(self, doc):
            super().__init__(doc)

            def fmt(color, bold=False, italic=False):
                f = QTextCharFormat()
                f.setForeground(QColor(color))
                if bold:
                    f.setFontWeight(QFont.Bold)
                f.setFontItalic(italic)
                return f
            kw = r"\b(if|else|while|for|do|return|goto|switch|case|break|continue|default|sizeof|struct|union|typedef|enum|const|static|void)\b"
            types = r"\b(u?int\d*|u?char|u?short|u?long|undefined\d*|bool|float|double|code|byte|word|dword|ulonglong|longlong)\b"
            self.rules = [
                (QRegularExpression(kw), fmt("#ff79c6", True)),
                (QRegularExpression(types), fmt("#8be9fd")),
                (QRegularExpression(r"\b(FUN|LAB|DAT|PTR|thunk_FUN)_[0-9a-fA-F]+\b"), fmt("#ffb86c")),
                (QRegularExpression(r"\b0x[0-9a-fA-F]+\b|\b\d+\b"), fmt("#bd93f9")),
                (QRegularExpression(r"\b[A-Za-z_]\w*(?=\s*\()"), fmt("#50fa7b")),
                (QRegularExpression(r'"[^"\n]*"'), fmt("#f1fa8c")),
                (QRegularExpression(r"//[^\n]*"), fmt("#6272a4", italic=True)),
            ]
            self.comment = fmt("#6272a4", italic=True)

        def highlightBlock(self, text):
            for rx, f in self.rules:
                it = rx.globalMatch(text)
                while it.hasNext():
                    m = it.next()
                    self.setFormat(m.capturedStart(), m.capturedLength(), f)
            # block comments
            self.setCurrentBlockState(0)
            start = 0 if self.previousBlockState() == 1 else text.find("/*")
            while start >= 0:
                end = text.find("*/", start)
                if end < 0:
                    self.setCurrentBlockState(1)
                    self.setFormat(start, len(text) - start, self.comment)
                    break
                self.setFormat(start, end - start + 2, self.comment)
                start = text.find("/*", end + 2)

    # ---------------- background work
    class Job(QThread):
        line = Signal(str)
        progress = Signal(int, int)
        ok = Signal(object)
        failed = Signal(str)

        def __init__(self, fn):
            super().__init__()
            self.fn = fn

        def run(self):
            try:
                self.ok.emit(self.fn(self))
            except Exception as e:
                self.failed.emit("%s" % e)

    # ---------------- layout
    win = QMainWindow()
    win.setWindowTitle("Dreamcast Studio")
    win.resize(1440, 900)
    root = QWidget(); root.setObjectName("root"); win.setCentralWidget(root)
    rl = QHBoxLayout(root); rl.setContentsMargins(0, 0, 0, 0); rl.setSpacing(0)

    side = QFrame(); side.setObjectName("sidebar"); side.setFixedWidth(290)
    sl = QVBoxLayout(side); sl.setContentsMargins(0, 0, 0, 14)
    brand = QLabel("◉ DREAMCAST\n    STUDIO"); brand.setObjectName("brand")
    brand_sub = QLabel("Import · Ghidra · read the C"); brand_sub.setObjectName("brandSub")
    import_btn = GlowButton("＋  Import disc…", "primary", "#ff6d00", "Import a Dreamcast disc (.gdi, .cue or .chd)")
    scan_btn = GlowButton("⟳  Import my Dreamcast folder", None, "#7c4dff",
                          "Import every Dreamcast disc in %s" % DC_LIBRARY)
    games = QListWidget(); games.setObjectName("games")
    sl.addWidget(brand); sl.addWidget(brand_sub)
    for b in (import_btn, scan_btn):
        wrap = QHBoxLayout(); wrap.setContentsMargins(16, 4, 16, 4); wrap.addWidget(b); sl.addLayout(wrap)
    sl.addSpacing(8); sl.addWidget(games, 1)
    rl.addWidget(side)

    main = QWidget(); ml = QVBoxLayout(main); ml.setContentsMargins(22, 18, 22, 14); ml.setSpacing(14)
    card = QFrame(); card.setObjectName("card")
    shadow = QGraphicsDropShadowEffect(card); shadow.setBlurRadius(40); shadow.setOffset(0, 10)
    shadow.setColor(QColor(0, 0, 0, 120)); card.setGraphicsEffect(shadow)
    cl = QVBoxLayout(card); cl.setContentsMargins(28, 22, 28, 22); cl.setSpacing(10)
    title = QLabel("No game selected"); title.setObjectName("title")
    meta = QLabel("Import a Dreamcast disc to begin."); meta.setObjectName("meta"); meta.setWordWrap(True)
    steps_row = QHBoxLayout(); steps = {}
    for key, label in (("imported", "① Imported"), ("analysed", "② Ghidra analysis"), ("exported", "③ C exported"),
                       ("extracted", "④ Files"), ("cpp", "⑤ C++"), ("rust", "⑥ Rust"), ("built", "⑦ Built"),
                       ("native", "⑧ Native PC build")):
        s = QLabel(label); s.setObjectName("stepOff"); steps[key] = s; steps_row.addWidget(s)
    steps_row.addStretch()
    actions = QHBoxLayout()
    decomp_btn = GlowButton("⚙  Decompile with Ghidra", "primary", "#ff6d00",
                            "Analyse the boot program in Ghidra and export every function as C")
    ghidra_btn = GlowButton("🐉  Open in Ghidra", "ghidra", "#e53935",
                            "Open this game's Ghidra project in the full Ghidra window")
    extract_btn = GlowButton("📦  Extract all files", None, "#26c6da", "Copy every file off the disc into the project")
    folder_btn = GlowButton("📁  Project folder", None, "#9ccc65", "Open the project folder")
    play_btn = GlowButton("▶  Play", "play", "#00e676", "Play the native build of the game")
    native_btn = GlowButton("🎮  Build native PC game", "primary", "#00e676",
                            "Recompile the decompiled game into a program for this PC (graphics, sound, saves); "
                            "then Play runs it")
    for b in (play_btn, native_btn, decomp_btn, ghidra_btn, extract_btn, folder_btn):
        actions.addWidget(b)
    actions.addStretch()
    # second row: build and convert
    from PySide6.QtWidgets import QMenu
    builds = QHBoxLayout()
    lin_btn = GlowButton("🐧  Build for Linux  ▾", "linux", "#43a047",
                         "Compile the game's code for Linux (as C, C++ or Rust): libgame.so and libgame.a")
    win_btn = GlowButton("🪟  Build for Windows  ▾", "windows", "#1e88e5",
                         "Compile the game's code for Windows (as C, C++ or Rust): game.dll")
    cpp_btn = GlowButton("➕  C → C++", "cpp", "#00acc1", "Turn the decompiled C into a C++ project (export/cpp)")
    rust_btn = GlowButton("🦀  C → Rust", "rust", "#f4511e",
                          "Translate the decompiled C to Rust with c2rust (export/rust)")
    for b in (lin_btn, win_btn, cpp_btn, rust_btn):
        builds.addWidget(b)
    builds.addStretch()
    build_menus = {}
    for b, target in ((lin_btn, "linux"), (win_btn, "windows")):
        m = QMenu(b)
        for lang, label in (("c", "From C"), ("cpp", "From C++"), ("rust", "From Rust")):
            a = m.addAction(label)
            a.triggered.connect(lambda _=False, l=lang, t=target: run_build(l, t))
        b.clicked.connect(lambda _=False, b=b, m=m: m.exec(b.mapToGlobal(b.rect().bottomLeft())))
        build_menus[target] = m
    prog = QProgressBar(); prog.setVisible(False); prog.setMaximumHeight(14)
    cl.addWidget(title); cl.addWidget(meta); cl.addLayout(steps_row); cl.addSpacing(6); cl.addLayout(actions); cl.addLayout(builds); cl.addWidget(prog)
    ml.addWidget(card)

    tabs = QTabWidget()
    # functions tab
    ftab = QWidget(); fl = QHBoxLayout(ftab); fl.setContentsMargins(0, 8, 0, 0)
    fsplit = QSplitter()
    fleft = QWidget(); fll = QVBoxLayout(fleft); fll.setContentsMargins(0, 0, 0, 0)
    fsearch = QLineEdit(); fsearch.setPlaceholderText("🔍  Find a function or address…")
    fsearch.setClearButtonEnabled(True)
    funcs = QListWidget(); funcs.setObjectName("funcs"); funcs.setFont(mono)
    fcount = QLabel(""); fcount.setObjectName("meta")
    fll.addWidget(fsearch); fll.addWidget(funcs, 1); fll.addWidget(fcount)
    code = QPlainTextEdit(); code.setReadOnly(True); code.setFont(mono)
    code.setLineWrapMode(QPlainTextEdit.NoWrap)
    code.setPlaceholderText("Decompile the game, then pick a function to read its C here.")
    hl = CHighlighter(code.document())
    fsplit.addWidget(fleft); fsplit.addWidget(code); fsplit.setSizes([360, 900])
    fl.addWidget(fsplit)
    tabs.addTab(ftab, "  Functions && C  ")
    # disc files tab
    files_tree = QTreeWidget(); files_tree.setHeaderLabels(["File", "Size", "Sector"]); files_tree.setColumnWidth(0, 520)
    tabs.addTab(files_tree, "  Disc files  ")
    # logs tab
    logv = QPlainTextEdit(); logv.setReadOnly(True); logv.setFont(mono)
    builds_view = QPlainTextEdit(); builds_view.setReadOnly(True); builds_view.setFont(mono)
    builds_view.setPlaceholderText("Build the game for Linux or Windows to see what was built here.")
    tabs.addTab(builds_view, "  Builds  ")
    tabs.addTab(logv, "  Log  ")
    ml.addWidget(tabs, 1)
    rl.addWidget(main, 1)

    disc_cache = {}

    def open_disc(path):
        """Discs stay open while the window is, so CHD maps are decoded once."""
        if path not in disc_cache:
            disc_cache[path] = dcdisc.Disc(path)
        return disc_cache[path]

    cur = {"proj": None, "info": None, "funcs": [], "proc": None}

    def log(msg):
        logv.appendPlainText(msg)

    def refresh_games(select=None):
        games.blockSignals(True); games.clear()
        for p, info in list_projects():
            st = project_state(p)
            mark = "●" if st["exported"] else "◐" if st["analysed"] else "○"
            it = QListWidgetItem("%s  %s\n      %s %s" % (mark, info["title"], info["ip"]["product"], info["ip"]["version"]))
            it.setData(Qt.UserRole, str(p))
            games.addItem(it)
            if select and Path(select) == p:
                games.setCurrentItem(it)
        games.blockSignals(False)
        brand_sub.setText("%d game%s · Import · Ghidra · read the C" % (games.count(), "" if games.count() == 1 else "s"))
        if games.currentItem():
            show_project(Path(games.currentItem().data(Qt.UserRole)))
        elif games.count():
            games.setCurrentRow(0)

    def set_steps(st, running=None):
        for k, lab in steps.items():
            lab.setObjectName("stepRun" if k == running else "stepOn" if st.get(k) else "stepOff")
            lab.style().unpolish(lab); lab.style().polish(lab)

    def show_project(proj):
        cur["proj"] = proj
        info = json.loads((proj / "project.json").read_text())
        cur["info"] = info
        ip = info["ip"]
        title.setText(info["title"])
        if is_wince(info) and info.get("game_exe"):
            meta.setText("%s  ·  %s  ·  released %s-%s-%s  ·  %s  ·  region %s\nWindows CE game: its program %s is "
                         "what gets decompiled  ·  %d files on disc  ·  %s"
                         % (ip["product"], ip["version"], ip["date"][:4], ip["date"][4:6], ip["date"][6:8],
                            ip["company"], ip["area"], info["game_exe"], info["files"], Path(info["disc"]).name))
        else:
            meta.setText("%s  ·  %s  ·  released %s-%s-%s  ·  %s  ·  region %s\nBoot program %s (%d KB at 0x%08X)  ·  %d files on disc  ·  %s"
                         % (ip["product"], ip["version"], ip["date"][:4], ip["date"][4:6], ip["date"][6:8], ip["company"],
                            ip["area"], info["boot"], info["boot_size"] // 1024, LOAD_ADDR, info["files"], Path(info["disc"]).name))
        st = project_state(proj)
        set_steps(st)
        busy = cur["proc"] is not None
        decomp_btn.setEnabled(not busy)
        decomp_btn.setText("⚙  Decompile again" if st["exported"] else "⚙  Decompile with Ghidra")
        ghidra_btn.setEnabled(st["analysed"] and not busy)
        extract_btn.setEnabled(not busy)
        folder_btn.setEnabled(True)
        native = play_cmd(proj, info["disc"])[0]
        play_btn.setEnabled(Path(info["disc"]).exists() and not busy and not cur.get("native_proc"))
        if native:
            play_btn.setText("▶  Play")
            play_btn.setToolTip("Play %s (native build)" % info["title"])
        else:
            play_btn.setText("▶  Make it playable & Play")
            play_btn.setToolTip("Does every step for you: decompiles %s with Ghidra (a few minutes the first "
                                "time), builds the native PC game, then plays it" % info["title"])
        native_btn.setEnabled(st["exported"] and not busy and not cur.get("native_proc") and Path(info["disc"]).exists())
        stale = bool(native) and native_stale(proj)
        native_btn.setText("🎮  Update native PC game" if stale else "🎮  Rebuild native PC game" if native
                           else "🎮  Build native PC game")
        if stale:
            play_btn.setToolTip("Play %s: the runtime has fixes this build lacks, so Play rebuilds it first "
                                "(about 15 s)" % info["title"])
        native_btn.setToolTip("Recompile the decompiled game into a program for this PC; then Play runs it" if
                              st["exported"] else "Decompile with Ghidra first: the native build starts from its C export")
        can = st["exported"] and not busy and not cur.get("busy")
        for b in (lin_btn, win_btn, cpp_btn, rust_btn):
            b.setEnabled(can)
        rust_btn.setEnabled(can and dc_build.have_c2rust())
        if not dc_build.have_c2rust():
            rust_btn.setToolTip("c2rust is not installed (cargo install --git https://github.com/immunant/c2rust c2rust)")
        cpp_btn.setText("➕  C → C++ again" if st["cpp"] else "➕  C → C++")
        rust_btn.setText("🦀  C → Rust again" if st["rust"] else "🦀  C → Rust")
        load_builds(proj)
        load_functions(proj)
        load_files(info)
        lp = proj / "logs" / "ghidra.log"
        logv.setPlainText(lp.read_text(errors="replace")[-200000:] if lp.is_file() else "")

    def load_builds(proj):
        out = []
        for rep_f in sorted((proj / "build").glob("*/report.txt")) if (proj / "build").is_dir() else []:
            d = rep_f.parent
            lines = rep_f.read_text(errors="replace").splitlines()
            out.append("━━ %s ━━" % d.name)
            out += ["  " + l for l in lines[:2]]
            for f in sorted(d.iterdir()):
                if f.is_file() and f.suffix in (".so", ".a", ".dll", ".rlib"):
                    out.append("  📦 %s  (%.1f MB)" % (f, f.stat().st_size / 1e6))
            out.append("  report: %s" % rep_f)
            out.append("")
        for kind, path in (("C++ project", proj / "export" / "cpp"), ("Rust project", proj / "export" / "rust"),
                           ("C project", proj / "export" / "c")):
            if path.is_dir():
                out.append("%s: %s" % (kind, path))
        if out:
            out += ["", "These compile the game's code for a PC; they are not a playable game. The code still talks",
                    "to Dreamcast hardware (graphics, sound, disc, controllers) that a PC does not have."]
        builds_view.setPlainText("\n".join(out))

    def set_busy(on):
        cur["busy"] = on
        for b in (decomp_btn, extract_btn, lin_btn, win_btn, cpp_btn, rust_btn):
            b.setEnabled(not on)
        if not on and cur["proj"]:
            show_project(cur["proj"])

    def run_build(lang, target):
        proj = cur["proj"]
        if not proj:
            return
        names = {"c": "C", "cpp": "C++", "rust": "Rust"}

        def work(job):
            return with_globals(proj, lambda: dc_build.build(proj, lang, target, job.line.emit, job.progress.emit),
                                job.line.emit)
        logv.clear()
        log("Building %s for %s from %s …" % (cur["info"]["title"], target.title(), names[lang]))
        set_busy(True)
        start_job(work, lambda r: (set_busy(False), tabs.setCurrentWidget(builds_view),
                                   log("Done: %s" % ", ".join(Path(f).name for f in r["files"]))),
                  on_fail=lambda: set_busy(False))

    def convert(kind):
        proj = cur["proj"]
        if not proj:
            return

        def work(job):
            if kind == "cpp":
                return with_globals(proj, lambda: dc_build.to_cpp(proj, job.line.emit), job.line.emit)
            return with_globals(proj, lambda: dc_build.to_rust(proj, job.line.emit, job.progress.emit), job.line.emit)
        logv.clear()
        log("Converting %s from C to %s …" % (cur["info"]["title"], "C++" if kind == "cpp" else "Rust"))
        set_busy(True)
        start_job(work, lambda root: (set_busy(False), log("Done: %s" % root),
                                      log("Build it with Build for Linux / Windows ▸ From %s"
                                          % ("C++" if kind == "cpp" else "Rust"))),
                  on_fail=lambda: set_busy(False))

    def load_functions(proj):
        funcs.clear(); code.clear(); cur["funcs"] = []
        fj = proj / "decomp" / "functions.json"
        if not fj.is_file():
            fcount.setText("Not decompiled yet"); return
        cur["funcs"] = json.loads(fj.read_text())
        for f in cur["funcs"]:
            it = QListWidgetItem("%s  %s" % (f["addr"], f["name"]))
            it.setData(Qt.UserRole, f["file"])
            it.setToolTip("%s at %s, %d bytes" % (f["name"], f["addr"], f["size"]))
            funcs.addItem(it)
        fcount.setText("%d functions" % len(cur["funcs"]))
        if funcs.count():
            funcs.setCurrentRow(0)

    def filter_funcs(text):
        t = text.lower().strip()
        shown = 0
        for i in range(funcs.count()):
            it = funcs.item(i)
            hide = bool(t) and t not in it.text().lower()
            it.setHidden(hide); shown += not hide
        fcount.setText("%d of %d functions" % (shown, len(cur["funcs"])) if t else "%d functions" % len(cur["funcs"]))

    def show_function(it):
        if not it or not cur["proj"]:
            return
        f = cur["proj"] / "decomp" / it.data(Qt.UserRole)
        code.setPlainText(f.read_text(errors="replace") if f.is_file() else "(missing %s)" % f.name)

    def load_files(info):
        files_tree.clear()
        try:
            d = open_disc(info["disc"])
            fs = d.files()
        except Exception as e:
            QTreeWidgetItem(files_tree, ["Disc not available: %s" % e]); return
        nodes = {}
        for path, (lba, size) in sorted(fs.items()):
            parent = files_tree.invisibleRootItem(); acc = ""
            parts = path.split("/")
            for part in parts[:-1]:
                acc += "/" + part
                if acc not in nodes:
                    n = QTreeWidgetItem(parent, ["📁 " + part, "", ""]); nodes[acc] = n
                parent = nodes[acc]
            size_s = "%.1f MB" % (size / 1e6) if size > 1e6 else "%.1f KB" % (size / 1e3)
            QTreeWidgetItem(parent, ["   " + parts[-1], size_s, str(lba)])

    # ---------------- actions
    def run_import(paths):
        def work(job):
            done = []
            for i, p in enumerate(paths):
                job.line.emit("Importing %s …" % Path(p).name)
                try:
                    done.append(import_disc(p, job.line.emit))
                except Exception as e:
                    job.line.emit("  skipped: %s" % e)
                job.progress.emit(i + 1, len(paths))
            return done
        start_job(work, lambda done: (refresh_games(done[-1] if done else None),
                                      log("Imported %d disc(s)" % len(done))))

    def start_job(fn, on_ok, on_fail=None):
        job = Job(fn)
        cur["job"] = job
        tabs.setCurrentWidget(logv)
        job.line.connect(log)
        job.progress.connect(lambda a, b: (prog.setVisible(True), prog.setMaximum(b), prog.setValue(a)))
        job.ok.connect(lambda r: (prog.setVisible(False), on_ok(r)))
        job.failed.connect(lambda m: (prog.setVisible(False), log("Error: " + m), on_fail and on_fail(),
                                      QMessageBox.warning(win, "Dreamcast Studio", m)))
        job.start()

    def choose_disc():
        fs, _ = QFileDialog.getOpenFileNames(win, "Import Dreamcast disc", str(DC_LIBRARY if DC_LIBRARY.is_dir() else Path.home()),
                                             "Dreamcast discs (*.gdi *.cue *.chd)")
        if fs:
            run_import(fs)

    def import_folder():
        found = sorted(str(p) for p in DC_LIBRARY.rglob("*") if p.suffix.lower() in (".gdi", ".cue", ".chd"))
        if not found:
            QMessageBox.information(win, "Dreamcast Studio", "No .gdi, .cue or .chd discs in %s" % DC_LIBRARY); return
        run_import(found)

    def decompile(then=None):
        """then: called when the C export is ready (Play uses it to carry on to the native build)."""
        proj = cur["proj"]
        if not proj:
            return
        if not HEADLESS.exists():
            QMessageBox.warning(win, "Dreamcast Studio", "Ghidra was not found at %s.\nInstall Ghidra, or set "
                                "GHIDRA_INSTALL_DIR to its folder." % GHIDRA_HOME); return
        if ghidra_busy(proj):
            QMessageBox.information(win, "Dreamcast Studio",
                                    "Ghidra is already working on this game (from another window or the command "
                                    "line). Wait for it to finish, or close Ghidra, then try again.")
            return
        shutil.rmtree(proj / "decomp", ignore_errors=True)
        (proj / "logs").mkdir(exist_ok=True)
        logf = open(proj / "logs" / "ghidra.log", "w")
        proc = QProcess(win)
        proc.setProcessChannelMode(QProcess.MergedChannels)
        from PySide6.QtCore import QProcessEnvironment
        penv = QProcessEnvironment()
        for k, v in dc_build.host_env().items():
            penv.insert(k, v)
        proc.setProcessEnvironment(penv)
        cmd = headless_cmd(proj)
        logv.clear(); log("$ " + " ".join(cmd)); tabs.setCurrentWidget(logv)
        cur["proc"] = proc
        set_steps(project_state(proj), running="analysed")
        decomp_btn.setEnabled(False); ghidra_btn.setEnabled(False); extract_btn.setEnabled(False)
        play_btn.setEnabled(False)
        prog.setVisible(True); prog.setMaximum(0)

        def out():
            t = bytes(proc.readAll()).decode(errors="replace")
            logf.write(t); logf.flush()
            for l in t.splitlines():
                if any(k in l for k in ("REPORT", "ERROR", "DcExportDecomp", "Analysis", "Exception")):
                    log(l.strip())

        def tick():
            pf = proj / "decomp" / "progress.txt"
            if pf.is_file():
                m = re.match(r"(\d+)/(\d+)", pf.read_text())
                if m:
                    set_steps(project_state(proj), running="exported")
                    prog.setMaximum(int(m.group(2))); prog.setValue(int(m.group(1)))
                    prog.setFormat("Writing C: %v / %m functions")

        timer = QTimer(win); timer.timeout.connect(tick); timer.start(700)

        def finished(code_, _status):
            timer.stop(); out(); logf.close()
            cur["proc"] = None; prog.setVisible(False); prog.setFormat("%p%")
            if code_ == 0 and (proj / "decomp" / "functions.json").is_file():
                log("Done: %s" % (proj / "decomp" / "progress.txt").read_text())
                refresh_games(proj)
                if then and cur["proj"] == proj:
                    then()
                    return
                tabs.setCurrentIndex(0)
            else:
                log("Ghidra stopped with exit code %d. The full log is in %s" % (code_, proj / "logs" / "ghidra.log"))
                show_project(proj)
        proc.readyRead.connect(out)
        proc.finished.connect(finished)
        proc.start(cmd[0], cmd[1:])

    def build_native(then=None):
        """Run native/build_native.py on this game: SH-4 code to C, compiled with the runtime, disc exported.
        then: called after a successful build (Play uses it to launch the updated game)."""
        if WINDOWS:  # the runtime and its builder need Linux (gcc, SDL2, Python)
            QMessageBox.information(win, "Dreamcast Studio", "Native PC games can only be built and played with the "
                                    "Linux version for now. Decompiling and the C, C++ and Rust export work here.")
            return
        proj = cur["proj"]
        if not proj or cur.get("native_proc"):
            return
        (proj / "logs").mkdir(exist_ok=True)
        logf = open(proj / "logs" / "native.log", "w")
        proc = QProcess(win)
        proc.setProcessChannelMode(QProcess.MergedChannels)
        from PySide6.QtCore import QProcessEnvironment
        penv = QProcessEnvironment()
        for k, v in os.environ.items():   # the studio's own Python runs the builder (it hands tools the host's)
            penv.insert(k, v)
        proc.setProcessEnvironment(penv)
        cmd = [sys.executable, "-u", str(HERE / "native" / "build_native.py"), str(proj)]
        # the button, and a first build: also find the programs the game loads (Play's quick updates skip this)
        if not then or not project_state(proj)["native"]:
            cmd += ["--discover", "60"]
        logv.clear(); log("$ " + " ".join(cmd)); tabs.setCurrentWidget(logv)
        cur["native_proc"] = proc
        set_steps(project_state(proj), running="native")
        native_btn.setEnabled(False); play_btn.setEnabled(False)
        prog.setVisible(True); prog.setMaximum(0); prog.setFormat("Building the native PC game …")

        def out():
            t = bytes(proc.readAll()).decode(errors="replace")
            logf.write(t); logf.flush()
            for l in t.replace("\r", "\n").splitlines():
                if l.strip():
                    log(l.rstrip())

        def finished(code_, _status):
            out(); logf.close()
            cur["native_proc"] = None; prog.setVisible(False); prog.setFormat("%p%")
            if code_ == 0 and project_state(proj)["native"]:
                log("Done: the native PC game is built. Press ▶ Play to run it." if not then else
                    "Done: the native PC game is up to date.")
                if then:
                    show_project(proj)
                    then()
                    return
            else:
                log("The native build stopped with exit code %d. The full log is in %s" % (code_, proj / "logs" / "native.log"))
            show_project(proj)
        proc.readyRead.connect(out)
        proc.finished.connect(finished)
        proc.start(cmd[0], cmd[1:])

    def open_ghidra():
        proj = cur["proj"]
        gpr = proj / "ghidra" / "game.gpr"
        if (proj / "ghidra" / "game.lock").exists():
            QMessageBox.information(win, "Dreamcast Studio", "This project is already open in Ghidra.")
            return
        subprocess.Popen([GHIDRA_GUI, str(gpr)], start_new_session=True, env=dc_build.host_env(),
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        log("Opening %s in Ghidra … (in Ghidra, double-click 'game' to see the code)" % gpr)

    def extract_all():
        proj, info = cur["proj"], cur["info"]

        def work(job):
            d = open_disc(info["disc"])
            return d.extract(proj / "files", lambda i, n, p: (job.progress.emit(i, n),
                                                               job.line.emit("  " + p) if i % 25 == 0 or i == n else None))
        log("Extracting every file to %s …" % (proj / "files"))
        start_job(work, lambda n: (log("Extracted %d files" % n), show_project(proj)))

    import_btn.clicked.connect(choose_disc)
    scan_btn.clicked.connect(import_folder)
    decomp_btn.clicked.connect(lambda: decompile())
    ghidra_btn.clicked.connect(open_ghidra)
    cpp_btn.clicked.connect(lambda: convert("cpp"))
    rust_btn.clicked.connect(lambda: convert("rust"))
    extract_btn.clicked.connect(extract_all)
    native_btn.clicked.connect(lambda: build_native())
    def play():
        proj, info = cur["proj"], cur["info"]
        if not proj or cur["proc"] or cur.get("native_proc"):
            return
        if is_wince(info) and not cur.get("wince_told"):
            cur["wince_told"] = True
            log("ℹ " + WINCE_NOTE % info["title"])
        st = project_state(proj)
        if not st["exported"]:
            log("Step 1 of 2: decompiling %s with Ghidra (a few minutes, only the first time) …" % info["title"])
            decompile(then=play)
            return
        if not st["native"]:
            log("Step 2 of 2: building %s as a native PC game …" % info["title"])
            build_native(then=play)
            return
        if native_stale(proj) and not cur.get("native_proc"):
            log("The runtime has fixes this build lacks: rebuilding %s first …" % info["title"])
            build_native(then=play)
            return
        cmd, how = play_cmd(proj, info["disc"])
        if not cmd:
            QMessageBox.information(win, "Dreamcast Studio", "This game has no native build yet: "
                                    "press Build native PC game first.")
            return
        subprocess.Popen(cmd, start_new_session=True, env=dc_build.host_env(),
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        log("▶ Playing %s with %s" % (info["title"], how))
    play_btn.clicked.connect(play)

    def open_folder():
        if not cur["proj"]:
            return
        if WINDOWS:
            os.startfile(str(cur["proj"]))
        else:
            subprocess.Popen(["xdg-open", str(cur["proj"])], start_new_session=True, env=dc_build.host_env())
    folder_btn.clicked.connect(open_folder)
    games.currentItemChanged.connect(lambda it, _p: it and show_project(Path(it.data(Qt.UserRole))))
    games.itemDoubleClicked.connect(lambda it: (show_project(Path(it.data(Qt.UserRole))),
                                                play_btn.isEnabled() and play()))
    fsearch.textChanged.connect(filter_funcs)
    funcs.currentItemChanged.connect(lambda it, _p: show_function(it))

    for b in (play_btn, decomp_btn, ghidra_btn, extract_btn, folder_btn, lin_btn, win_btn, cpp_btn, rust_btn):
        b.setEnabled(False)
    refresh_games()

    def on_quit():
        p = cur.get("proc")
        if p is not None:
            p.kill(); p.waitForFinished(3000)
        j = cur.get("job")
        if j is not None and j.isRunning():
            j.wait(10000)
    app.aboutToQuit.connect(on_quit)
    win.show()
    return win


def main():
    if WINDOWS and not sys.flags.utf8_mode and not getattr(sys, "frozen", False):
        sys.exit(subprocess.call([sys.executable, "-X", "utf8"] + sys.argv))
    a = sys.argv[1:]
    if a[:1] == ["--import"] and len(a) > 1:
        for p in a[1:]:
            print(import_disc(p))
        return
    if a[:1] == ["--build"] and len(a) == 4:
        proj = Path(a[1]).resolve()
        try:
            r = with_globals(proj, lambda: dc_build.build(proj, a[2], a[3]), print)
        except dc_build.BuildError as e:
            sys.exit("error: %s" % e)
        print("built:", " ".join(r["files"]))
        return
    if a[:1] == ["--convert"] and len(a) == 3:
        proj = Path(a[1]).resolve()
        fn = dc_build.to_cpp if a[2] == "cpp" else dc_build.to_rust
        try:
            print(with_globals(proj, lambda: fn(proj, print), print))
        except dc_build.BuildError as e:
            sys.exit("error: %s" % e)
        return
    if a[:1] == ["--decompile"] and len(a) > 1:
        proj = Path(a[1]).resolve()
        if ghidra_busy(proj):
            sys.exit("Ghidra is already working on %s" % proj.name)
        sys.exit(subprocess.call(headless_cmd(proj)))
    from PySide6.QtWidgets import QApplication
    app = QApplication(sys.argv)
    app.setApplicationName("Dreamcast Studio")
    app.setDesktopFileName("dreamcast-studio")
    _w = run_gui()
    sys.exit(app.exec())


if __name__ == "__main__":
    main()
