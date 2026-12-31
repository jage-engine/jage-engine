"""An independent inflater for the engine's PNG streams (manual 10): Python's zlib reads what encode_png wrote.

png_zlib.py <stem> [--farthest N] [--longest N] [--optional]

<stem>.png's IDAT, inflated by zlib, must equal <stem>.rows, the filtered rows the engine deflated, and every chunk's CRC must be
zlib.crc32's. --farthest and --longest decode the stream's fixed-Huffman block here as well and require its farthest match distance
and its longest match length. --optional exits 77 (skipped) when the files are absent: no native GPU rendered the frame.
"""
import os
import struct
import sys
import zlib

LEN_BASE = [3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258]
LEN_EXTRA = [0] * 8 + [1] * 4 + [2] * 4 + [3] * 4 + [4] * 4 + [5] * 4 + [0]
DIST_BASE = [1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
             8193, 12289, 16385, 24577]
DIST_EXTRA = [0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13]


def chunks(png):
    if png[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("no PNG signature")
    at = 8
    while at < len(png):
        size, = struct.unpack(">I", png[at:at + 4])
        body = png[at + 4:at + 8 + size]
        crc, = struct.unpack(">I", png[at + 8 + size:at + 12 + size])
        if zlib.crc32(body) != crc:
            raise ValueError(f"chunk {body[:4]!r}: the CRC is not zlib's")
        yield body[:4], body[4:]
        at += 12 + size


def matches(stream):
    """The farthest distance and the longest length of the matches in a zlib stream of fixed-Huffman blocks (RFC 1951, 3.2.6)."""
    data, pos = stream[2:], 0

    def get(n):  # extra bits and header fields: least significant bit first
        nonlocal pos
        v = 0
        for i in range(n):
            v |= ((data[pos >> 3] >> (pos & 7)) & 1) << i
            pos += 1
        return v

    def code(n):  # Huffman codes: most significant bit first
        v = 0
        for _ in range(n):
            v = (v << 1) | get(1)
        return v

    farthest = longest = 0
    while True:
        final, kind = get(1), get(2)
        if kind != 1:
            raise ValueError(f"block type {kind}: the engine writes fixed Huffman")
        while True:
            c = code(7)
            if c <= 0x17:
                sym = 256 + c
            else:
                c = (c << 1) | get(1)
                if 0x30 <= c <= 0xBF:
                    sym = c - 0x30
                elif 0xC0 <= c <= 0xC7:
                    sym = 280 + c - 0xC0
                else:
                    sym = 144 + ((c << 1) | get(1)) - 0x190
            if sym == 256:
                break
            if sym < 256:
                continue
            length = LEN_BASE[sym - 257] + get(LEN_EXTRA[sym - 257])
            d = code(5)
            distance = DIST_BASE[d] + get(DIST_EXTRA[d])
            farthest, longest = max(farthest, distance), max(longest, length)
        if final:
            return farthest, longest


def main(argv):
    stem, want = argv[0], {}
    optional = "--optional" in argv
    for flag in ("--farthest", "--longest"):
        if flag in argv:
            want[flag] = int(argv[argv.index(flag) + 1])
    if not os.path.exists(stem + ".png") and optional:
        print(f"skipped: no {stem}.png (no native GPU rendered it)")
        return 77
    with open(stem + ".png", "rb") as f:
        png = f.read()
    with open(stem + ".rows", "rb") as f:
        rows = f.read()
    try:
        stream = b"".join(body for kind, body in chunks(png) if kind == b"IDAT")
        inflated = zlib.decompress(stream)
    except (ValueError, zlib.error) as e:
        print(f"FAIL {stem}.png: {e}")
        return 1
    if inflated != rows:
        at = next((i for i, (x, y) in enumerate(zip(inflated, rows)) if x != y), min(len(inflated), len(rows)))
        print(f"FAIL {stem}.png: zlib inflates {len(inflated)} bytes, the filtered rows are {len(rows)}, first difference at {at}")
        return 1
    print(f"{stem}.png: zlib inflates its {len(stream)} bytes of IDAT to the {len(rows)} filtered bytes")
    if want:
        farthest, longest = matches(stream)
        print(f"the stream's farthest match {farthest}, its longest {longest}")
        if want.get("--farthest", farthest) != farthest or want.get("--longest", longest) != longest:
            print(f"FAIL {stem}.png: wanted the farthest match {want.get('--farthest')} and the longest {want.get('--longest')}")
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
