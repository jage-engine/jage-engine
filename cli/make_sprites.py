"""Artwork and audio for the 2d template. Run engine/assets/tests/make_fixtures.py --write."""
import math
import struct

INK = {
    '.': '00000000', '#': '111935', 'n': '243156', 's': '415580', 'b': '647eac',
    'd': '125063', 't': '158681', 'g': '31c69d', 'm': '96f5bf', 'w': 'fff9dc',
    'r': 'a33547', 'o': 'f56939', 'a': 'ffae38', 'y': 'ffdf60', 'v': 'c9fcff',
    'k': '121a30', 'p': '1c2745', 'q': '26355c',
}

# A little courier with a sprout on its helmet, looking right.
COURIER = (
    '......#####...........####......',
    '......#mggg##.......##ggm#......',
    '.......#gtggg#.....#gggt#.......',
    '........##tttg#...#ggt##........',
    '..........####t#.#t###..........',
    '...........###gggg#####.........',
    '.........##mmmmmmmmgggg##.......',
    '........#mmmggggggggggggg#......',
    '.......#mmgggggggttttttttg#.....',
    '.......#mgggggt#############....',
    '......#mgggtt##nnnnnnnnnnnn#....',
    '......#gggt##n#############n#...',
    '......#gggt#n###vv#####vv###n#..',
    '......#tttt#n###vv#####vv###n#..',
    '......##ddd#n###mm#####mm###n#..',
    '.......#ddd#n###############n#..',
    '.......##ddd##nnnnnnnnnnnnn##...',
    '....#######dd##############.....',
    '..##oaaao##oyyyyyyyyyyyyyo#.....',
    '.#oorrrroo#ooaaaaaaaaaaoo#......',
    '..##rr###rr##roooooooorr#.......',
    '....##.####tn##########tn#......',
    '......#ssa#gt#gggggggt#gg#......',
    '......#nss#td#gg#yy#gt#tt#......',
    '......#nnn###dtt#oo#td####......',
    '.......###n#n#########n#n#......',
    '..........#nsnnnnnnnnns##.......',
    '..........#nnnnn###nnnn#........',
    '.........#tgggt#...#tgggt#......',
    '.........#gggggt#..#gggggt#.....',
    '.........#dddddd#..#dddddd#.....',
    '..........######....######......',
)

# Facets run from a cream reflection through honey to a red rim.
GEM = (
    '.......##.......',
    '......#ww#......',
    '.....#wyya#.....',
    '....#wyyyya#....',
    '...#wyywwyaa#...',
    '..#wyywwyyaao#..',
    '.#wyywwyyyaaoo#.',
    '#wyyyyyyyyaaoor#',
    '#ayyyyaaaaoooor#',
    '.#ayaaaoooooor#.',
    '..#yaaoooorrr#..',
    '...#aoooorrr#...',
    '....#ooorrr#....',
    '.....#orrr#.....',
    '......#rr#......',
    '.......##.......',
)


def platform(x, y):
    # All corners and end caps fit inside the six-pixel borders.
    edge = min(x, 31 - x)
    if edge + min(y, 31 - y) < 3:
        return '.'
    if edge == 0 or y in (0, 31) or edge + min(y, 31 - y) == 3:
        return '#'
    if y < 6:
        return 'mggtd'[y - 1] if edge > 1 else 't'
    if y >= 26:
        return 'ssnn#'[y - 26] if edge > 1 else 'n'
    if edge < 6:
        return 'nsbsn'[edge - 1]
    return 's'


def sprites():
    palette = {key: bytes.fromhex(value + ('ff' if len(value) == 6 else '')) for key, value in INK.items()}
    for name, picture in (
        ('hero', COURIER),
        ('pickup', (''.join(c * 2 for c in row) for row in GEM for _ in range(2))),
        ('platform', (''.join(platform(x, y) for x in range(32)) for y in range(32))),
    ):
        yield name, [b''.join(palette[c] for c in row) for row in picture]


def _ledge_mid_pixel(x, y):
    # Seamless middle of the mossy floating ledge (joins cleanly across x=0 and x=31).
    if y > 17:
        return '.'
    if y in (0, 17):
        return '#'
    if y < 5:
        if (x + y) % 8 == 0 or (y == 2 and (x + 3) % 8 == 0):
            return 'm'
        return 'g'
    if y == 5:
        return 't'
    if y == 6:
        return 'b'
    if y >= 14:
        return 'n'
    if y in (9, 10) and (x % 8) == 4:
        return 'n'
    return 's'


def _tile_pixel(idx, x, y):
    # 0: turf, 1: subsoil, 2: brick, 3: ledge (seamless middle), 4: ramp (slope_bl), 5: pillar,
    # 6: hanging lantern, 7: grass tuft, 8: stone backwall, 9: ledge left end, 10: ledge right end, 11: pillar cap.
    if idx == 0:
        if y == 0:
            return '#'
        if y < 6:
            return 'm' if (x + y) % 7 == 0 else ('g' if y < 4 else 't')
        if y == 6:
            return 'd' if (x // 2) % 2 == 0 else 't'
        if (x // 4 + y // 4) % 3 == 0 and x % 4 == 1 and y % 4 == 1:
            return 'b'
        return 's' if (x + y * 3) % 5 else 'n'
    if idx == 1:
        if (x // 4 + y // 4) % 3 == 0 and x % 4 == 1 and y % 4 == 1:
            return 'b'
        return 's' if (x * 5 + y * 3) % 7 else 'n'
    if idx == 2:
        if y in (0, 15, 16, 31):
            return '#'
        seam = 15 if y < 16 else 7
        if x in (0, 31, seam, (seam + 16) % 32):
            return '#'
        if y in (1, 17) or x in (1, seam + 1):
            return 'b'
        return 's' if (x + y * 3) % 7 else 'n'
    if idx == 3:
        return _ledge_mid_pixel(x, y)
    if idx == 4:
        if y < x:
            return '.'
        if y in (x, x + 1):
            return '#'
        if y < x + 6:
            return 'm' if (x + y) % 5 == 0 else 'g'
        if y < x + 8:
            return 't'
        return 's' if (x + y) % 5 else 'n'
    if idx == 5:
        if x < 6 or x > 25:
            return '.'
        if x in (6, 25):
            return '#'
        if x in (7, 8, 12, 20):
            return 'b'
        if y in (0, 31):
            return 'n'
        return 's' if x % 4 else 'n'
    if idx == 6:
        if 14 <= x <= 17 and y < 8:
            return 'n' if x in (14, 17) else 's'
        if 10 <= x <= 21 and 8 <= y <= 23:
            if x in (10, 21) or y in (8, 23):
                return '#'
            if 13 <= x <= 18 and 11 <= y <= 20:
                return 'w' if 14 <= x <= 17 and 13 <= y <= 17 else 'y'
            return 'a' if y < 20 else 'o'
        if 13 <= x <= 18 and 24 <= y <= 26:
            return '#'
        return '.'
    if idx == 7:
        if y >= 22:
            dx = abs(x - 15.5)
            if y == 31 and dx < 10:
                return 'd'
            if dx < (y - 21) * 0.9 and ((x + y) % 3 != 0):
                return 'm' if y < 26 else ('g' if y < 29 else 't')
        return '.'
    if idx == 8:
        if y in (0, 15, 16, 31):
            return 'k'
        seam = 15 if y < 16 else 7
        if x in (0, 31, seam, (seam + 16) % 32):
            return 'k'
        if y in (1, 17) or x in (1, seam + 1):
            return 'q'
        return 'p' if (x + y * 3) % 7 else 'k'
    if idx == 9:
        if y > 17:
            return '.'
        if x == 0 and y in (0, 17):
            return '.'
        if x == 0 or (x == 1 and y in (0, 17)):
            return '#'
        if x == 1:
            return 't' if y < 5 else 'n'
        return _ledge_mid_pixel(x, y)
    if idx == 10:
        if y > 17:
            return '.'
        if x == 31 and y in (0, 17):
            return '.'
        if x == 31 or (x == 30 and y in (0, 17)):
            return '#'
        if x == 30:
            return 't' if y < 5 else 'n'
        return _ledge_mid_pixel(x, y)
    # idx == 11: carved stone pillar capital joining onto pillar shaft below
    if y < 6:
        if x < 3 or x > 28:
            return '.'
        if y in (0, 5) or x in (3, 28):
            return '#'
        return 'b' if y == 1 or x in (4, 5) else 's'
    if y < 11:
        if x < 5 or x > 26:
            return '.'
        if y == 10 or x in (5, 26):
            return '#'
        return 'b' if x in (6, 7) else 's'
    if x < 6 or x > 25:
        return '.'
    if x in (6, 25):
        return '#'
    if x in (7, 8, 12, 20):
        return 'b'
    if y == 31:
        return 'n'
    return 's' if x % 4 else 'n'


def tilesheet():
    palette = {key: bytes.fromhex(value + ('ff' if len(value) == 6 else '')) for key, value in INK.items()}
    cols, rows, cell = 4, 3, 32
    out = []
    for gy in range(rows * cell):
        ty, y = divmod(gy, cell)
        line = bytearray()
        for tx in range(cols):
            idx = ty * cols + tx
            for x in range(cell):
                line.extend(palette[_tile_pixel(idx, x, y)])
        out.append(bytes(line))
    return cols * cell, rows * cell, out


def pickup_wav():
    # Crisp rising two-note chime (C6 -> G6), 44100 Hz 16-bit mono PCM.
    rate = 44100
    n = int(rate * 0.22)
    samples = bytearray()
    for i in range(n):
        t = i / rate
        freq = 1046.5 if t < 0.085 else 1567.98
        local_t = t if t < 0.085 else (t - 0.085)
        env = min(1.0, local_t / 0.004) * math.exp(-local_t * 16.0)
        val = (0.72 * math.sin(2.0 * math.pi * freq * t) + 0.28 * math.sin(4.0 * math.pi * freq * t)) * env * 0.55
        s = max(-32767, min(32767, int(round(val * 32767.0))))
        samples.extend(struct.pack('<h', s))
    data_size = len(samples)
    header = struct.pack('<4sI4s4sIHHIIHH4sI', b'RIFF', 36 + data_size, b'WAVE', b'fmt ', 16, 1, 1, rate, rate * 2, 2, 16, b'data', data_size)
    return header + bytes(samples)
