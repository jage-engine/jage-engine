"""The pixels of an 8-bit RGB or RGBA PNG, for tests that look at a run's screenshot without an image library."""
import struct
import zlib


def read_png_rgba(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(path + " is not a PNG")
    pos, width, height, color_type, raw = 8, 0, 0, 0, bytearray()
    while pos < len(data):
        length = struct.unpack(">I", data[pos:pos + 4])[0]
        kind = data[pos + 4:pos + 8]
        chunk = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b"IHDR":
            width, height, bit_depth, color_type = struct.unpack(">IIBB", chunk[:10])
            if bit_depth != 8 or color_type not in (2, 6):
                raise ValueError(f"{path}: unsupported PNG format depth={bit_depth} type={color_type}")
        elif kind == b"IDAT":
            raw.extend(chunk)
        elif kind == b"IEND":
            break
    bpp = 4 if color_type == 6 else 3
    stride = width * bpp
    decomp = zlib.decompress(bytes(raw))
    out = bytearray(width * height * 4)
    prev = bytearray(stride)
    for y in range(height):
        flt = decomp[y * (stride + 1)]
        row = bytearray(decomp[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        if flt == 1:
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif flt == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif flt == 3:
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif flt == 4:
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                row[i] = (row[i] + pr) & 0xFF
        elif flt != 0:
            raise ValueError(f"{path}: unknown PNG filter {flt}")
        prev = row
        for x in range(width):
            di = (y * width + x) * 4
            si = x * bpp
            out[di] = row[si]
            out[di + 1] = row[si + 1]
            out[di + 2] = row[si + 2]
            out[di + 3] = row[si + 3] if bpp == 4 else 255
    return width, height, bytes(out)
