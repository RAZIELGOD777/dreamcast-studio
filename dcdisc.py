"""Dreamcast disc reading: GDI and Redump CUE/BIN, the IP.BIN header, ISO9660 files.

A GD-ROM has a low-density area (LBA 0..) and a high-density area that starts at LBA 45000.
The game lives in the high-density area: its first 16 sectors are IP.BIN (the boot header),
and an ISO9660 file system follows whose sector numbers count from the start of the disc.
"""
import re
import struct
from pathlib import Path

HD_START = 45000


class DiscError(Exception):
    pass


class Track:
    def __init__(self, number, lba, kind, sector_size, path, offset=0):
        self.number, self.lba, self.kind = number, lba, kind   # kind: "data" or "audio"
        self.sector_size, self.path, self.offset = sector_size, Path(path), offset
        size = self.path.stat().st_size - offset
        self.sectors = size // sector_size

    def __repr__(self):
        return "Track(%d lba=%d %s %d %s)" % (self.number, self.lba, self.kind, self.sector_size, self.path.name)


class Disc:
    def __init__(self, path):
        self.path = Path(path)
        ext = self.path.suffix.lower()
        if ext == ".gdi":
            self.tracks = self._gdi()
        elif ext == ".cue":
            self.tracks = self._cue()
        else:
            raise DiscError("Unsupported disc format %s (use .gdi or .cue)" % ext)
        if not any(t.lba >= HD_START and t.kind == "data" for t in self.tracks):
            raise DiscError("No high-density data track: this is not a GD-ROM image")
        self._files = {}

    # ---------------------------------------------------------------- formats
    def _gdi(self):
        lines = [l for l in self.path.read_text(errors="replace").splitlines() if l.strip()]
        tracks = []
        for line in lines[1:]:
            m = re.match(r'\s*(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+("[^"]+"|\S+)\s+(\d+)', line)
            if not m:
                continue
            num, lba, typ, size, name, off = m.groups()
            f = self.path.parent / name.strip('"')
            if not f.exists():
                raise DiscError("Track file missing: %s" % f.name)
            tracks.append(Track(int(num), int(lba), "data" if typ == "4" else "audio", int(size), f, int(off)))
        return tracks

    def _cue(self):
        """Redump-style Dreamcast cue: one file per track; tracks after the
        'HIGH-DENSITY AREA' remark start at LBA 45000 and follow each other."""
        tracks = []
        cur_file = None
        hd = False
        lba = 0
        pending = []
        for raw in self.path.read_text(errors="replace").splitlines():
            line = raw.strip()
            if line.upper().startswith("REM HIGH-DENSITY"):
                hd = True
                lba = HD_START
            elif line.upper().startswith("FILE"):
                m = re.match(r'FILE\s+"([^"]+)"', line, re.I) or re.match(r"FILE\s+(\S+)", line, re.I)
                cur_file = self.path.parent / m.group(1)
                if not cur_file.exists():
                    raise DiscError("Track file missing: %s" % cur_file.name)
            elif line.upper().startswith("TRACK"):
                m = re.match(r"TRACK\s+(\d+)\s+(\S+)", line, re.I)
                num, mode = int(m.group(1)), m.group(2).upper()
                size = 2048 if mode.endswith("/2048") else 2352
                kind = "audio" if mode == "AUDIO" else "data"
                pending.append((num, kind, size, cur_file, hd))
        lba = 0
        for num, kind, size, f, is_hd in pending:
            if is_hd and lba < HD_START:
                lba = HD_START
            t = Track(num, lba, kind, size, f)
            tracks.append(t)
            lba += t.sectors
        return tracks

    # ---------------------------------------------------------------- sectors
    def read_sector(self, lba):
        """2048 bytes of user data at an absolute disc LBA."""
        t = None
        for tr in self.tracks:
            if tr.lba <= lba < tr.lba + tr.sectors:
                t = tr
        if t is None or t.kind != "data":
            raise DiscError("LBA %d is not in a data track" % lba)
        pos = t.offset + (lba - t.lba) * t.sector_size
        if t.sector_size == 2352:
            pos += 16          # sync + header (mode 1)
        with open(t.path, "rb") as f:
            f.seek(pos)
            data = f.read(2048)
        if len(data) < 2048:
            raise DiscError("Short read at LBA %d" % lba)
        return data

    def read(self, lba, size):
        out = bytearray()
        n = (size + 2047) // 2048
        # read whole runs from one file for speed
        while n > 0:
            t = next((tr for tr in self.tracks if tr.lba <= lba < tr.lba + tr.sectors), None)
            if t is None or t.kind != "data":
                raise DiscError("Sector %d is missing: the track files next to this disc image are "
                                "incomplete or belong to another game" % lba)
            run = min(n, t.lba + t.sectors - lba)
            with open(t.path, "rb") as f:
                for i in range(run):
                    pos = t.offset + (lba + i - t.lba) * t.sector_size + (16 if t.sector_size == 2352 else 0)
                    f.seek(pos)
                    out += f.read(2048)
            lba += run
            n -= run
        return bytes(out[:size])

    # ---------------------------------------------------------------- IP.BIN
    def ip(self):
        hd = min(t.lba for t in self.tracks if t.lba >= HD_START and t.kind == "data")
        b = self.read(hd, 0x100)
        if not b.startswith(b"SEGA SEGAKATANA"):
            raise DiscError("No Dreamcast boot header (IP.BIN) found")
        s = lambda a, n: b[a:a + n].decode("ascii", "replace").strip()
        return {
            "hardware": s(0x00, 16), "maker": s(0x10, 16), "device": s(0x20, 16), "area": s(0x30, 8),
            "peripherals": s(0x38, 8), "product": s(0x40, 10), "version": s(0x4A, 6), "date": s(0x50, 16),
            "boot": s(0x60, 16), "company": s(0x70, 16), "title": s(0x80, 128), "hd_lba": hd,
        }

    # ---------------------------------------------------------------- ISO9660
    def files(self):
        """{path: (lba, size)} for every file in the high-density file system."""
        if self._files:
            return self._files
        hd = self.ip()["hd_lba"]
        pvd = None
        for i in range(16, 32):
            s = self.read_sector(hd + i)
            if s[1:6] == b"CD001" and s[0] == 1:
                pvd = s
                break
        if pvd is None:
            raise DiscError("No ISO9660 file system in the high-density area")
        root = pvd[156:156 + 34]
        lba, size = struct.unpack_from("<I", root, 2)[0], struct.unpack_from("<I", root, 10)[0]
        self._walk(lba, size, "", 0)
        return self._files

    def _walk(self, lba, size, prefix, depth):
        if depth > 16:
            return
        data = self.read(lba, size)
        pos = 0
        while pos < len(data):
            ln = data[pos]
            if ln == 0:
                pos = (pos // 2048 + 1) * 2048       # records never cross a sector
                continue
            rec = data[pos:pos + ln]
            pos += ln
            name_len = rec[32]
            name = rec[33:33 + name_len]
            if name in (b"\x00", b"\x01"):
                continue
            name = name.decode("ascii", "replace").split(";")[0]
            elba = struct.unpack_from("<I", rec, 2)[0]
            esize = struct.unpack_from("<I", rec, 10)[0]
            path = prefix + "/" + name
            if rec[25] & 2:
                self._walk(elba, esize, path, depth + 1)
            else:
                self._files[path.lstrip("/")] = (elba, esize)

    def read_file(self, path):
        lba, size = self.files()[path]
        return self.read(lba, size)

    def extract(self, dest, progress=None):
        dest = Path(dest)
        files = self.files()
        for i, (p, (lba, size)) in enumerate(sorted(files.items())):
            out = dest / p
            out.parent.mkdir(parents=True, exist_ok=True)
            if out.exists() and out.stat().st_size == size:
                continue
            with open(out, "wb") as f:
                left, cur = size, lba
                while left > 0:
                    chunk = min(left, 2048 * 512)
                    f.write(self.read(cur, chunk))
                    cur += 512
                    left -= chunk
            if progress:
                progress(i + 1, len(files), p)
        return len(files)


if __name__ == "__main__":
    import sys
    d = Disc(sys.argv[1])
    print(d.tracks)
    ip = d.ip()
    print(ip)
    fs = d.files()
    print(len(fs), "files; boot file", ip["boot"], fs.get(ip["boot"]))
