"""Reproduce the small texture, terrain, sprite and font inputs without any external data."""
import argparse
import functools
import hashlib
import json
import math
from pathlib import Path
import runpy
import struct
import zlib

ROOT = Path(__file__).resolve().parents[3]
DIAGONAL = 0.70710678118654752
DIRECTIONS = ((1, 0), (DIAGONAL, DIAGONAL), (0, 1), (-DIAGONAL, DIAGONAL),
              (-1, 0), (-DIAGONAL, -DIAGONAL), (0, -1), (DIAGONAL, -DIAGONAL))


@functools.lru_cache(maxsize=4096)
def gradient(x, z, seed):
    h = (seed ^ (x * 0x9e3779b9) ^ (z * 0x85ebca6b)) & 0xffffffff
    h = ((h ^ (h >> 16)) * 0x7feb352d) & 0xffffffff
    h = ((h ^ (h >> 15)) * 0x846ca68b) & 0xffffffff
    return DIRECTIONS[(h ^ (h >> 16)) >> 29]


def noise(x, z, seed):
    """terrain::lattice_noise, engine/terrain/src/brushes.cpp."""
    ix, iz = math.floor(x), math.floor(z)
    x, z = x - ix, z - iz

    def corner(dx, dz):
        a, b = gradient(ix + dx, iz + dz, seed)
        return a * (x - dx) + b * (z - dz)

    def fade(v):
        return v * v * v * (v * (6 * v - 15) + 10)

    u, v = fade(x), fade(z)
    a, b, c, d = corner(0, 0), corner(1, 0), corner(0, 1), corner(1, 1)
    lo, hi = a + (b - a) * u, c + (d - c) * u
    return (lo + (hi - lo) * v) * 1.4142135623730951


def png(width, height, rows, grey=False):
    """Stored deflate blocks keep the bytes independent of the zlib version."""
    def chunk(tag, data):
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data))

    header = struct.pack('>2I5B', width, height, 16 if grey else 8, 0 if grey else 6, 0, 0, 0)
    raw = b''.join(b'\0' + (struct.pack(f'>{width}H', *row) if grey else bytes(row)) for row in rows)
    assert len(raw) == height * (1 + width * (2 if grey else 4))
    stream = bytearray(b'\x78\x01')
    for start in range(0, len(raw), 65535):
        block = raw[start:start + 65535]
        stream.extend(struct.pack('<BHH', start + len(block) == len(raw), len(block), 65535 - len(block)))
        stream.extend(block)
    stream.extend(struct.pack('>I', zlib.adler32(raw)))
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', header) + chunk(b'IDAT', stream) + chunk(b'IEND', b'')


def sky(x, y):
    # Six panels from twilight to daylight, with cloud edges for the block encoder.
    face, u = divmod(x, 64)
    t = y / 63
    mist = noise(x / 23, y / 9, 17) + 0.32 * noise(x / 6, y / 4, 29)
    cover = min(1, max(0, 4 * (mist + t * 0.5 - 0.48)))
    zenith = (32, 24 + 19 * face, 89 + 23 * face)
    horizon = (254 - 14 * face, 124 + 20 * face, 88 + 31 * face)
    sun = max(0, 1 - ((u - 39)**2 + (y - 48 + 6 * face)**2) / 45)
    for a, b, c in zip(zenith, horizon, (255, 242, 222)):
        clear = a + (b - a) * t
        yield min(255, round(clear + (c - clear) * cover + 240 * sun))
    yield 255


def fixtures():
    def recipe(path):
        return runpy.run_path(str(ROOT / path))

    yield 'engine/assets/tests/fixtures/sky-strip.png', png(384, 64, (
        [c for x in range(384) for c in sky(x, y)] for y in range(64)))
    source = 'engine/water/tests/make_coast.py'
    coast = recipe(source)
    tile = png(257, 257, coast['coast'](noise), grey=True)
    yield 'engine/water/tests/scenes/data/coast.png', tile
    metadata = {
        'source': source, 'generator': 'python3 -I engine/assets/tests/make_fixtures.py --write',
        'licence': 'Apache-2.0', 'samples': 257, 'spacingMetres': 2, 'heightScaleMetres': 1000,
        'encoding': 'Grayscale uint16, x from -256 to 256, z from 256 to -256. Metres = value * heightScale / 65535.',
        'seaLevelMetres': coast['SEA'], 'pngSha256': hashlib.sha256(tile).hexdigest(),
    }
    yield 'engine/water/tests/scenes/data/coast.json', (json.dumps(metadata, indent=2) + '\n').encode()
    sprites_mod = recipe('cli/make_sprites.py')
    for name, rows in sprites_mod['sprites']():
        yield f'templates/2d/assets/sprites/{name}.png', png(32, 32, rows)
    tw, th, trows = sprites_mod['tilesheet']()
    yield 'templates/2d/assets/sprites/tiles.png', png(tw, th, trows)
    yield 'templates/2d/assets/audio/pickup.wav', sprites_mod['pickup_wav']()
    yield 'tools/fuzz/seeds/font/cff-marker.otf', recipe('tools/fuzz/make_cff.py')['font']()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--write', action='store_true', help='replace the inputs instead of checking them')
    args = parser.parse_args()
    errors = 0
    for name, data in fixtures():
        path = ROOT / name
        if args.write:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        if not path.is_file() or path.read_bytes() != data:
            print(f'{name}: differs from the generator')
            errors += 1
        else:
            print(f'{name}: {len(data)} bytes match')
    raise SystemExit(int(errors != 0))
