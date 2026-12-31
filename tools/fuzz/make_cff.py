"""Small original OpenType CFF seed. Run engine/assets/tests/make_fixtures.py --write."""
import struct


def pack(fmt, *items):
    return struct.pack('>' + fmt, *items)


def index(*items):
    offsets = [1]
    for item in items:
        offsets.append(offsets[-1] + len(item))
    return pack('HB', len(items), 1) + bytes(offsets) + b''.join(items)


def cff():
    # .notdef, space and an A drawn as a chevron in Type 2 relative lines.
    def numbers(*args):
        return b''.join(pack('Bh', 28, n) for n in args)

    move = numbers(50, 0) + b'\x15'
    box = move + numbers(0, 700, 500, 0, 0, -700) + b'\x05\x0e'
    mark = move + numbers(200, 700, 100, 0, 200, -700, -125, 0, -125, 460, -125, -460) + b'\x05\x0e'
    strings = index(box, b'\x0e', mark)
    charset = pack('BHH', 0, 1, 34)
    private = numbers(600) + b'\x14'
    header = bytes([1, 0, 4, 1]) + index(b'Marker-Regular')

    def top(at):
        charstrings = at + len(charset)
        return index(numbers(50, 0, 550, 700) + b'\x05' + numbers(at) + b'\x0f' +
                     numbers(charstrings) + b'\x11' + numbers(len(private), charstrings + len(strings)) + b'\x12')

    empty_indices = bytes(4)
    offset = len(header) + len(top(0)) + len(empty_indices)
    return header + top(offset) + empty_indices + charset + strings + private


def names():
    values = {1: 'Marker', 2: 'Regular', 3: '1.000;JAGE;Marker-Regular', 4: 'Marker Regular',
              5: 'Version 1.000', 6: 'Marker-Regular'}
    data = b''
    records = pack('3H', 0, len(values), 6 + 12 * len(values))
    for key, text in values.items():
        encoded = text.encode('utf-16be')
        records += pack('6H', 3, 1, 0x409, key, len(encoded), len(data))
        data += encoded
    return records + data


def checksum(data):
    return sum(word for word, in struct.iter_unpack('>I', data)) & 0xffffffff


def font():
    cmap = pack('7H', 4, 40, 0, 6, 4, 1, 2) + pack('13H', 32, 65, 65535, 0, 32, 65, 65535, 65505, 65473, 1, 0, 0, 0)
    version = 0x10000
    tables = {
        'CFF ': cff(),
        'OS/2': (pack('5H11h', 4, 600, 400, 5, 0, 650, 600, 0, 75, 650, 600, 0, 350, 50, 300, 0)
                 + bytes(10) + pack('4I4s', 1, 0, 0, 0, b'JAGE')
                 + pack('3H3h2H2I5H', 64, 32, 65, 800, -200, 0, 800, 200, 1, 0, 460, 700, 0, 32, 1)),
        'cmap': pack('4HI', 0, 1, 3, 1, 12) + cmap,
        'head': pack('4I2H2Q4h2H3h', version, version, 0, 0x5f0f3cf5, 3, 1000, 0, 0, 50, 0, 550, 700, 0, 8, 2, 0, 0),
        'hhea': pack('I3hH11hH', version, 800, -200, 0, 600, 0, 50, 550, 1, 0, 0, 0, 0, 0, 0, 0, 3),
        'hmtx': pack('6H', 600, 50, 600, 0, 600, 50),
        'maxp': pack('IH', 0x5000, 3),
        'name': names(),
        'post': pack('IIhhI', 0x30000, 0, -90, 50, 1) + bytes(16),
    }
    directory = b'OTTO' + pack('4H', len(tables), 128, 3, 16)
    payload = b''
    adjustment = 0
    for tag, data in sorted(tables.items()):
        offset = 12 + 16 * len(tables) + len(payload)
        if tag == 'head':
            adjustment = offset + 8
        aligned = data + bytes(-len(data) % 4)
        directory += tag.encode('ascii') + pack('III', checksum(aligned), offset, len(data))
        payload += aligned
    result = bytearray(directory + payload)
    struct.pack_into('>I', result, adjustment, (0xb1b0afba - checksum(result)) & 0xffffffff)
    return result
