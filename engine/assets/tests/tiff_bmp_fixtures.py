#!/usr/bin/env python3
# Writes the TIFF and BMP fixtures of assets.textures (fixtures/tiff, fixtures/bmp) and their PNG twins, ImageMagick's own
# decoding of each file. Needs ImageMagick 7 (`magick`); run from anywhere: python3 tiff_bmp_fixtures.py
import os
import struct
import subprocess
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
TIFF = os.path.join(HERE, "fixtures", "tiff")
BMP = os.path.join(HERE, "fixtures", "bmp")
W, H = 37, 23  # odd sides: strips end short and 16 x 16 tiles are clipped


def png16(path, pixels):
    # a 16-bit RGBA PNG from (r, g, b, a) tuples, row by row
    raw = b"".join(b"\0" + b"".join(struct.pack(">4H", *pixels[y * W + x]) for x in range(W)) for y in range(H))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 16, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def source():
    # gradients in every channel with values that are no multiple of 257, alpha from 0 to opaque
    px = []
    for y in range(H):
        for x in range(W):
            r = (x * 65535 // (W - 1) + y * 977) % 65536
            g = (y * 65535 // (H - 1) + x * 1231) % 65536
            b = ((x + y) * 4099 + 12345) % 65536
            a = 65535 if x < 4 else 0 if x > W - 4 else (x * 65535 // W + y * 311) % 65536
            px.append((r, g, b, a))
    return px


def magick(*args):
    subprocess.run(["magick", *args], check=True)


def twin(path):
    # ImageMagick's decoding, 16 bits where the file has 16; an unspecified extra sample (ExtraSamples 0) is ImageMagick's meta
    # channel 0, which JAGE reads as alpha, so the twin takes it as alpha
    extra = ["-channel-fx", "meta0=>alpha"] if "unspecified" in os.path.basename(path) else []
    magick(path, *extra, "-strip", "-define", "png:color-type=6", path + ".png")


def tiffs(src):
    os.makedirs(TIFF, exist_ok=True)
    rows = ["-define", "tiff:rows-per-strip=5"]
    tiles = ["-define", "tiff:tile-geometry=16x16"]
    variants = {
        # 8 bits per sample
        "rgb8_none_strips_ii.tif": ["-alpha", "off", "-depth", "8", "-compress", "None", *rows, "-define", "tiff:endian=lsb"],
        "rgb8_packbits_strips_mm.tif": ["-alpha", "off", "-depth", "8", "-compress", "RLE", *rows, "-define", "tiff:endian=msb"],
        "rgb8_lzw_predictor_tiles.tif": ["-alpha", "off", "-depth", "8", "-compress", "LZW", "-define", "tiff:predictor=2", *tiles],
        "rgba8_deflate_unassociated.tif": ["-depth", "8", "-compress", "Zip", "-define", "tiff:predictor=1", "-define", "tiff:alpha=unassociated", *rows],
        "rgba8_lzw_associated_tiles_mm.tif": ["-depth", "8", "-compress", "LZW", "-define", "tiff:alpha=associated", *tiles, "-define", "tiff:endian=msb"],
        "rgba8_none_unspecified.tif": ["-depth", "8", "-compress", "None", "-define", "tiff:alpha=unspecified"],
        "rgba8_planar_packbits.tif": ["-depth", "8", "-compress", "RLE", "-interlace", "Plane", *rows],
        "gray8_deflate_predictor.tif": ["-alpha", "off", "-colorspace", "Gray", "-depth", "8", "-compress", "Zip", "-define", "tiff:predictor=2"],
        "gray8_none_min_is_white.tif": ["-alpha", "off", "-colorspace", "Gray", "-depth", "8", "-compress", "None", "-define", "tiff:photometric=min-is-white"],
        "grayalpha8_lzw.tif": ["-colorspace", "Gray", "-type", "GrayscaleAlpha", "-depth", "8", "-compress", "LZW", "-define", "tiff:predictor=1", *rows],
        "palette8_packbits.tif": ["-alpha", "off", "-depth", "8", "-colors", "200", "-type", "Palette", "-compress", "RLE"],
        # 16 bits per sample
        "rgb16_none_mm.tif": ["-alpha", "off", "-depth", "16", "-compress", "None", "-define", "tiff:endian=msb"],
        "rgba16_lzw_predictor_tiles.tif": ["-depth", "16", "-compress", "LZW", "-define", "tiff:predictor=2", *tiles],
        "rgba16_deflate_strips_mm.tif": ["-depth", "16", "-compress", "Zip", *rows, "-define", "tiff:endian=msb"],
        "gray16_packbits.tif": ["-alpha", "off", "-colorspace", "Gray", "-depth", "16", "-compress", "RLE"],
    }
    for name, args in variants.items():
        path = os.path.join(TIFF, name)
        magick(src, *args, path)
        twin(path)
    # LZW past 4093 table entries: colour noise in one strip with the predictor, 26851 codes up to 12 bits and 6 Clear codes inside the strip
    noise = os.path.join(TIFF, "rgb8_lzw_noise.tif")
    magick("-seed", "275", "-size", "96x96", "xc:white", "+noise", "Random", "-alpha", "off", "-type", "TrueColor", "-depth", "8", "-compress", "LZW",
           "-define", "tiff:predictor=2", "-define", "tiff:rows-per-strip=96", noise)
    twin(noise)
    # two images: the first is read
    second = os.path.join(TIFF, "second.png")
    magick(src, "-negate", second)
    multi = os.path.join(TIFF, "multipage_lzw.tif")
    magick(src, second, "-alpha", "off", "-depth", "8", "-compress", "LZW", multi)
    magick(multi + "[0]", "-strip", "-define", "png:color-type=6", multi + ".png")
    os.remove(second)
    # refused, each with its reason
    magick(src, "-alpha", "off", "-depth", "8", "-compress", "JPEG", os.path.join(TIFF, "refused_jpeg.tif"))
    magick(src, "-alpha", "off", "-colorspace", "CMYK", "-depth", "8", os.path.join(TIFF, "refused_cmyk.tif"))
    magick(src, "-alpha", "off", "-depth", "32", "-define", "quantum:format=floating-point", os.path.join(TIFF, "refused_float.tif"))
    magick(src, "-alpha", "off", "-monochrome", "-depth", "1", os.path.join(TIFF, "refused_bilevel.tif"))


def bmp_file(name, header, palette, data, top_down=False):
    # BITMAPFILEHEADER + a DIB header (its own size first) + palette + pixel data
    offset = 14 + len(header) + len(palette)
    blob = b"BM" + struct.pack("<IHHI", offset + len(data), 0, 0, offset) + header + palette + data
    with open(os.path.join(BMP, name), "wb") as f:
        f.write(blob)


def info_header(bpp, compression, size_image, colors, top_down=False, size=40, masks=b""):
    h = struct.pack("<IiiHHIIiiII", size, W, -H if top_down else H, 1, bpp, compression, size_image, 2835, 2835, colors, 0)
    return h + masks + b"\0" * (size - 40 - len(masks))


def rle(indices, four_bit):
    # encoded runs of equal indices per row, an end-of-line after each and an end-of-bitmap
    out = bytearray()
    for y in range(H - 1, -1, -1):
        row = indices[y * W:(y + 1) * W]
        x = 0
        while x < W:
            n = 1
            while x + n < W and n < 255 and row[x + n] == row[x]:
                n += 1
            v = row[x]
            out += bytes([n, (v << 4 | v) if four_bit else v])
            x += n
        out += b"\0\0"
    return bytes(out + b"\0\1")


def bmps(src):
    os.makedirs(BMP, exist_ok=True)
    # ImageMagick's own writes: the V3 header at 24 bits, an 8-bit palette, RLE8 and the V5 header with alpha
    magick(src, "-alpha", "off", "-depth", "8", "BMP3:" + os.path.join(BMP, "rgb24_v3.bmp"))
    magick(src, "-alpha", "off", "-depth", "8", "-colors", "200", "-type", "Palette", "-compress", "None", "BMP3:" + os.path.join(BMP, "palette8_v3.bmp"))
    magick(src, "-alpha", "off", "-depth", "8", "-colors", "60", "-type", "Palette", "-compress", "RLE", "BMP3:" + os.path.join(BMP, "palette8_rle8.bmp"))
    magick(src, "-depth", "8", "BMP:" + os.path.join(BMP, "rgba32_v5.bmp"))
    # the V4 header is the V5 one without its last 16 bytes (rendering intent and profile)
    with open(os.path.join(BMP, "rgba32_v5.bmp"), "rb") as f:
        v5 = f.read()
    offset = struct.unpack("<I", v5[10:14])[0] - 16
    v4 = b"BM" + struct.pack("<IHHI", len(v5) - 16, 0, 0, offset) + struct.pack("<I", 108) + v5[18:14 + 108] + v5[14 + 124:]
    with open(os.path.join(BMP, "rgba32_v4.bmp"), "wb") as f:
        f.write(v4)
    magick(src, "-alpha", "off", "-monochrome", "-depth", "1", "BMP3:" + os.path.join(BMP, "bilevel1_v3.bmp"))
    # written here: 16 colours as RLE4 and raw 4 bits, 5-6-5 bit fields, top-down 32 bits without alpha, the 12-byte core header
    pal16 = [(i * 17, 255 - i * 13, (i * 71) % 256) for i in range(16)]
    idx = [((x // 3) + (y // 2)) % 16 for y in range(H) for x in range(W)]
    palette = b"".join(bytes([b, g, r, 0]) for r, g, b in pal16)
    bmp_file("palette4_rle4.bmp", info_header(4, 2, 0, 16), palette, rle(idx, True))
    stride4 = ((W * 4 + 31) // 32) * 4
    rows4 = b""
    for y in range(H - 1, -1, -1):
        row = bytearray(stride4)
        for x in range(W):
            row[x // 2] |= idx[y * W + x] << (0 if x % 2 else 4)
        rows4 += bytes(row)
    bmp_file("palette4_v3.bmp", info_header(4, 0, len(rows4), 16), palette, rows4)
    stride16 = ((W * 16 + 31) // 32) * 4
    rows565 = b""
    for y in range(H - 1, -1, -1):
        row = bytearray()
        for x in range(W):
            r, g, b = (x * 31 // (W - 1)), (y * 63 // (H - 1)), ((x + y) * 7 % 32)
            row += struct.pack("<H", r << 11 | g << 5 | b)
        rows565 += bytes(row) + b"\0" * (stride16 - len(row))
    masks565 = struct.pack("<III", 0xF800, 0x07E0, 0x001F)
    bmp_file("rgb565_bitfields.bmp", info_header(16, 3, len(rows565), 0) + masks565, b"", rows565)
    # the same pixels behind the 52-byte V2 header, which holds the three masks; no twin: ImageMagick reads an alpha mask past its end
    bmp_file("rgb565_v2.bmp", info_header(16, 3, len(rows565), 0, masks=masks565, size=52), b"", rows565)
    rows32 = b""
    for y in range(H):
        for x in range(W):
            rows32 += bytes([(x * 7) % 256, (y * 11) % 256, (x * y) % 256, 0])
    bmp_file("rgbx32_topdown.bmp", info_header(32, 0, len(rows32), 0, top_down=True), b"", rows32)
    stride24 = ((W * 24 + 31) // 32) * 4
    rows24 = b""
    for y in range(H - 1, -1, -1):
        row = bytearray()
        for x in range(W):
            row += bytes([(x * 5) % 256, (y * 9) % 256, (x + y * 3) % 256])
        rows24 += bytes(row) + b"\0" * (stride24 - len(row))
    bmp_file("rgb24_core.bmp", struct.pack("<IHHHH", 12, W, H, 1, 24), b"", rows24)
    for f in sorted(os.listdir(BMP)):
        if f.endswith(".bmp") and f != "rgb565_v2.bmp" and not f.startswith("refused_"):
            twin(os.path.join(BMP, f))
    # refused: a JPEG inside a BMP header
    bmp_file("refused_jpeg.bmp", info_header(24, 4, 4, 0), b"", b"\xff\xd8\xff\xd9")


if __name__ == "__main__":
    os.makedirs(TIFF, exist_ok=True)
    src = os.path.join(TIFF, "source16.png")
    png16(src, source())
    tiffs(src)
    bmps(src)
    os.remove(src)
