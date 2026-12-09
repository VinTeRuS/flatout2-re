#!/usr/bin/env python3
"""FlatOut 2 bfs1 archive tool.  bfs.py list ARCH... | extract OUTDIR ARCH... | pack OUT.bfs DIR  (later archives override earlier ones)
Layout: 'bfs1', ver, u32 hdrlen (bit31 = ?), u32 nfiles, u32 997 (hash size), 997 x (entry offset, count),
        S=0x14+997*8: 5 u32 (entries/offsets/lens/tree/bits, rel S): u32 byte offsets, u16 lens, int16 huffman tree, bitstream (LSB first), entries:
        u8 flags, u8 nparts, u16, u32 data offset, u32 usize, u32 csize, u32 crc, u16 dir id, u16 name id, u32 parts[nparts]."""
import struct, sys, os, zlib

def load(path):
    f = open(path, 'rb'); hd = f.read(16)
    assert hd[:4] == b'bfs1'
    hl = struct.unpack('<I', hd[8:12])[0] & 0x7fffffff
    f.seek(0); h = f.read((hl + 3) & ~3)
    nb = struct.unpack_from('<I', h, 0x10)[0]
    S = 0x14 + nb * 8
    d = struct.unpack_from('<5I', h, S)  # d[0]=entries, d[1]=bit offsets, d[2]=lengths, d[3]=tree, d[4]=bitstream
    n = (d[2] - d[1]) // 4
    offs = struct.unpack_from('<%dI' % n, h, S + d[1]); lens = struct.unpack_from('<%dH' % n, h, S + d[2])
    tree = struct.unpack_from('<%dh' % ((d[4] - d[3]) // 2), h, S + d[3]); bits = S + d[4]
    def string(i):
        p = offs[i] * 8; out = bytearray()
        for _ in range(lens[i]):
            e = 0; a = tree[0]
            while a >= 0:
                b = (h[bits + (p >> 3)] >> (p & 7)) & 1; p += 1
                e = e + 1 if b else a
                a = tree[e]
            out.append(a & 0xff)
        return out.decode('latin1')
    ents = []
    for k in range(nb):
        o, c = struct.unpack_from('<II', h, 0x14 + k * 8)
        for _ in range(c):
            fl, np_, _x, off, us, cs, crc, di, ni = struct.unpack_from('<BBHIIIIHH', h, o)
            ents.append((string(di) + '/' + string(ni), fl, off, us, cs))
            o += 0x18 + 4 * np_
    return f, ents

def read(f, e):
    _, fl, off, us, cs = e
    f.seek(off); raw = f.read(cs)
    return zlib.decompress(raw) if fl & 1 and cs != us else raw

def pack(out, root):
    """Write an uncompressed bfs1 archive of every file under ROOT (paths relative to ROOT, e.g. data/scripts/x.bed)."""
    files = []
    for dp, _, fn in os.walk(root):
        for n in sorted(fn):
            p = os.path.join(dp, n); files.append((os.path.relpath(p, root).replace(os.sep, '/').lower(), p))
    def H(s):
        s = s.encode(); n = len(s); step = (n >> 5) + 1; h = n; i = n
        while i >= step: h ^= ((h << 5) + (h >> 2) + s[i - 1]) & 0xffffffff; i -= step
        return h % 997
    strs = []; sid = {}
    def sidx(t):
        if t not in sid: sid[t] = len(strs); strs.append(t)
        return sid[t]
    def fix(lo, hi, base):  # returns cells with absolute jump targets
        if hi - lo == 1: return [lo - 256]
        m = (lo + hi) // 2; one = fix(m, hi, base + 1); zbase = base + 1 + len(one)
        return [zbase] + one + fix(lo, m, zbase)
    tree = fix(0, 256, 0)
    recs = []
    for name, p in files:
        d, n = name.rsplit('/', 1); recs.append((name, p, sidx(d), sidx(n)))
    bits = bytearray(); offs = []
    for t in strs:
        offs.append(len(bits)); acc = 0; nb = 0
        for ch in t.encode():  # leaf for byte ch: path of bits from root in the balanced tree
            lo, hi = 0, 256; path = []
            while hi - lo > 1:
                m = (lo + hi) // 2
                if ch >= m: path.append(1); lo = m
                else: path.append(0); hi = m
            for b in path:
                acc |= b << nb; nb += 1
                if nb == 8: bits.append(acc); acc = 0; nb = 0
        if nb: bits.append(acc)
    bits += b'\0' * 4
    lens = [len(t) for t in strs]
    buckets = [[] for _ in range(997)]
    for r in recs: buckets[H(r[0])].append(r)
    S = 0x14 + 997 * 8
    o_offs = 0x14; o_lens = o_offs + 4 * len(strs); o_tree = (o_lens + 2 * len(strs) + 3) & ~3
    o_bits = o_tree + 2 * len(tree); o_ents = (o_bits + len(bits) + 3) & ~3
    hdr_len = S + o_ents + 0x18 * len(recs)
    data_off = (hdr_len + 15) & ~15
    sizes = {r[0]: os.path.getsize(r[1]) for r in recs}
    pos = data_off; offmap = {}
    for r in recs: offmap[r[0]] = pos; pos += sizes[r[0]]
    h = bytearray(data_off)
    struct.pack_into('<6I', h, 0, 0x31736662, 0x20040505, hdr_len, len(recs), 997, 0)
    # entry table
    e = S + o_ents; bk = 0x14
    for k in range(997):
        struct.pack_into('<II', h, bk + 8 * k, e if buckets[k] else 0, len(buckets[k]))
        for r in buckets[k]:
            struct.pack_into('<BBHIIIIHH', h, e, 4, 0, 0, offmap[r[0]], sizes[r[0]], sizes[r[0]], 0, r[2], r[3]); e += 0x18
    struct.pack_into('<5I', h, S, o_ents, o_offs, o_lens, o_tree, o_bits)
    struct.pack_into('<%dI' % len(strs), h, S + o_offs, *offs); struct.pack_into('<%dH' % len(strs), h, S + o_lens, *lens)
    struct.pack_into('<%dh' % len(tree), h, S + o_tree, *tree); h[S + o_bits:S + o_bits + len(bits)] = bits
    with open(out, 'wb') as f:
        f.write(h)
        for r in recs: f.write(open(r[1], 'rb').read())

if __name__ == '__main__':
    cmd = sys.argv[1]
    if cmd == 'list':
        for a in sys.argv[2:]:
            for e in load(a)[1]: print('%s %02x %d %d %s' % (os.path.basename(a), e[1], e[3], e[4], e[0]))
    elif cmd == 'pack': pack(sys.argv[2], sys.argv[3])
    elif cmd == 'extract':
        out = sys.argv[2]
        for a in sys.argv[3:]:
            f, ents = load(a)
            for e in ents:
                p = os.path.join(out, e[0].replace('\\', '/')); os.makedirs(os.path.dirname(p), exist_ok=True)
                open(p, 'wb').write(read(f, e))
