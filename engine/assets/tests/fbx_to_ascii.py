#!/usr/bin/env python3
"""Writes the ASCII twin of a binary FBX 7.x file (assets.model.fbx_ascii compares the two imports).

The node tree of the binary file is printed the way the FBX SDK writes ASCII: a "; FBX 7.x.x project file" header,
`Name: value, value {` lines, `Name: *N { a: v,v,... }` arrays, "Class::Name" object labels and `;` comment lines in
Connections. Numbers are printed with Python's shortest round-trip repr, so both files import to the same intermediate.

Usage: python3 engine/assets/tests/fbx_to_ascii.py engine/assets/tests/fixtures/model/scene.fbx engine/assets/tests/fixtures/model/scene_ascii.fbx
Standard library only.
"""
import struct
import sys
import zlib


class Node:
    def __init__(self, name):
        self.name = name
        self.props = []  # (type character, value)
        self.children = []


def read_array(data, pos, code):
    length, encoding, compressed = struct.unpack_from('<III', data, pos)
    pos += 12
    raw = data[pos:pos + compressed]
    pos += compressed
    if encoding == 1:
        raw = zlib.decompress(raw)
    fmt = {'f': 'f', 'd': 'd', 'i': 'i', 'l': 'q', 'b': 'B'}[code]
    return list(struct.unpack('<%d%s' % (length, fmt), raw[:length * struct.calcsize('<' + fmt)])), pos


def read_node(data, pos, wide):
    head = '<QQQB' if wide else '<IIIB'
    end, nprops, plen, nlen = struct.unpack_from(head, data, pos)
    pos += struct.calcsize(head)
    if end == 0:
        return None, pos
    node = Node(data[pos:pos + nlen].decode('latin-1'))
    pos += nlen
    for _ in range(nprops):
        code = chr(data[pos])
        pos += 1
        if code in 'fdilb':
            value, pos = read_array(data, pos, code)
        elif code in 'SR':
            (n,) = struct.unpack_from('<I', data, pos)
            value = data[pos + 4:pos + 4 + n]
            pos += 4 + n
        else:
            fmt = {'Y': 'h', 'C': 'B', 'I': 'i', 'F': 'f', 'D': 'd', 'L': 'q'}[code]
            (value,) = struct.unpack_from('<' + fmt, data, pos)
            pos += struct.calcsize(fmt)
        node.props.append((code, value))
    while pos < end:
        child, pos = read_node(data, pos, wide)
        if child is None:
            break
        node.children.append(child)
    return node, end


def quote(raw):
    text = raw.decode('latin-1')
    return '"' + text.replace('\\', '\\\\').replace('&', '&amp;').replace('"', '&quot;') + '"'


def label(raw):
    if b'\x00\x01' in raw:
        name, cls = raw.split(b'\x00\x01', 1)
        return quote(cls + b'::' + name)
    return quote(raw)


def number(code, value):
    if code in 'FD':
        return repr(float(value))
    if code == 'C':
        return 'T' if value else 'F'
    return str(int(value))


def write_node(node, depth, out, objects=None):
    pad = '\t' * depth
    values = []
    array = None
    for code, value in node.props:
        if code in 'fdilb':
            array = (code, value)
        elif code == 'R':
            values.append(quote(value.hex().encode()))
        elif code == 'S':
            values.append(label(value))
        else:
            values.append(number(code, value))
    line = pad + node.name + ':'
    if array is not None:
        line += ' *%d {' % len(array[1])
        out.append(line)
        items = [repr(float(v)) if array[0] in 'fd' else str(int(v)) for v in array[1]]
        if items:
            out.append(pad + '\ta: ' + ','.join(items))
        out.append(pad + '}')
        return
    if values:
        line += ' ' + ', '.join(values)
    if node.children:
        out.append(line + ' {' if values else line + '  {')
        for child in node.children:
            if node.name == 'Connections' and child.name == 'C' and objects is not None:
                out.append(pad + '\t;' + objects.get(child.props[1][1], '?') + ', ' + objects.get(child.props[2][1], 'Model::RootNode'))
            write_node(child, depth + 1, out, objects)
        out.append(pad + '}')
    else:
        out.append(line)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    data = open(src, 'rb').read()
    assert data.startswith(b'Kaydara FBX Binary  \x00\x1a\x00')
    (version,) = struct.unpack_from('<I', data, 23)
    wide = version >= 7500
    pos = 27
    roots = []
    while pos < len(data):
        node, pos = read_node(data, pos, wide)
        if node is None:
            break
        roots.append(node)
    objects = {}
    for root in roots:
        if root.name == 'Objects':
            for obj in root.children:
                if len(obj.props) >= 2 and obj.props[0][0] == 'L':
                    raw = obj.props[1][1]
                    name, _, cls = raw.partition(b'\x00\x01')
                    objects[obj.props[0][1]] = (cls + b'::' + name).decode('latin-1')
    out = ['; FBX %d.%d.%d project file' % (version // 1000, version // 100 % 10, version % 100), '; Converted from %s by engine/assets/tests/fbx_to_ascii.py' % src.split('/')[-1], '; ----------------------------------------------------', '']
    for root in roots:
        write_node(root, 0, out, objects)
    open(dst, 'w', newline='\n', encoding='latin-1').write('\n'.join(out) + '\n')


main()
