"""Artwork for the 2d template. Run engine/assets/tests/make_fixtures.py --write."""

INK = {
    '.': '00000000', '#': '111935', 'n': '243156', 's': '415580', 'b': '647eac',
    'd': '125063', 't': '158681', 'g': '31c69d', 'm': '96f5bf', 'w': 'fff9dc',
    'r': 'a33547', 'o': 'f56939', 'a': 'ffae38', 'y': 'ffdf60', 'v': 'c9fcff',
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
