#!/usr/bin/env python3
"""The thread-local storage of a 64-bit ELF program, which every thread of it carries, is within a limit (manual 01, "Thread-local storage").
Usage: check_thread_storage.py <program> <limit in bytes>"""
import struct
import sys

PT_TLS = 7


def main():
    program, limit = sys.argv[1], int(sys.argv[2])
    with open(program, "rb") as f:
        head = f.read(64)
        if head[:6] != b"\x7fELF\x02\x01":
            print(f"{program}: not a 64-bit little-endian ELF program")
            return 1
        offset, size, count = struct.unpack_from("<Q", head, 32)[0], *struct.unpack_from("<HH", head, 54)
        f.seek(offset)
        table = f.read(size * count)
    held = sum(struct.unpack_from("<Q", table, i * size + 40)[0] for i in range(count) if struct.unpack_from("<I", table, i * size)[0] == PT_TLS)
    print(f"{held} bytes of thread-local storage in every thread, limit {limit}")
    if held > limit:
        print("a large thread_local array belongs into a container its thread fills when it first needs it; readelf -sW lists the TLS symbols by size")
    return 1 if held > limit else 0


if __name__ == "__main__":
    sys.exit(main())
