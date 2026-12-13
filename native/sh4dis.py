"""Tiny SH-4 lister for the boot program: python3 sh4dis.py <boot.bin> <addr> [count] [--base 0x8C010000]"""
import struct, sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sh4ops

def lst(data, base, addr, count):
    for k in range(count):
        a = addr + 2 * k
        if not base <= a < base + len(data) - 1:
            break
        op = struct.unpack_from("<H", data, a - base)[0]
        d = sh4ops.decode(op)
        name, f = (d[0], d[3]) if d else ("???", {})
        extra = ""
        if name in ("movl_pc", "mova"):
            ea = (a & ~3) + 4 + f["d"] * 4
            if base <= ea < base + len(data) - 3:
                extra = "  ; [%08x] = %08x" % (ea, struct.unpack_from("<I", data, ea - base)[0])
        elif name == "movw_pc":
            ea = a + 4 + f["d"] * 2
            extra = "  ; [%08x] = %04x" % (ea, struct.unpack_from("<H", data, ea - base)[0])
        elif name in ("bt", "bf", "bts", "bfs"):
            d8 = f["d"] - 256 if f["d"] & 0x80 else f["d"]
            extra = "  -> %08x" % (a + 4 + d8 * 2)
        elif name in ("bra", "bsr"):
            d12 = f["d"] - 4096 if f["d"] & 0x800 else f["d"]
            extra = "  -> %08x" % (a + 4 + d12 * 2)
        fs = " ".join("%s=%d" % kv for kv in sorted(f.items()))
        print("%08x  %04x  %-10s %-16s%s" % (a, op, name, fs, extra))

if __name__ == "__main__":
    base = 0x8C010000
    if "--base" in sys.argv:
        i = sys.argv.index("--base"); base = int(sys.argv[i + 1], 16); del sys.argv[i:i + 2]
    data = open(sys.argv[1], "rb").read()
    lst(data, base, int(sys.argv[2], 16), int(sys.argv[3]) if len(sys.argv) > 3 else 40)
