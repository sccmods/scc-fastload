"""page_index.py <out.idx> <epck>...
Writes the LZX page list of each LEAD EPCK archive for tests/bench.cpp:
  per archive: u32 pathlen, path bytes (utf-8), u32 count, then count x (u32 offset, u32 stored, u32 flags, u32 expected)
Only pages with flag 2 (XMem LZX) are written."""
import sys, struct, zlib

def index(raw):
    p = 0
    def u8():
        nonlocal p; v = raw_t[p]; p += 1; return v
    def u32():
        nonlocal p; v = struct.unpack_from("<I", raw_t, p)[0]; p += 4; return v
    def cidx():  # Unreal compact index
        nonlocal p
        b0 = raw_t[p]; p += 1
        v = b0 & 0x3F
        if b0 & 0x40:
            sh = 6
            while True:
                b = raw_t[p]; p += 1
                v |= (b & 0x7F) << sh; sh += 7
                if not b & 0x80: break
        return -v if b0 & 0x80 else v
    raw_t = raw
    assert raw[:4] == b"EPCK"
    p = 4
    block, size, directory = u32(), u32(), u32(); flags = u8(); start = p
    if flags & 0x80:
        skip, ts, cs = u32(), u32(), u32()
        t = raw[p:p + (cs or ts)]
        raw_t = zlib.decompress(t) if cs else t
        p = 0; off = start + skip + 12
    else:
        p = directory - 4; off = start
    n = cidx(); out = []
    for i in range(n):
        ss, pf = cidx(), u8()
        if flags & 0x30: u32(); u32()
        exp = min(block, size - i * block); ss = ss or exp
        if pf & 3 == 2: out.append((off, ss, pf, exp))
        off += ss
    return out

with open(sys.argv[1], "wb") as f:
    total = 0
    for path in sys.argv[2:]:
        try:
            pages = index(open(path, "rb").read())
        except Exception as e:
            print(f"skip {path}: {e}"); continue
        b = path.encode()
        f.write(struct.pack("<I", len(b)) + b + struct.pack("<I", len(pages)))
        for pg in pages: f.write(struct.pack("<4I", *pg))
        total += len(pages)
    print(f"{total} LZX pages")
