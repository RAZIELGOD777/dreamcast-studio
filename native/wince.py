"""Dreamcast Studio: Windows CE games, build side. MIT licence.

A Windows CE Dreamcast disc boots Microsoft's kernel (0WINCEOS.BIN) and runs the game as a Windows CE
program (a PE .EXE). The native runtime does not run that kernel: it loads the .EXE itself and answers
the game's calls into the system DLLs (COREDLL, DDRAW, DSOUND, ...) with its own code (runtime/wince.c).

This module prepares that:
  - rom_exports(): ordinal -> name for each DLL in the disc's 0WINCEOS.BIN (the game imports most
    COREDLL functions by ordinal only; the names come from the kernel image's export tables);
  - load_pe(): the .EXE as a flat image at its base address, its entry point and its import slots.
Nothing from the kernel image is kept or run: only the names of its exports are read.
"""
import struct
from pathlib import Path

ROM_LOAD = 0x8C010000          # where the kernel image runs; the file has a 0x800 byte header first


class RomImage:
    """A Windows CE ROM image (romimage output), read for its module list and export names."""

    def __init__(self, data):
        self.d = data
        i = data.find(b"ECEC")
        if i < 0:
            raise ValueError("not a Windows CE ROM image (no ECEC signature)")
        # the signature sits 0x40 bytes into the image proper
        self.base = ROM_LOAD - (i - 0x40)
        romhdr = self.u32(ROM_LOAD + 0x44)
        f = struct.unpack_from("<17I2H3I", data, self.off(romhdr))
        self.nmods = f[4]
        toc = romhdr + struct.calcsize("<17I2H3I")
        self.mods = {}
        for k in range(self.nmods):
            _attr, _t1, _t2, _size, name, e32, o32, _load = struct.unpack_from("<8I", data, self.off(toc + 32 * k))
            self.mods[self.cstr(name).lower()] = (e32, o32)

    def off(self, a):
        o = a - self.base
        if not 0 <= o < len(self.d):
            raise ValueError("address %08x is outside the ROM image" % a)
        return o

    def u32(self, a):
        return struct.unpack_from("<I", self.d, self.off(a))[0]

    def cstr(self, a):
        o = self.off(a)
        return self.d[o:self.d.index(b"\0", o)].decode("latin1")

    def exports(self, dll):
        """{ordinal: name} of one module ('' for exports without a name); {} if it is not in the image."""
        m = self.mods.get(dll.lower())
        if not m:
            return {}
        e32, o32 = m
        objcnt = struct.unpack_from("<H", self.d, self.off(e32))[0]
        exp_rva = struct.unpack_from("<I", self.d, self.off(e32) + 28)[0]
        secs = [struct.unpack_from("<6I", self.d, self.off(o32) + 24 * k) for k in range(objcnt)]

        def r2a(rva):
            for vsize, srva, psize, dataptr, _real, flags in secs:
                if srva <= rva < srva + max(vsize, psize):
                    return None if flags & 0x2000 else dataptr + rva - srva    # 0x2000: compressed
            return None

        a = r2a(exp_rva) if exp_rva else None
        if a is None:
            return {}
        _c, _t, _ma, _mi, _nm, base, nf, nn, af, an, ao = struct.unpack_from("<2I2H7I", self.d, self.off(a))
        names = {}
        if nn and r2a(an) and r2a(ao):
            for k in range(nn):
                na = r2a(self.u32(r2a(an) + 4 * k))
                ordinal = struct.unpack_from("<H", self.d, self.off(r2a(ao) + 2 * k))[0] + base
                if na:
                    names[ordinal] = self.cstr(na)
        return {base + k: names.get(base + k, "") for k in range(nf)}


def rom_exports(os_bin):
    """{dll lower-case: {ordinal: name}} for every module of the kernel image (empty when unreadable)."""
    try:
        rom = RomImage(Path(os_bin).read_bytes())
    except (ValueError, OSError, struct.error):
        return {}
    out = {}
    for name in rom.mods:
        try:
            out[name] = rom.exports(name)
        except (ValueError, struct.error):
            out[name] = {}
    return out


class PE:
    """A Windows CE SH-4 program, loaded as the kernel would: sections at base + RVA."""

    def __init__(self, data):
        self.d = data
        pe = struct.unpack_from("<I", data, 0x3C)[0]
        if data[pe:pe + 4] != b"PE\0\0":
            raise ValueError("not a PE program")
        self.machine, nsec = struct.unpack_from("<HH", data, pe + 4)
        optsz = struct.unpack_from("<H", data, pe + 20)[0]
        opt = pe + 24
        self.entry_rva = struct.unpack_from("<I", data, opt + 16)[0]
        self.base = struct.unpack_from("<I", data, opt + 28)[0]
        self.image_size = struct.unpack_from("<I", data, opt + 56)[0]
        self.stack_reserve, self.stack_commit, self.heap_reserve, self.heap_commit = \
            struct.unpack_from("<4I", data, opt + 72)
        self.dirs = [struct.unpack_from("<II", data, opt + 96 + 8 * k) for k in range(16)]
        self.sections = []
        so = opt + optsz
        for k in range(nsec):
            name = data[so:so + 8].rstrip(b"\0").decode("latin1")
            vsize, rva, rsize, raw, = struct.unpack_from("<4I", data, so + 8)
            flags = struct.unpack_from("<I", data, so + 36)[0]
            self.sections.append((name, rva, vsize, raw, rsize, flags))
            so += 40

    @property
    def entry(self):
        return self.base + self.entry_rva

    def off(self, rva):
        for _n, srva, vsize, raw, rsize, _f in self.sections:
            if srva <= rva < srva + max(vsize, rsize):
                return raw + rva - srva if rva - srva < rsize else None
        return None

    def cstr(self, rva):
        o = self.off(rva)
        return self.d[o:self.d.index(b"\0", o)].decode("latin1")

    def image(self):
        """The program as it sits in memory from its base address (zero-filled .bss)."""
        size = max(rva + max(vsize, rsize) for _n, rva, vsize, _r, rsize, _f in self.sections)
        size = (size + 0xFFF) & ~0xFFF
        img = bytearray(size)
        img[0:min(0x1000, len(self.d))] = self.d[:0x1000]        # headers, as the loader maps them
        for _n, rva, vsize, raw, rsize, _f in self.sections:
            n = min(rsize, vsize) if vsize else rsize
            img[rva:rva + n] = self.d[raw:raw + n]
        return bytes(img)

    def imports(self, names=None):
        """[(slot address, dll, ordinal or None, name)]: the import address table the runtime fills."""
        names = names or {}
        out = []
        rva = self.dirs[1][0]
        if not rva:
            return out
        i = self.off(rva)
        while True:
            ilt, _t, _f, name_rva, iat = struct.unpack_from("<5I", self.d, i)
            if not name_rva:
                break
            dll = self.cstr(name_rva)
            table = names.get(dll.lower(), {})
            src = self.off(ilt or iat)
            k = 0
            while True:
                v = struct.unpack_from("<I", self.d, src + 4 * k)[0]
                if not v:
                    break
                if v & 0x80000000:
                    ordinal = v & 0xFFFF
                    nm = table.get(ordinal) or ""
                else:
                    ordinal = None
                    nm = self.cstr(v + 2)
                out.append((self.base + iat + 4 * k, dll, ordinal, nm))
                k += 1
            i += 20
        return out


def is_wince_pe(data):
    try:
        return data[:2] == b"MZ" and PE(data).machine in (0x1A6, 0x1A2, 0x1A3, 0x1A4)
    except (ValueError, struct.error):
        return False


def prepare(exe_path, os_bin, out_dir):
    """Write exe.bin (the loaded image), wince.txt (base, entry, stack) and imports.txt for the runtime.
    Returns the PE."""
    out_dir = Path(out_dir)
    pe = PE(Path(exe_path).read_bytes())
    names = rom_exports(os_bin) if os_bin and Path(os_bin).is_file() else {}
    (out_dir / "exe.bin").write_bytes(pe.image())
    (out_dir / "wince.txt").write_text(
        "# Windows CE program for the native runtime (written by wince.py)\n"
        "exe %s\nbase %08x\nentry %08x\nstack %08x\n" % (Path(exe_path).name, pe.base, pe.entry,
                                                         max(pe.stack_reserve, 0x10000)))
    with open(out_dir / "imports.txt", "w") as fh:
        fh.write("# import slot, DLL, ordinal (- when imported by name), function name\n")
        for slot, dll, ordinal, nm in pe.imports(names):
            fh.write("%08x %s %s %s\n" % (slot, dll.upper(), "-" if ordinal is None else ordinal, nm or "?"))
    return pe


if __name__ == "__main__":
    import sys
    if len(sys.argv) < 4:
        sys.exit("usage: wince.py <game.exe> <0WINCEOS.BIN> <out dir>")
    p = prepare(sys.argv[1], sys.argv[2], sys.argv[3])
    print("%s: base %08x, entry %08x, %d imports" % (sys.argv[1], p.base, p.entry, len(p.imports())))
