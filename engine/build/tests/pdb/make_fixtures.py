"""Writes the MSF 7.00 files build.pdb_paths reads: one set of streams in two block layouts, with a temp path added in three forms, and four malformed files; --big <file> writes a real-size one."""
import pathlib
import random
import struct
import sys

MAGIC = b"Microsoft C/C++ MSF 7.00\r\n\x1aDS\x00\x00\x00"
BLOCK = 512
NIL = None


def write_msf(path, streams, seed, stale, spare):
    rng = random.Random(seed)
    counts = [0 if s is NIL else (len(s) + BLOCK - 1) // BLOCK for s in streams]
    words = [len(streams)] + [0xFFFFFFFF if s is NIL else len(s) for s in streams]
    dir_bytes = 4 * (len(words) + sum(counts))
    dir_blocks = (dir_bytes + BLOCK - 1) // BLOCK
    total = 3 + sum(counts) + dir_blocks + 1 + spare
    free = list(range(3, total))
    rng.shuffle(free)
    placed = [[free.pop() for _ in range(n)] for n in counts]
    directory = [free.pop() for _ in range(dir_blocks)]
    block_map = free.pop()
    data = bytearray(total * BLOCK)
    for b in free:
        data[b * BLOCK:b * BLOCK + len(stale)] = stale
    for s, blocks in zip(streams, placed):
        for i, b in enumerate(blocks):
            chunk = s[i * BLOCK:(i + 1) * BLOCK]
            data[b * BLOCK:b * BLOCK + len(chunk)] = chunk
    body = b"".join(struct.pack("<I", w) for w in words) + b"".join(struct.pack("<I", b) for blocks in placed for b in blocks)
    for i, b in enumerate(directory):
        chunk = body[i * BLOCK:(i + 1) * BLOCK]
        data[b * BLOCK:b * BLOCK + len(chunk)] = chunk
    data[block_map * BLOCK:block_map * BLOCK + 4 * len(directory)] = b"".join(struct.pack("<I", b) for b in directory)
    data[0:56] = MAGIC + struct.pack("<IIIIII", BLOCK, 1, total, dir_bytes, 0, block_map)
    path.write_bytes(bytes(data))


def names(crossing):
    """A string table: a header, then zero-terminated strings; `crossing` starts 12 bytes before the first block's end."""
    head = b"\xfe\xef\xfe\xef\x01\x00\x00\x00"
    strings = [b"D:\\a\\_work\\1\\s\\src\\vctools\\crt\\vcstartup\\src\\misc\\cpu_disp.c", b"C:/Program Files/dotnet/sdk/Microsoft.NET.Publish.targets",
               b"C:\\ProgramData\\jage-native\\0123abcd\\pkg\\a;b[1]\\c.cs", b"C:\\Program Files\\dotnet\\", "C:\\Program Files\\Übersetzer\\names.cs".encode()]
    out = head + b"".join(s + b"\0" for s in strings)
    out += b"\x00\x81" * ((BLOCK - 12 - len(out)) // 2) + b"\x00" * ((BLOCK - 12 - len(out)) % 2)
    return out + crossing + b"\0" + b"\x02\x00\x00\x00"


def module(rng, paths):
    """A module stream: binary records, each with a zero-terminated path."""
    out = b""
    for p in paths:
        out += bytes(rng.getrandbits(8) & 0x9f for _ in range(rng.randint(20, 60))) + b"\x01\x11" + p + b"\0"
    return out


def big(path):
    """A real-size file of 8,433,664 bytes: one stream of nine paths, eight of them a printable run of 1 MiB each, in 4096-byte blocks."""
    global BLOCK
    BLOCK = 4096
    run = b"0123456789 abcdefghijklmnopqrstuvwxyz ABCDEFGHIJKLMNOPQRSTUVWXYZ \\ / . _ - " * 14000
    stream = b"\x01\x11C:\\short\\x.cs\0"
    for i in range(8):
        stream += b"\x01\x11C:\\long\\%d\\" % i + run[:1 << 20] + b"\0"
    write_msf(pathlib.Path(path), [b"\x00" * 8, stream], 1689, b"", 2)


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--big":
        big(sys.argv[2])
        return
    here = pathlib.Path(__file__).resolve().parent
    rng = random.Random(1689)
    crossing = b"C:\\ProgramData\\jage-native\\0123abcd\\obj\\Generated\\Entry.cs"
    m1 = module(rng, [b"C:\\ProgramData\\jage-native\\0123abcd\\obj\\JageGame.obj", b"C:\\ProgramData\\jage-native\\0123abcd\\JageGame.pdb"])
    m2 = module(rng, [b"D:\\a\\_work\\1\\s\\Intermediate\\vctools\\libcmt.nativeproj\\x64\\gs_report.obj", b"C:\\ProgramData\\jage-native\\0123abcd\\obj\\JageGame.obj"])
    temp = b"C:/Users/build/AppData/Local/Temp/jage-4242-1-dotnet/obj/JageGame.res"
    streams = [b"\x00" * 8, NIL, names(crossing), b"", m1, m2]
    write_msf(here / "layout_a.pdb", streams, 1, b"C:\\ProgramData\\jage-native\\0123abcd\\obj\\Gene", 3)
    # the other layout: the module streams swapped, other blocks, one free block more, other stale bytes in the free blocks
    write_msf(here / "layout_b.pdb", [streams[0], NIL, streams[2], b"", m2, m1], 2, b"C:\\ProgramData\\jage-native\\0123abcd\\obj\\JageG", 4)
    write_msf(here / "temp_slash.pdb", streams[:5] + [m2 + module(rng, [temp])], 1, b"", 3)
    write_msf(here / "temp_backslash.pdb", streams[:5] + [m2 + module(rng, [temp.replace(b"/", b"\\")])], 1, b"", 3)
    write_msf(here / "temp_utf8.pdb", streams[:5] + [m2 + module(rng, ["C:\\Users\\Jürgen\\AppData\\Local\\Temp\\jage-4242-1-dotnet\\a.obj".encode()])], 1, b"", 3)
    # malformed: a directory size past the file, a file cut short, a stream block past the block count
    good = (here / "layout_a.pdb").read_bytes()
    (here / "bad_directory.pdb").write_bytes(good[:44] + struct.pack("<I", 0xFFFFFF00) + good[48:])
    (here / "truncated.pdb").write_bytes(good[:len(good) - BLOCK])
    blocks = struct.unpack_from("<I", good, 40)[0]
    bad = bytearray(good)
    directory = struct.unpack_from("<I", good, struct.unpack_from("<I", good, 52)[0] * BLOCK)[0] * BLOCK
    count = struct.unpack_from("<I", good, directory)[0]
    struct.pack_into("<I", bad, directory + 4 * (1 + count), blocks + 7)
    (here / "bad_block.pdb").write_bytes(bytes(bad))
    # a stream larger than the file, its block listed eight times
    small = bytearray(6 * BLOCK)
    small[3 * BLOCK:3 * BLOCK + 4] = b"C:\\x"
    words = [1, 4000] + [3] * 8
    small[4 * BLOCK:4 * BLOCK + 4 * len(words)] = b"".join(struct.pack("<I", w) for w in words)
    small[5 * BLOCK:5 * BLOCK + 4] = struct.pack("<I", 4)
    small[0:56] = MAGIC + struct.pack("<IIIIII", BLOCK, 1, 6, 4 * len(words), 0, 5)
    (here / "big_stream.pdb").write_bytes(bytes(small))


if __name__ == "__main__":
    main()
