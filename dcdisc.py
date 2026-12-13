"""Dreamcast disc reading: GDI, Redump CUE/BIN and CHD, the IP.BIN header, ISO9660 files.

A GD-ROM has a low-density area (LBA 0..) and a high-density area that starts at LBA 45000.
The game lives in the high-density area: its first 16 sectors are IP.BIN (the boot header),
and an ISO9660 file system follows whose sector numbers count from the start of the disc.
"""
import lzma
import re
import struct
import zlib
from collections import OrderedDict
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

    def read_audio(self, first, count):
        """count sectors of an audio track as 2352-byte CD audio: 16-bit little-endian stereo."""
        with open(self.path, "rb") as f:
            f.seek(self.offset + first * self.sector_size)
            return f.read(count * self.sector_size)

    def read_user(self, first, count):
        """User data (2048 bytes each) of count sectors, starting count sectors into the track."""
        out = bytearray()
        skip = 16 if self.sector_size == 2352 else 0     # sync + header (mode 1)
        with open(self.path, "rb") as f:
            for i in range(count):
                f.seek(self.offset + (first + i) * self.sector_size + skip)
                out += f.read(2048)
        return bytes(out)


# ---------------------------------------------------------------- CHD (MAME compressed disc images)
CD_FRAME = 2448          # 2352 bytes of sector + 96 bytes of subcode
CD_SECTOR = 2352
CD_SUBCODE = 96


class _Bits:
    """Most-significant-bit-first bit reader."""

    def __init__(self, data):
        self.data, self.pos = data, 0

    def read(self, n):
        v = 0
        for _ in range(n):
            byte = self.data[self.pos >> 3] if (self.pos >> 3) < len(self.data) else 0
            v = (v << 1) | ((byte >> (7 - (self.pos & 7))) & 1)
            self.pos += 1
        return v


class _Huffman:
    """The canonical Huffman decoder CHD uses for its compressed hunk map."""

    def __init__(self, bits, numcodes=16, maxbits=8):
        nb = 5 if maxbits >= 16 else 4 if maxbits >= 8 else 3
        lengths, i = [0] * numcodes, 0
        while i < numcodes:
            v = bits.read(nb)
            if v != 1:
                lengths[i] = v; i += 1
            else:
                v = bits.read(nb)
                if v == 1:
                    lengths[i] = 1; i += 1
                else:
                    rep = bits.read(nb) + 3
                    for _ in range(rep):
                        if i < numcodes:
                            lengths[i] = v; i += 1
        histo = [0] * 33
        for l in lengths:
            histo[l] += 1
        start = 0
        for ln in range(32, 0, -1):
            nxt = (start + histo[ln]) >> 1
            if ln != 1 and nxt * 2 != start + histo[ln]:
                raise DiscError("CHD: damaged hunk map")
            histo[ln] = start
            start = nxt
        self.codes = {}
        for sym, l in enumerate(lengths):
            if l:
                self.codes[(l, histo[l])] = sym
                histo[l] += 1
        self.maxbits = maxbits

    def decode(self, bits):
        code = 0
        for l in range(1, self.maxbits + 1):
            code = (code << 1) | bits.read(1)
            if (l, code) in self.codes:
                return self.codes[(l, code)]
        raise DiscError("CHD: damaged hunk map")


class Chd:
    """Read-only CHD v5 file with CD codecs (cdlz, cdzl; cdfl is only used for audio)."""

    def __init__(self, path):
        self.path = Path(path)
        self.f = open(self.path, "rb")
        h = self.f.read(124)
        if h[:8] != b"MComprHD":
            raise DiscError("Not a CHD file")
        ver = struct.unpack(">I", h[12:16])[0]
        if ver != 5:
            raise DiscError("CHD version %d is not supported (convert it with: chdman copy)" % ver)
        self.codecs = [h[16 + 4 * i:20 + 4 * i] for i in range(4)]
        self.logical, self.mapoff, self.metaoff = struct.unpack(">QQQ", h[32:56])
        self.hunkbytes, self.unitbytes = struct.unpack(">II", h[56:64])
        if any(h[104:124]):
            raise DiscError("This CHD needs a parent CHD file, which is not supported")
        self.hunks = (self.logical + self.hunkbytes - 1) // self.hunkbytes
        self.frames_per_hunk = self.hunkbytes // CD_FRAME
        self._map()
        self.cache = OrderedDict()

    def metadata(self):
        out, off = [], self.metaoff
        while off:
            self.f.seek(off)
            tag, lf, nxt = struct.unpack(">4sIQ", self.f.read(16))
            out.append((tag.decode("ascii", "replace"), self.f.read(lf & 0xFFFFFF).rstrip(b"\0").decode("ascii", "replace")))
            off = nxt
        return out

    def _map(self):
        f = self.f
        if self.codecs[0] == b"\0\0\0\0":          # uncompressed map: 4-byte entries
            f.seek(self.mapoff)
            raw = f.read(4 * self.hunks)
            self.map = [(4, struct.unpack_from(">I", raw, 4 * i)[0] * self.hunkbytes, self.hunkbytes)
                        for i in range(self.hunks)]
            return
        f.seek(self.mapoff)
        mh = f.read(16)
        mapbytes = struct.unpack(">I", mh[0:4])[0]
        firstoffs = int.from_bytes(mh[4:10], "big")
        lengthbits, selfbits, parentbits = mh[12], mh[13], mh[14]
        bits = _Bits(f.read(mapbytes))
        huff = _Huffman(bits)
        types, last, rep = [], 0, 0
        for _ in range(self.hunks):
            if rep:
                types.append(last); rep -= 1
                continue
            v = huff.decode(bits)
            if v == 7:                        # RLE small
                types.append(last); rep = 2 + huff.decode(bits)
            elif v == 8:                      # RLE large
                types.append(last)
                rep = 2 + 16 + (huff.decode(bits) << 4)
                rep += huff.decode(bits)
            else:
                types.append(v); last = v
        cur, last_self, last_parent = firstoffs, 0, 0
        self.map = []
        for n, t in enumerate(types):
            if t <= 3:                        # compressed with codec t
                length = bits.read(lengthbits); bits.read(16)
                self.map.append((t, cur, length)); cur += length
            elif t == 4:                      # stored uncompressed
                bits.read(16)
                self.map.append((4, cur, self.hunkbytes)); cur += self.hunkbytes
            elif t == 5:                      # copy of another hunk
                last_self = bits.read(selfbits)
                self.map.append((5, last_self, 0))
            elif t == 6:
                last_parent = bits.read(parentbits)
                self.map.append((6, last_parent, 0))
            elif t in (9, 10):                # self, same or next as last time
                if t == 10:
                    last_self += 1
                self.map.append((5, last_self, 0))
            elif t in (11, 12, 13):
                if t == 11:
                    last_parent = n * self.hunkbytes // self.unitbytes
                elif t == 13:
                    last_parent += self.hunkbytes // self.unitbytes
                self.map.append((6, last_parent, 0))
            else:
                raise DiscError("CHD: unknown hunk type %d" % t)

    def _base(self, codec, data, size):
        if codec == b"cdlz":
            # LZMA as MAME writes it: level 9, lc=3 lp=0 pb=2, no end marker
            d = lzma.LZMADecompressor(lzma.FORMAT_RAW, filters=[{"id": lzma.FILTER_LZMA1, "dict_size": 1 << 24,
                                                                  "lc": 3, "lp": 0, "pb": 2}])
            return d.decompress(data, max_length=size)
        if codec == b"cdzl":
            return zlib.decompressobj(-15).decompress(data, size)
        if codec == b"cdzs":
            from compression import zstd
            return zstd.decompress(data)[:size]
        raise DiscError("CHD codec %s is not supported for data sectors" % codec.decode("ascii", "replace"))

    def hunk(self, n):
        if n in self.cache:
            self.cache.move_to_end(n)
            return self.cache[n]
        t, off, length = self.map[n]
        if t == 5:
            data = self.hunk(off)
        elif t == 6:
            raise DiscError("This CHD needs its parent CHD file")
        else:
            self.f.seek(off)
            src = self.f.read(length)
            if t == 4:
                data = src
            else:
                data = self._cd_hunk(self.codecs[t], src)
        self.cache[n] = data
        if len(self.cache) > 64:
            self.cache.popitem(last=False)
        return data

    def _cd_hunk(self, codec, src):
        if codec not in (b"cdlz", b"cdzl", b"cdfl", b"cdzs"):
            raise DiscError("CHD codec %s is not supported" % codec.decode("ascii", "replace"))
        frames = self.frames_per_hunk
        ecc_bytes = (frames + 7) // 8
        clen_bytes = 2 if self.hunkbytes < 65536 else 3
        base_len = int.from_bytes(src[ecc_bytes:ecc_bytes + clen_bytes], "big")
        hdr = ecc_bytes + clen_bytes
        if codec == b"cdfl":
            # audio: FLAC frames from the hunk's first byte (no header, no length field)
            return self._flac_hunk(src)
        sectors = self._base(codec, src[hdr:hdr + base_len], frames * CD_SECTOR)
        if len(sectors) < frames * CD_SECTOR:
            raise DiscError("CHD: a hunk did not decompress completely")
        out = bytearray(self.hunkbytes)
        for i in range(frames):
            out[i * CD_FRAME:i * CD_FRAME + CD_SECTOR] = sectors[i * CD_SECTOR:(i + 1) * CD_SECTOR]
        return bytes(out)

    def _flac_hunk(self, src):
        """A cdfl hunk: raw FLAC frames (44.1 kHz stereo 16-bit) then the zlib'd subcode, which is skipped.
        Decoded with the flac or ffmpeg program; sector bytes come back big-endian, as CHD stores audio."""
        frames = self.frames_per_hunk
        nsamp = frames * CD_SECTOR // 4
        block = frames * CD_SECTOR // 4
        while block > 4096:
            block //= 2
        info = struct.pack(">HH", block, block) + b"\0" * 6
        bits = (44100 << 44) | (1 << 41) | (15 << 36) | nsamp     # rate 20, channels-1 3, bps-1 5, samples 36
        info += bits.to_bytes(8, "big") + b"\0" * 16
        stream = b"fLaC" + bytes([0x80, 0, 0, 34]) + info + src
        pcm = _run_flac(stream)
        if pcm is None:
            return bytes(self.hunkbytes)
        pcm = pcm[:nsamp * 4].ljust(nsamp * 4, b"\0")
        be = bytearray(len(pcm))
        be[0::2], be[1::2] = pcm[1::2], pcm[0::2]                   # little -> big endian
        out = bytearray(self.hunkbytes)
        for i in range(frames):
            out[i * CD_FRAME:i * CD_FRAME + CD_SECTOR] = be[i * CD_SECTOR:(i + 1) * CD_SECTOR]
        return bytes(out)

    def frame(self, n):
        h, i = divmod(n, self.frames_per_hunk)
        d = self.hunk(h)
        return d[i * CD_FRAME:(i + 1) * CD_FRAME]


_flac_tool = None


def _run_flac(stream):
    """Decode a FLAC stream to raw little-endian 16-bit PCM with whichever decoder is installed."""
    global _flac_tool
    import shutil
    import subprocess
    if _flac_tool is None:
        _flac_tool = shutil.which("flac") and "flac" or shutil.which("ffmpeg") and "ffmpeg" or ""
    if _flac_tool == "flac":
        cmd = ["flac", "-d", "-s", "-F", "-c", "--force-raw-format", "--endian=little", "--sign=signed", "-"]
    elif _flac_tool == "ffmpeg":
        cmd = ["ffmpeg", "-v", "quiet", "-f", "flac", "-i", "pipe:0", "-f", "s16le", "pipe:1"]
    else:
        return None
    import dc_build                                   # the system's environment, outside the studio's AppImage
    r = subprocess.run(cmd, input=stream, capture_output=True, env=dc_build.host_env())
    return r.stdout or None


class ChdTrack:
    """A track inside a CHD: frames start at chd_frame; MODE1_RAW sectors carry 2048 bytes at +16."""

    def __init__(self, chd, number, lba, kind, frames, chd_frame, sector_size):
        self.chd, self.number, self.lba, self.kind = chd, number, lba, kind
        self.sectors, self.chd_frame, self.sector_size = frames, chd_frame, sector_size
        self.path = chd.path

    def __repr__(self):
        return "ChdTrack(%d lba=%d %s frames=%d at %d)" % (self.number, self.lba, self.kind, self.sectors, self.chd_frame)

    def read_user(self, first, count):
        skip = 16 if self.sector_size == 2352 else 0
        out = bytearray()
        for i in range(count):
            fr = self.chd.frame(self.chd_frame + first + i)
            out += fr[skip:skip + 2048]
        return bytes(out)

    def read_audio(self, first, count):
        """count sectors of an audio track as 2352-byte CD audio: 16-bit little-endian stereo."""
        out = bytearray()
        for i in range(count):
            out += self.chd.frame(self.chd_frame + first + i)[:CD_SECTOR]
        swapped = bytearray(len(out))
        swapped[0::2], swapped[1::2] = out[1::2], out[0::2]            # CHD keeps audio big-endian
        return bytes(swapped)


class Disc:
    def __init__(self, path):
        self.path = Path(path)
        ext = self.path.suffix.lower()
        if ext == ".gdi":
            self.tracks = self._gdi()
        elif ext == ".cue":
            self.tracks = self._cue()
        elif ext == ".chd":
            self.tracks = self._chd()
        else:
            raise DiscError("Unsupported disc format %s (use .gdi, .cue or .chd)" % ext)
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

    def _chd(self):
        """GD-ROM CHD: tracks follow each other from LBA 0 (track 3 starts at 45000); in the file
        each track's frames are padded to a multiple of 4."""
        chd = Chd(self.path)
        meta = [m for t, m in chd.metadata() if t in ("CHGD", "CHT2", "CHTR")]
        if not meta:
            raise DiscError("This CHD has no CD/GD-ROM track list")
        tracks, lba, frame = [], 0, 0
        for m in meta:
            kv = dict(re.findall(r"(\w+):(\S+)", m))
            frames = int(kv.get("FRAMES", 0))
            typ = kv.get("TYPE", "")
            kind = "audio" if typ == "AUDIO" else "data"
            size = 2048 if typ.endswith("MODE1") and not typ.endswith("RAW") else 2352
            tracks.append(ChdTrack(chd, int(kv.get("TRACK", len(tracks) + 1)), lba, kind, frames, frame, size))
            lba += frames
            frame += (frames + 3) & ~3
        return tracks

    # ---------------------------------------------------------------- sectors
    def read_sector(self, lba):
        """2048 bytes of user data at an absolute disc LBA."""
        data = self.read(lba, 2048)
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
            out += t.read_user(lba - t.lba, run)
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
