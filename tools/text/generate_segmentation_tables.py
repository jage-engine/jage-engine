#!/usr/bin/env python3
"""Generates the text segmentation tables of jage::text as C++ from the Unicode Character Database
files of one version (Line_Break, Grapheme_Cluster_Break, Indic_Conjunct_Break, emoji properties,
Script, East_Asian_Width, General_Category) and the Thai word list used for dictionary word breaking:
  https://www.unicode.org/Public/<version>/ucd/{UnicodeData,LineBreak,EastAsianWidth,Scripts,PropertyValueAliases,DerivedCoreProperties}.txt
  https://www.unicode.org/Public/<version>/ucd/auxiliary/GraphemeBreakProperty.txt
  https://www.unicode.org/Public/<version>/ucd/emoji/emoji-data.txt
  https://raw.githubusercontent.com/unicode-org/icu/release-79.1/icu4c/source/data/brkitr/dictionaries/thaidict.txt
Output: engine/text/src/unicode_segmentation_data.cpp and engine/text/src/thai_dictionary_data.cpp.
Usage: python3 tools/text/generate_segmentation_tables.py <ucd dir> <unicode version> <thaidict.txt> <repo root>
The conformance files LineBreakTest.txt and GraphemeBreakTest.txt of the same version verify the engine
(engine/text/tests/fixtures, gzip).
"""
import hashlib
import os
import sys

LB_CLASSES = ["BK", "CR", "LF", "CM", "NL", "SG", "WJ", "ZW", "GL", "SP", "ZWJ", "B2", "BA", "BB", "HY", "CB",
              "CL", "CP", "EX", "IN", "NS", "OP", "QU", "IS", "NU", "PO", "PR", "SY", "AI", "AL", "CJ", "EB",
              "EM", "H2", "H3", "HL", "ID", "JL", "JV", "JT", "RI", "SA", "XX", "AK", "AP", "AS", "HH", "VF", "VI"]
GCB_CLASSES = ["Other", "CR", "LF", "Control", "Extend", "ZWJ", "Regional_Indicator", "Prepend", "SpacingMark",
               "L", "V", "T", "LV", "LVT"]
INCB = ["None", "Linker", "Consonant", "Extend"]
EMOJI_BITS = {"Emoji": 1, "Emoji_Presentation": 2, "Emoji_Modifier": 4, "Emoji_Modifier_Base": 8,
              "Emoji_Component": 16, "Extended_Pictographic": 32}
MAX = 0x110000


def parse_range(text):
    text = text.strip()
    if ".." in text:
        a, b = text.split("..")
        return int(a, 16), int(b, 16)
    v = int(text, 16)
    return v, v


def data_lines(path):
    for raw in open(path, encoding="utf-8"):
        line = raw.split("#", 1)[0].strip()
        if line:
            yield [f.strip() for f in line.split(";")]


def ranges_of(values):
    starts, kinds = [], []
    prev = None
    for cp, v in enumerate(values):
        if v != prev:
            starts.append(cp)
            kinds.append(v)
            prev = v
    return starts, kinds


def int_array(values, per_line=16, fmt="0x{:X}"):
    lines = []
    for i in range(0, len(values), per_line):
        lines.append("    " + ", ".join(fmt.format(v) for v in values[i:i + per_line]) + ",")
    return "\n".join(lines)


def assigned_and_categories(ucd):
    cats = {}
    first = None
    for fields in data_lines(os.path.join(ucd, "UnicodeData.txt")):
        cp = int(fields[0], 16)
        name = fields[1]
        if name.endswith(", First>"):
            first = cp
            continue
        if name.endswith(", Last>"):
            for c in range(first, cp + 1):
                cats[c] = fields[2]
            continue
        cats[cp] = fields[2]
    return cats


def line_break_info(ucd, cats):
    values = ["XX"] * MAX
    for a, b, cls in [(0x3400, 0x4DBF, "ID"), (0x4E00, 0x9FFF, "ID"), (0xF900, 0xFAFF, "ID"), (0x20000, 0x2FFFD, "ID"),
                      (0x30000, 0x3FFFD, "ID"), (0x1F000, 0x1FAFF, "ID"), (0x1FC00, 0x1FFFD, "ID"), (0x20A0, 0x20CF, "PR")]:
        for cp in range(a, b + 1):
            values[cp] = cls
    listed = [False] * MAX
    for fields in data_lines(os.path.join(ucd, "LineBreak.txt")):
        a, b = parse_range(fields[0])
        cls = fields[1].split()[0]
        if cls not in LB_CLASSES:
            raise SystemExit("unknown line break class " + cls)
        for cp in range(a, b + 1):
            values[cp] = cls
            listed[cp] = True
    # an unassigned pictograph that LineBreak.txt does not list stays XX (rule LB30b), whatever the block default says
    pictographs = emoji_info(ucd)
    for cp in range(MAX):
        if not listed[cp] and pictographs[cp] & EMOJI_BITS["Extended_Pictographic"] and cats.get(cp, "Cn") == "Cn":
            values[cp] = "XX"
    ea = [False] * MAX
    for fields in data_lines(os.path.join(ucd, "EastAsianWidth.txt")):
        a, b = parse_range(fields[0])
        wide = fields[1] in ("F", "W", "H")
        for cp in range(a, b + 1):
            ea[cp] = wide
    # unassigned code points in the East Asian blocks default to W in EastAsianWidth.txt as explicit lines
    info = []
    for cp in range(MAX):
        gc = cats.get(cp, "Cn")
        v = LB_CLASSES.index(values[cp])
        if ea[cp]:
            v |= 1 << 6
        if gc == "Pi":
            v |= 1 << 7
        if gc == "Pf":
            v |= 1 << 8
        if gc == "Cn":
            v |= 1 << 9
        if gc in ("Mn", "Mc"):
            v |= 1 << 10
        info.append(v)
    return info


def grapheme_info(ucd):
    gcb = ["Other"] * MAX
    for fields in data_lines(os.path.join(ucd, "auxiliary", "GraphemeBreakProperty.txt")):
        a, b = parse_range(fields[0])
        if fields[1] not in GCB_CLASSES:
            raise SystemExit("unknown grapheme break class " + fields[1])
        for cp in range(a, b + 1):
            gcb[cp] = fields[1]
    incb = ["None"] * MAX
    for fields in data_lines(os.path.join(ucd, "DerivedCoreProperties.txt")):
        if len(fields) >= 3 and fields[1] == "InCB":
            a, b = parse_range(fields[0])
            for cp in range(a, b + 1):
                incb[cp] = fields[2]
    return [GCB_CLASSES.index(gcb[cp]) | INCB.index(incb[cp]) << 4 for cp in range(MAX)]


def emoji_info(ucd):
    bits = [0] * MAX
    for fields in data_lines(os.path.join(ucd, "emoji", "emoji-data.txt")):
        a, b = parse_range(fields[0])
        bit = EMOJI_BITS.get(fields[1])
        if bit is None:
            raise SystemExit("unknown emoji property " + fields[1])
        for cp in range(a, b + 1):
            bits[cp] |= bit
    return bits


def script_info(ucd):
    long_to_code = {}
    for fields in data_lines(os.path.join(ucd, "PropertyValueAliases.txt")):
        if fields[0] == "sc":
            long_to_code[fields[2]] = fields[1]
    names = ["Zzzz"]
    ids = [0] * MAX
    for fields in data_lines(os.path.join(ucd, "Scripts.txt")):
        a, b = parse_range(fields[0])
        code = long_to_code[fields[1]]
        if code not in names:
            names.append(code)
        idx = names.index(code)
        for cp in range(a, b + 1):
            ids[cp] = idx
    if len(names) > 255:
        raise SystemExit("too many scripts")
    return names, ids


HEADER = """// Generated by tools/text/generate_segmentation_tables.py from the Unicode Character Database,
// Unicode {version} ({files}). Source: https://www.unicode.org/Public/{version}/ucd/
// (Unicode License v3, https://www.unicode.org/license.txt). Do not edit by hand -
// regenerate when updating Unicode.
#include "jage/text/unicode_data.hpp"

namespace jage::text::data {{
"""


def write_segmentation(root, version, ucd):
    cats = assigned_and_categories(ucd)
    lb_starts, lb_kinds = ranges_of(line_break_info(ucd, cats))
    gcb_starts, gcb_kinds = ranges_of(grapheme_info(ucd))
    em_starts, em_kinds = ranges_of(emoji_info(ucd))
    names, ids = script_info(ucd)
    sc_starts, sc_kinds = ranges_of(ids)
    out = [HEADER.format(version=version, files="LineBreak.txt, GraphemeBreakProperty.txt, DerivedCoreProperties.txt, emoji-data.txt, Scripts.txt, EastAsianWidth.txt, UnicodeData.txt")]
    out.append('const char* const kSegmentationUnicodeVersion = "%s";\n' % version)
    out.append("const std::uint32_t kLineBreakStarts[] = {\n%s\n};" % int_array(lb_starts))
    out.append("const std::uint16_t kLineBreakInfo[] = {\n%s\n};" % int_array(lb_kinds))
    out.append("const std::size_t kLineBreakCount = %d;\n" % len(lb_starts))
    out.append("const std::uint32_t kGraphemeStarts[] = {\n%s\n};" % int_array(gcb_starts))
    out.append("const std::uint8_t kGraphemeInfo[] = {\n%s\n};" % int_array(gcb_kinds))
    out.append("const std::size_t kGraphemeCount = %d;\n" % len(gcb_starts))
    out.append("const std::uint32_t kEmojiStarts[] = {\n%s\n};" % int_array(em_starts))
    out.append("const std::uint8_t kEmojiInfo[] = {\n%s\n};" % int_array(em_kinds))
    out.append("const std::size_t kEmojiCount = %d;\n" % len(em_starts))
    out.append("const std::uint32_t kScriptStarts[] = {\n%s\n};" % int_array(sc_starts))
    out.append("const std::uint8_t kScriptIds[] = {\n%s\n};" % int_array(sc_kinds))
    out.append("const std::size_t kScriptRangeCount = %d;" % len(sc_starts))
    out.append("const char* const kScriptCodes[] = {%s};" % ", ".join('"%s"' % n for n in names))
    out.append("const std::size_t kScriptCodeCount = %d;\n" % len(names))
    out.append("}  // namespace jage::text::data\n")
    path = os.path.join(root, "engine", "text", "src", "unicode_segmentation_data.cpp")
    open(path, "w", encoding="utf-8", newline="\n").write("\n".join(out))
    print("wrote", path, "line break ranges", len(lb_starts), "grapheme", len(gcb_starts), "emoji", len(em_starts), "script", len(sc_starts))


THAI_HEADER = """// Generated by tools/text/generate_segmentation_tables.py from the ICU Thai word list
// (icu4c/source/data/brkitr/dictionaries/thaidict.txt, ICU release-79.1, SHA-256 {sha}),
// Copyright (c) 2006-2015 International Business Machines Corporation, Apple Inc., Unicode, Inc. and
// others, distributed under the Unicode License v3 (https://www.unicode.org/license.txt) like the
// Unicode Character Database. {count} words. Do not edit by hand - regenerate when updating the list.
// Layout: the words in code point order, front coded: per word the number of leading bytes shared with the
// previous word, then the remaining bytes, then 0. A byte is a code point of U+0E01..U+0E5B minus U+0DFF.
#include "jage/text/unicode_data.hpp"

namespace jage::text::data {{
"""


def write_thai(root, thaidict):
    raw = open(thaidict, "rb").read()
    sha = hashlib.sha256(raw).hexdigest()
    words = set()
    skipped = 0
    for line in raw.decode("utf-8").splitlines():
        w = line.lstrip("﻿").strip()
        if not w or w.startswith("#"):
            continue
        if any(not (0x0E01 <= ord(c) <= 0x0E5B) for c in w):
            skipped += 1
            continue
        words.add(w)
    ordered = sorted(words)
    encoded = []
    prev = b""
    for w in ordered:
        b = bytes(ord(c) - 0x0DFF for c in w)
        shared = 0
        while shared < len(prev) and shared < len(b) and prev[shared] == b[shared]:
            shared += 1
        encoded.append(bytes([shared]) + b[shared:] + b"\x00")
        prev = b
    blob = b"".join(encoded)
    out = [THAI_HEADER.format(sha=sha, count=len(ordered))]
    out.append("const std::uint8_t kThaiWords[] = {\n%s\n};" % int_array(list(blob), 24, "{}"))
    out.append("const std::size_t kThaiWordsSize = %d;" % len(blob))
    out.append("const std::size_t kThaiWordCount = %d;\n" % len(ordered))
    out.append("}  // namespace jage::text::data\n")
    path = os.path.join(root, "engine", "text", "src", "thai_dictionary_data.cpp")
    open(path, "w", encoding="utf-8", newline="\n").write("\n".join(out))
    print("wrote", path, len(ordered), "words,", len(blob), "bytes,", skipped, "entries skipped")


if __name__ == "__main__":
    if len(sys.argv) != 5:
        raise SystemExit(__doc__)
    write_segmentation(sys.argv[4], sys.argv[2], sys.argv[1])
    write_thai(sys.argv[4], sys.argv[3])
