#!/usr/bin/env python3
"""The path strings a PDB's streams name, and the paths under given roots (build.player's Windows symbols comparison, manual 28).

pdb_paths.py <pdb> [--root <dir>]... prints one line per sorted distinct stream path, "path <text>", then for each root
hit "under stream <text>" (a stream path) or "under raw <text>" (anywhere in the file, free blocks included). A stream
path starts with a drive letter, a colon and a slash or backslash, holds no control byte and ends with a zero byte; the
streams are joined from their blocks through the MSF 7.00 directory, so neither a block boundary nor a free block reaches
the list. ";", "[" and "]" are written %3b, %5b, %5d and a final backslash %5c, so the lines read as a CMake list.
A root matches in either slash form and any case of ASCII letters. A file that is no MSF 7.00 file, or whose header,
directory or blocks do not fit in it, exits 2 naming what does not fit.
"""

import re
import struct
import sys

MAGIC = b"Microsoft C/C++ MSF 7.00\r\n\x1aDS\x00\x00\x00"
PRINTABLE_RUN = re.compile(rb"[\x20-\x7e\x80-\xff]+")
DRIVE = re.compile(rb"[A-Za-z]:[\\/]")
PRINTABLE_END = re.compile(rb"[^\x20-\x7e\x80-\xff]")


class Malformed(Exception):
    pass


def blocks_bytes(data, bs, blocks, indices, size, what):
    out = bytearray()
    for b in indices:
        if b >= blocks:
            raise Malformed("names block %d of %d (%s)" % (b, blocks, what))
        out += data[b * bs:(b + 1) * bs]
    if len(out) < size:
        raise Malformed("holds %d of the %d bytes of %s" % (len(out), size, what))
    return bytes(out[:size])


def streams(data):
    if len(data) < 56 or data[:32] != MAGIC:
        raise Malformed("is no MSF 7.00 file")
    bs, _, blocks, dir_bytes, _, block_map = struct.unpack_from("<6I", data, 32)
    if bs not in (512, 1024, 2048, 4096):
        raise Malformed("has a block size of %d" % bs)
    dir_blocks = (dir_bytes + bs - 1) // bs
    if len(data) != blocks * bs or dir_bytes < 4 or dir_bytes > len(data) or block_map * bs + dir_blocks * 4 > len(data):
        raise Malformed("has %d bytes, not its %d blocks of %d, or its %d directory bytes or its block map at block %d do not fit in it"
                        % (len(data), blocks, bs, dir_bytes, block_map))
    directory_blocks = struct.unpack_from("<%dI" % dir_blocks, data, block_map * bs)
    directory = blocks_bytes(data, bs, blocks, directory_blocks, dir_bytes, "the stream directory")
    words = struct.unpack("<%dI" % (dir_bytes // 4), directory[:dir_bytes // 4 * 4])
    count = words[0]
    if count < 1 or count >= len(words):
        raise Malformed("names %d streams in a directory of %d words" % (count, len(words)))
    sizes = words[1:1 + count]
    at = 1 + count
    for index, size in enumerate(sizes):
        if size in (0, 0xFFFFFFFF):
            continue
        if size > len(data):
            raise Malformed("names %d bytes for stream %d, more than the file holds" % (size, index))
        n = (size + bs - 1) // bs
        if at + n > len(words):
            raise Malformed("lists more stream blocks than its directory holds")
        yield blocks_bytes(data, bs, blocks, words[at:at + n], size, "stream %d" % index)
        at += n


def stream_paths(stream):
    """Each printable run that a zero byte ends, from its first drive-letter start: one pass over the stream."""
    for run in PRINTABLE_RUN.finditer(stream):
        if run.end() < len(stream) and stream[run.end()] == 0:
            start = DRIVE.search(stream, run.start(), run.end())
            if start is not None:
                yield stream[start.start():run.end()]


def encode(path):
    path = path.replace(b";", b"%3b").replace(b"[", b"%5b").replace(b"]", b"%5d")
    return path[:-1] + b"%5c" if path.endswith(b"\\") else path


def normal(text):
    return text.replace(b"\\", b"/").lower()


def under(text, roots):
    """The text from its first place under one of roots to the next byte that is not printable, or None."""
    flat = normal(text)
    for root in roots:
        root = normal(root).rstrip(b"/")
        if not root:
            continue
        at = flat.find(root + b"/")
        if at >= 0:
            end = PRINTABLE_END.search(flat, at)
            return flat[at:end.start() if end else len(flat)]
    return None


def named_under(data, roots):
    """The distinct texts in the file's streams that start under one of roots, sorted, in the form normal() gives."""
    found = set()
    wanted = sorted({normal(r.encode("utf-8")).rstrip(b"/") + b"/" for r in roots if r.strip("/\\")})
    for stream in streams(data):
        flat = normal(stream)
        for root in wanted:
            at = flat.find(root)
            while at >= 0:
                end = PRINTABLE_END.search(flat, at)
                stop = end.start() if end else len(flat)
                found.add(flat[at:stop].decode("utf-8", "replace"))
                at = flat.find(root, stop)
    return sorted(found)


def main(argv):
    if len(argv) < 2:
        sys.stderr.write("usage: pdb_paths.py <pdb> [--root <dir>]...\n")
        return 2
    pdb, roots, rest = argv[1], [], argv[2:]
    while rest:
        if rest[0] != "--root" or len(rest) < 2:
            sys.stderr.write("pdb_paths.py: unexpected argument %s\n" % rest[0])
            return 2
        roots.append(rest[1].encode("utf-8"))
        rest = rest[2:]
    try:
        with open(pdb, "rb") as f:
            data = f.read()
    except OSError as e:
        sys.stderr.write("cannot read %s: %s\n" % (pdb, e.strerror))
        return 2
    found = set()
    try:
        for stream in streams(data):
            found.update(stream_paths(stream))
    except Malformed as e:
        sys.stderr.write("%s %s\n" % (pdb, e))
        return 2
    paths = sorted(found)
    out = sys.stdout.buffer
    for p in paths:
        out.write(b"path " + encode(p) + b"\n")
    hit = under(b"\x00".join(paths), roots)
    if hit is not None:
        out.write(b"under stream " + encode(hit) + b"\n")
    hit = under(data, roots)
    if hit is not None:
        out.write(b"under raw " + encode(hit) + b"\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
