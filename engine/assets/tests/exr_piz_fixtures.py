#!/usr/bin/env python3
# Writes the PIZ fixtures of assets.textures.hdr_exr (fixtures/exr_piz*.exr), each with its uncompressed twin, and the malformed
# seed of the fuzz harness assets_exr. Run from anywhere: python3 exr_piz_fixtures.py
# The PIZ encoder is adapted from ImfHuf.cpp and ImfWav.cpp of OpenEXR v3.5.5, BSD-3-Clause, Copyright (c) Contributors to the
# OpenEXR Project (docs/licensing/third-party/OpenEXR-LICENSE.txt).
import heapq
import os
import struct

HERE = os.path.dirname(os.path.abspath(__file__))
FIXTURES = os.path.join(HERE, "fixtures")
SEEDS = os.path.normpath(os.path.join(HERE, "..", "..", "..", "tools", "fuzz", "seeds", "assets_exr"))
HALF, FLOAT, UINT = 1, 2, 0


class Bits:
    # most significant bit first, the last byte padded with zeros
    def __init__(self):
        self.value, self.count = 0, 0

    def put(self, v, n):
        self.value, self.count = (self.value << n) | v, self.count + n

    def bytes(self):
        pad = -self.count % 8
        return (self.value << pad).to_bytes((self.count + pad) // 8, "big")


def pair14(a, b):
    a, b = a - 65536 * (a >> 15), b - 65536 * (b >> 15)
    return ((a + b) >> 1) & 0xFFFF, (a - b) & 0xFFFF


def pair16(a, b):
    a = (a + 0x8000) & 0xFFFF
    m, d = (a + b) >> 1, a - b
    return ((m + 0x8000) & 0xFFFF if d < 0 else m), d & 0xFFFF


def wavelet(v, start, nx, ox, ny, oy, wide):
    # averages and differences of 2 x 2 cells, level by level, in place; a last odd column or row pairs up along the other axis
    pair = pair16 if wide else pair14
    p, p2 = 1, 2
    while p2 <= min(nx, ny):
        y = 0
        while y + p2 <= ny:
            x = 0
            while x + p2 <= nx:
                i00 = start + y * oy + x * ox
                i01, i10, i11 = i00 + p * ox, i00 + p * oy, i00 + p * ox + p * oy
                a, b = pair(v[i00], v[i01])
                c, d = pair(v[i10], v[i11])
                v[i00], v[i10] = pair(a, c)
                v[i01], v[i11] = pair(b, d)
                x += p2
            if nx & p:
                i = start + y * oy + x * ox
                v[i], v[i + p * oy] = pair(v[i], v[i + p * oy])
            y += p2
        if ny & p:
            x = 0
            while x + p2 <= nx:
                i = start + y * oy + x * ox
                v[i], v[i + p * ox] = pair(v[i], v[i + p * ox])
                x += p2
        p, p2 = p2, p2 * 2


def code_lengths(count):
    heap = [(n, s, [s]) for s, n in sorted(count.items())]
    heapq.heapify(heap)
    length = dict.fromkeys(count, 0)
    while len(heap) > 1:
        n1, s1, m1 = heapq.heappop(heap)
        n2, s2, m2 = heapq.heappop(heap)
        for s in m1 + m2:
            length[s] += 1
        heapq.heappush(heap, (n1 + n2, min(s1, s2), m1 + m2))
    assert max(length.values()) <= 58
    return length


def canonical(length):
    # the longest codes count up from 0, each shorter length goes on at half the end of the length below
    count = [0] * 59
    for n in length.values():
        count[n] += 1
    first, code = [0] * 59, 0
    for n in range(58, 0, -1):
        first[n], code = code, (code + count[n]) >> 1
    codes = {}
    for s in sorted(length):
        codes[s] = first[length[s]]
        first[length[s]] += 1
    return codes


def huffman(values):
    count = {}
    for v in values:
        count[v] = count.get(v, 0) + 1
    first, run = min(count), max(count) + 1  # the run symbol follows the largest value
    count[run] = 1
    length = code_lengths(count)
    codes = canonical(length)
    table = Bits()
    s = first
    while s <= run:
        if length.get(s, 0) != 0:
            table.put(length[s], 6)
            s += 1
            continue
        zeros = 1
        while zeros < 261 and length.get(s + zeros, 0) == 0:
            zeros += 1
        if zeros >= 6:
            table.put(63, 6)
            table.put(zeros - 6, 8)
        else:
            table.put(59 + zeros - 2 if zeros >= 2 else 0, 6)
        s += zeros
    data = Bits()
    i = 0
    while i < len(values):
        s, n = values[i], 1
        while i + n < len(values) and values[i + n] == s and n < 256:
            n += 1
        if length[s] + length[run] + 8 < length[s] * (n - 1):
            data.put(codes[s], length[s])
            data.put(codes[run], length[run])
            data.put(n - 1, 8)
        else:
            for _ in range(n):
                data.put(codes[s], length[s])
        i += n
    t = table.bytes()
    return struct.pack("<5I", first, run, len(t), data.count, 0) + t + data.bytes()


def piz(rows, words, w):
    # rows[y][c]: the 16-bit words of channel c on line y; returns the block and whether its wavelet ran on 16 bits
    v, starts = [], []
    for c in range(len(words)):
        starts.append(len(v))
        for row in rows:
            v.extend(row[c])
    present = sorted(set(v) | {0})
    index = {x: k for k, x in enumerate(present)}
    v = [index[x] for x in v]
    wide = len(present) - 1 >= 1 << 14
    for c, n in enumerate(words):
        for j in range(n):
            wavelet(v, starts[c] + j, w, n, len(rows), w * n, wide)
    bitmap = bytearray(8192)
    for x in present[1:]:
        bitmap[x >> 3] |= 1 << (x & 7)
    used = [i for i in range(8192) if bitmap[i]]
    low, high = (used[0], used[-1]) if used else (8191, 0)
    coded = huffman(v)
    return struct.pack("<HH", low, high) + (bytes(bitmap[low:high + 1]) if used else b"") + struct.pack("<i", len(coded)) + coded, wide


def exr(channels, w, rows, compression):
    # channels: (name, type) in alphabetical order; returns the file, for PIZ which blocks ran on 16 bits, and where the offset table is
    def attr(name, kind, value):
        return name.encode() + b"\0" + kind.encode() + b"\0" + struct.pack("<i", len(value)) + value

    h = len(rows)
    words = [1 if t == HALF else 2 for _, t in channels]
    window = struct.pack("<4i", 0, 0, w - 1, h - 1)
    head = struct.pack("<II", 20000630, 2)
    head += attr("channels", "chlist", b"".join(n.encode() + b"\0" + struct.pack("<iB3xii", t, 0, 1, 1) for n, t in channels) + b"\0")
    head += attr("compression", "compression", bytes([compression])) + attr("dataWindow", "box2i", window) + attr("displayWindow", "box2i", window)
    head += attr("lineOrder", "lineOrder", b"\0") + attr("pixelAspectRatio", "float", struct.pack("<f", 1.0))
    head += attr("screenWindowCenter", "v2f", struct.pack("<2f", 0.0, 0.0)) + attr("screenWindowWidth", "float", struct.pack("<f", 1.0)) + b"\0"
    step = 32 if compression == 4 else 1
    chunks, wide = [], []
    for y in range(0, h, step):
        block = rows[y:y + step]
        data = b"".join(struct.pack("<%dH" % len(line), *line) for row in block for line in row)
        if compression == 4:
            packed, w16 = piz(block, words, w)
            assert len(packed) < len(data), "a block that does not shrink is stored raw and tests nothing"
            data = packed
            wide.append(w16)
        chunks.append(struct.pack("<ii", y, len(data)) + data)
    at = len(head) + 8 * len(chunks)
    table = b""
    for c in chunks:
        table += struct.pack("<Q", at)
        at += len(c)
    return head + table + b"".join(chunks), wide, len(head)


def split(fmt, value):
    low, high = struct.unpack("<HH", struct.pack(fmt, value))
    return [low, high]


def half_rows(w, h):
    # B, G, R: 32 lines of distinct values (more than 16384 in the block), then a ramp, one value and noise
    rows, state = [], 12345
    for y in range(h):
        if y < 32:
            rows.append([[1000 + (c * 32 + y) * w + x for x in range(w)] for c in range(3)])
            continue
        noise = []
        for _ in range(w):
            state = (state * 1103515245 + 12345) & 0x7FFFFFFF
            noise.append(0x3000 + (state >> 16 & 0x3FF))
        rows.append([[0x3800 + x for x in range(w)], [0x3C00] * w, noise])
    return rows


def mixed_rows(w, h):
    # A FLOAT, B HALF, G UINT, R FLOAT: the two words of a 32-bit sample lie side by side; values close together keep the bitmap short
    rows = []
    for y in range(h):
        a = [word for x in range(w) for word in split("<f", 1.0 + 0.25 * (x % 4) + y)]
        b = [0x3C00 + x // 2 + y for x in range(w)]
        g = [word for x in range(w) for word in split("<I", 0x3E003D00 + (y << 16) + x // 3)]
        r = [word for x in range(w) for word in split("<f", 1.0 + 0.5 * x + y)]
        rows.append([a, b, g, r])
    return rows


def write(path, data):
    with open(path, "wb") as f:
        f.write(data)
    print("%s: %d bytes" % (os.path.relpath(path, HERE), len(data)))


def main():
    half = [("B", HALF), ("G", HALF), ("R", HALF)]
    rows = half_rows(171, 37)
    data, wide, _ = exr(half, 171, rows, 4)
    assert wide == [True, False], "the first block runs the 16-bit wavelet, the second the 14-bit one"
    write(os.path.join(FIXTURES, "exr_piz.exr"), data)
    write(os.path.join(FIXTURES, "exr_piz_none.exr"), exr(half, 171, rows, 0)[0])
    mixed = [("A", FLOAT), ("B", HALF), ("G", UINT), ("R", FLOAT)]
    rows = mixed_rows(23, 11)
    data, _, table = exr(mixed, 23, rows, 4)
    write(os.path.join(FIXTURES, "exr_piz_mixed.exr"), data)
    write(os.path.join(FIXTURES, "exr_piz_mixed_none.exr"), exr(mixed, 23, rows, 0)[0])
    # the seed: the mixed file with 16 bits fewer than its values need, refused after every stage has run
    chunk = struct.unpack_from("<Q", data, table)[0]
    low, high = struct.unpack_from("<HH", data, chunk + 8)
    bits = chunk + 8 + 4 + (high - low + 1 if low <= high else 0) + 4 + 12
    seed = bytearray(data)
    struct.pack_into("<I", seed, bits, struct.unpack_from("<I", data, bits)[0] - 16)
    os.makedirs(SEEDS, exist_ok=True)
    write(os.path.join(SEEDS, "piz_short_bits.exr"), bytes(seed))


if __name__ == "__main__":
    main()
