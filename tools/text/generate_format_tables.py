#!/usr/bin/env python3
"""Generates the number and Gregorian date tables of jage::text (jage/text/format.hpp) as C++ from
cldr-json 48.0.0, the main data of the 31 Steam languages:
  <cldr dir>/cldr-json/cldr-numbers-full/main/<id>/numbers.json
  <cldr dir>/cldr-json/cldr-dates-full/main/<id>/ca-gregorian.json
Every input file is checked against the SHA-256 pinned below; a file that differs is refused.
Output: engine/text/src/cldr_format_data.cpp
Usage: python3 tools/text/generate_format_tables.py [--fetch] <cldr dir> <repo root>
  --fetch downloads the inputs from the cldr-json tag into <cldr dir> first (the hashes are checked as always).
The patterns are converted into .NET's letters as .NET's ICU loader converts them (manual 12, "Number and date formats").
"""
import hashlib
import json
import os
import sys
import urllib.request

CLDR_TAG = "48.0.0"
URL = "https://raw.githubusercontent.com/unicode-org/cldr-json/" + CLDR_TAG + "/cldr-json/"

# Steam language code -> CLDR id (engine/text/src/language.cpp, steam_languages)
ROWS = [
    ("ar", "ar"), ("bg", "bg"), ("cs", "cs"), ("da", "da"), ("de", "de"), ("el", "el"), ("en", "en"), ("es", "es"),
    ("es-419", "es-419"), ("fi", "fi"), ("fr", "fr"), ("hu", "hu"), ("id", "id"), ("it", "it"), ("ja", "ja"), ("ko", "ko"),
    ("ms", "ms"), ("nb", "nb"), ("nl", "nl"), ("pl", "pl"), ("pt", "pt-PT"), ("pt-BR", "pt"), ("ro", "ro"), ("ru", "ru"),
    ("sv", "sv"), ("th", "th"), ("tr", "tr"), ("uk", "uk"), ("vi", "vi"), ("zh-CN", "zh"), ("zh-TW", "zh-Hant"),
]
# the year .NET's culture of the language counts in: th defaults to the Thai Buddhist calendar
YEAR_OFFSET = {"th": 543}

PINNED = {}  # relative path -> sha256, filled from PINNED_TEXT
PINNED_TEXT = """
9335ee0d20cee9bacd2a2fc81ec5e65eb16b1432a6848d4f8cc9539c8b350499 cldr-dates-full/main/ar/ca-gregorian.json
de5704989b1d6dc23e77b03a7d9209fb51d41529dc67c86b33d7c699f3fa60af cldr-dates-full/main/bg/ca-gregorian.json
9f1de817ce3a55ed34085611341e40ebb7115a18806c6e8de43033f91008be04 cldr-dates-full/main/cs/ca-gregorian.json
b942a87e2bd4341e6fd62113410b476bd6568c825e44c25aa03872d6c4455a11 cldr-dates-full/main/da/ca-gregorian.json
e1b30072cdaa0e511b92d1e1dcf556ff46b5174d41250c071198e5e0797e61d9 cldr-dates-full/main/de/ca-gregorian.json
950be29ce5dc8858059b075c55041c2cc28278e0e6ef10bf0534678dfa0e976c cldr-dates-full/main/el/ca-gregorian.json
22fe41db0ac6d90d92c709c6aa5cca8f15bdb20e10200cbdb92b1fbe6532eca3 cldr-dates-full/main/en/ca-gregorian.json
b7dbc24d8923cc1646a24f693c8a795cf6da7b50e527aed2a08686823ef0d57f cldr-dates-full/main/es-419/ca-gregorian.json
d012a3768036f8df3c30093f60daef41c1267bb73fcd710d39e8b2debfd5c68d cldr-dates-full/main/es/ca-gregorian.json
5afe7c7856f82f3401b71cc06b4b408eb6d2c9fd6b14ab58801c1db12f43e93c cldr-dates-full/main/fi/ca-gregorian.json
0a82c7914d023e375888e914d63be846cb9815c03db25308ae303c1ce3d8bace cldr-dates-full/main/fr/ca-gregorian.json
475973a2a4cb6aa74e08f71e9adc5e6decebb06985ceb783da9e5b3cc1bc0220 cldr-dates-full/main/hu/ca-gregorian.json
b622a60800695f4c9e44efce7d73c47722abf560d825262750f0dac85369301f cldr-dates-full/main/id/ca-gregorian.json
a26e266420d0e6964b2dcfe92866b1c0a7c492ce3543ba9a079866a45f1315ee cldr-dates-full/main/it/ca-gregorian.json
9f0137537ad7e6ecee54ba086ab6dac7dfe166b7268417910d105854bfec7923 cldr-dates-full/main/ja/ca-gregorian.json
19b560c3d10f856f0d104bc3e184feb7f6beb07626a3dfa7530f96bd75434183 cldr-dates-full/main/ko/ca-gregorian.json
77c17a1ea9204ead469a19c2a719a5305196cf75a1f77817abb155fa4668196f cldr-dates-full/main/ms/ca-gregorian.json
5bc8f0fd5bacb43ed4cca8a714af5a6a70460ba32b1347a1ed5a33216fa39445 cldr-dates-full/main/nb/ca-gregorian.json
f16915e27186ee8b6e0eb4394576cdfa770c4b16670fad061be70cdb4b8dc8d5 cldr-dates-full/main/nl/ca-gregorian.json
2fe4676a2a6b7647de734c1c54529b17719fb59f2119e08f2f211ff955a34db1 cldr-dates-full/main/pl/ca-gregorian.json
c3022fd8556ffc714c9b15724d6521eb1bb6fc9af12608d9e7578da81609c44e cldr-dates-full/main/pt-PT/ca-gregorian.json
2a83b7f6f427939b21ce24b99ff6b3b317a9a547e0b56c4c337f1e3224aaef49 cldr-dates-full/main/pt/ca-gregorian.json
13f30f09f33cab47c379faf274c5aba1bc8fd64d045f21ddaf826d56b2608cd5 cldr-dates-full/main/ro/ca-gregorian.json
3edacf158d2ae8e2ffdda73b95899b72caf23db10e06daa807ec3d32bf0eb5fa cldr-dates-full/main/ru/ca-gregorian.json
83e5140ecdca9c30f7f423f678eb7698627030cd07717a81fe783f357f9aa67b cldr-dates-full/main/sv/ca-gregorian.json
84daa66b1f269eb8233565c936d968ea6bf05f3000b89041fc92ed2adc2a1bf7 cldr-dates-full/main/th/ca-gregorian.json
b50aedb540f7b1f81ffd36e1eb531454cea428896be9d49d8b633d43d7657077 cldr-dates-full/main/tr/ca-gregorian.json
860eb7ad1f6ad34749b8a21299be123b755d60339ea32f8e11dbc296607b2f5f cldr-dates-full/main/uk/ca-gregorian.json
5529e0ed0b301cec3f4f5ec0fc86c27d346a572ff5df0f719a5c2e5cb9f5b239 cldr-dates-full/main/vi/ca-gregorian.json
320e9a6189975be0fb0f7a6f0d34eff5e071057e72a756d74a53374d5a0e954f cldr-dates-full/main/zh-Hant/ca-gregorian.json
ccfd1009195d19925e7543b2757b0d957a061550de99852e477d9a016a810023 cldr-dates-full/main/zh/ca-gregorian.json
ce31f4202130247af5c81d7bb13894cbe40cba642b441ab409df19af3f9fe773 cldr-numbers-full/main/ar/numbers.json
0fd73012d17589670ee8496214da51ff225ba8b08829f57e124d3847ed61140a cldr-numbers-full/main/bg/numbers.json
a982c4c839bb38efcad62bf1fb52839556aaa53111d4abafcd3287a682f8af4b cldr-numbers-full/main/cs/numbers.json
52c788d31ef79bf28657cd842ea1af6807c7f94ecd243af90941ed8093da27db cldr-numbers-full/main/da/numbers.json
e8ab22c6d7a1ed1f1fc71c4bf0da7ba57a32a46c7ead5ad8e36f40563c18c00f cldr-numbers-full/main/de/numbers.json
3ab681d2fc74096ee421c6224474d69e70ed58f81b5a1a9cc326aa23dfa29092 cldr-numbers-full/main/el/numbers.json
07a58e473f6d28dcc5d5562539d3ab5c8fbe37e435414969e3a2672525a80d5f cldr-numbers-full/main/en/numbers.json
1384f61d61f1422d89c3f48abbd64f305a0d8817714f1f3ecb6a50390a6b007f cldr-numbers-full/main/es-419/numbers.json
c479642ce277f82b1c40ea0d7092cc5894a38767fb6c7d33c47fbef26eed3c0b cldr-numbers-full/main/es/numbers.json
b50c0109dd3e7456b112a8cfd7166b5e73e114f92cd20cf9003d71c42cbccc49 cldr-numbers-full/main/fi/numbers.json
f18f89da2e35b477626c21577e509583cd7831e651caccef2d82799b5c8c93e8 cldr-numbers-full/main/fr/numbers.json
1239df89f7c10584d817195cd143de897f1dbea9e4413b2ab690b7c12b99ab99 cldr-numbers-full/main/hu/numbers.json
987609412c51e5cc6f11a70ecad5038fa46254b098e66e3d1689c2668f051b7a cldr-numbers-full/main/id/numbers.json
0b28ad235651ece39b60584a347df7fad6d9f4a916ceb405b89d5acdb1e1766b cldr-numbers-full/main/it/numbers.json
5892d4e7a0a6768eb10f4d471c8b15c1642f30eaccf5e44d17bb1ce17f08a376 cldr-numbers-full/main/ja/numbers.json
2d6014a9d294f011f93524d6c642a1263b4e7f80f490a46dce5ea404800f5edf cldr-numbers-full/main/ko/numbers.json
1da76a30872758efd7841c07f5c5e5c9b0b2b578ce6e7a9bd60945787a8e8d90 cldr-numbers-full/main/ms/numbers.json
b76e5509e3406fd34fd6b91d1a50e86378bde3c45cf2156decde4f92872a410a cldr-numbers-full/main/nb/numbers.json
13d755dac1f0b9fd314d7cee083ddc530a924d3797978ce4a254c13656ad83b8 cldr-numbers-full/main/nl/numbers.json
746b197d4b4920ece76d1eab6a56790da12608e01bef98e74b5ae5b9132877e2 cldr-numbers-full/main/pl/numbers.json
c6e79037fea5b67f438c518f0e815b945297f812eb96d1b532549367941e8a4d cldr-numbers-full/main/pt-PT/numbers.json
a9ffb67f72a8c8d185e0d12100ebe131c9b49115d2b75001fcf7782b7d63afdc cldr-numbers-full/main/pt/numbers.json
e2fa10e4ea3494f0eda7c2102ecb808f53af95eb50fec07a73bf366f2b6fc395 cldr-numbers-full/main/ro/numbers.json
e6f4cbfea69b3b3a21c0858b94f7b4cd42d0fcb60782ca94f39c92187251ea9f cldr-numbers-full/main/ru/numbers.json
ddac28bb8212b28dacc9eebbedf1d3a2254ee12150f6150a36bd5c309b9e0efc cldr-numbers-full/main/sv/numbers.json
26e45e9e5ef83e01225d927acce57104a76ea4db60b6088ae20251a61ad38f49 cldr-numbers-full/main/th/numbers.json
88d5658ec7e6f1cb6f9056986ceae636b3d4b0cb07199a433074d6d21da3d204 cldr-numbers-full/main/tr/numbers.json
381561ae3773e06016eac499492628dffbacfeb176dd44907ebdbc92fad41285 cldr-numbers-full/main/uk/numbers.json
1c3159b73e1fa10943ead03a88efca618c07846a6bb3034e63035cc2a4fe9c3f cldr-numbers-full/main/vi/numbers.json
705585a92dd04b04383ada2900f743b70f42bd3928e95294fcc3e747d2bf8a4d cldr-numbers-full/main/zh-Hant/numbers.json
dbdbc861785efb5e6d77f90cfd0f838f0369e6ab4ea2e093ca1fb07655f23eaf cldr-numbers-full/main/zh/numbers.json
"""


def rel_numbers(cid):
    return "cldr-numbers-full/main/" + cid + "/numbers.json"


def rel_dates(cid):
    return "cldr-dates-full/main/" + cid + "/ca-gregorian.json"


def inputs():
    out = []
    for _, cid in ROWS:
        out += [rel_numbers(cid), rel_dates(cid)]
    return out


def load_pins():
    for line in PINNED_TEXT.strip().splitlines():
        digest, path = line.split()
        PINNED[path] = digest


def fetch(root):
    for rel in inputs():
        path = os.path.join(root, "cldr-json", rel)
        if os.path.exists(path):
            continue
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with urllib.request.urlopen(URL + rel, timeout=60) as r:
            data = r.read()
        with open(path, "wb") as f:
            f.write(data)


def read_checked(root, rel, total):
    data = open(os.path.join(root, "cldr-json", rel), "rb").read()
    digest = hashlib.sha256(data).hexdigest()
    if PINNED.get(rel) != digest:
        sys.exit(rel + ": SHA-256 " + digest + " is not the pinned " + PINNED.get(rel, "(none)"))
    total.update(rel.encode() + b"\0" + digest.encode() + b"\n")
    return json.loads(data.decode("utf-8"))


def count_run(p, i):
    j = i
    while j < len(p) and p[j] == p[i]:
        j += 1
    return j - i


def convert_pattern(p, kind):
    """A CLDR date or time pattern in .NET's letters; kind is "date" or "time"."""
    out = []
    i = 0
    while i < len(p):
        c = p[i]
        if c == "'":
            j = p.find("'", i + 1)
            if j < 0:
                sys.exit("unterminated quote in " + p)
            out.append(p[i:j + 1])
            i = j + 1
            continue
        if not c.isalpha():
            out.append(c)
            i += 1
            continue
        n = count_run(p, i)
        i += n
        if c == "y":
            out.append("y" * (4 if n == 1 else n))
        elif c in "ML":
            out.append("M" * n)
        elif c == "d":
            out.append("d" * n)
        elif c in "Eec":
            out.append("dddd" if n >= 4 else "ddd")
        elif c in "hH":
            out.append(c * n)
        elif c == "K":
            out.append("h" * n)
        elif c == "k":
            out.append("H" * n)
        elif c in "ms":
            out.append(c * n)
        elif c in "abB":
            out.append("tt")
        else:
            sys.exit("a " + kind + " pattern letter the formatter does not carry: " + c + " in " + p)
    text = "".join(out)
    if kind == "date":
        text = widen_first_two_digit_year(text)
    return text


def widen_first_two_digit_year(p):
    """.NET's short date: the first unquoted "yy" (exactly two) becomes "yyyy"."""
    i = 0
    while i < len(p):
        if p[i] == "'":
            i = p.find("'", i + 1) + 1
            continue
        if p[i] == "y":
            n = count_run(p, i)
            return p[:i] + "yyyy" + p[i + n:] if n == 2 else p
        i += 1
    return p


def separator(p, letters):
    """.NET's GetSeparator: the text between the first run of one of letters and the next such letter, quotes removed."""
    def index_of(start):
        quoted = False
        for k in range(start, len(p)):
            if not quoted and p[k] in letters:
                return k
            if p[k] == "'":
                quoted = not quoted
        return -1
    i = index_of(0)
    if i < 0:
        return ""
    i += count_run(p, i)
    j = index_of(i)
    if j < 0:
        return ""
    return p[i:j].replace("'", "")


def group_sizes(pattern):
    integer = pattern.split(";")[0].split(".")[0]
    groups = integer.split(",")
    if len(groups) == 1:
        return 0, 0
    primary = len(groups[-1])
    secondary = len(groups[-2]) if len(groups) > 2 else primary
    return primary, secondary


def max_fraction(pattern):
    first = pattern.split(";")[0]
    return len(first.split(".")[1]) if "." in first else 0


def row(code, cid, root, total):
    n = read_checked(root, rel_numbers(cid), total)["main"][cid]["numbers"]
    g = read_checked(root, rel_dates(cid), total)["main"][cid]["dates"]["calendars"]["gregorian"]
    sym = n["symbols-numberSystem-latn"]
    standard = n["decimalFormats-numberSystem-latn"]["standard"]
    if ";" in standard:
        sys.exit(cid + ": a decimal pattern with its own negative form")
    primary, secondary = group_sizes(standard)
    months = lambda ctx, width: [g["months"][ctx][width][str(m)] for m in range(1, 13)]
    day_keys = ["sun", "mon", "tue", "wed", "thu", "fri", "sat"]
    days = lambda width: [g["days"]["stand-alone"][width][k] for k in day_keys]
    periods = g["dayPeriods"]["format"]["abbreviated"]
    times = g["timeFormats"]
    short_time = times["short"].replace("\u202f", " ")
    short_date = convert_pattern(g["dateFormats"]["short"], "date")
    return {
        "code": code,
        "decimal": sym["decimal"], "group": sym["group"], "minus": sym["minusSign"], "plus": sym["plusSign"],
        "percent": sym["percentSign"], "per_mille": sym["perMille"], "nan": sym["nan"], "infinity": sym["infinity"],
        "primary": primary, "secondary": secondary, "decimals": max_fraction(standard),
        "months": months("stand-alone", "wide"), "months_abbreviated": months("stand-alone", "abbreviated"),
        "months_genitive": months("format", "wide"), "months_abbreviated_genitive": months("format", "abbreviated"),
        "days": days("wide"), "days_abbreviated": days("abbreviated"),
        "am": periods["am"], "pm": periods["pm"],
        "date_separator": separator(short_date, "dyM"),
        "time_separator": separator(convert_pattern(times["medium"], "time"), "Hhms"),
        "short_date": short_date, "short_time": convert_pattern(short_time, "time"),
        "year_offset": YEAR_OFFSET.get(code, 0),
    }


def invariant():
    return {
        "code": "", "decimal": ".", "group": ",", "minus": "-", "plus": "+", "percent": "%", "per_mille": "‰",
        "nan": "NaN", "infinity": "Infinity", "primary": 3, "secondary": 3, "decimals": 2,
        "months": ["January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"],
        "months_abbreviated": ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"],
        "days": ["Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"],
        "days_abbreviated": ["Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"],
        "am": "AM", "pm": "PM", "date_separator": "/", "time_separator": ":", "short_date": "MM/dd/yyyy", "short_time": "HH:mm",
        "year_offset": 0,
    }


def cpp(s):
    out = '"'
    escaped = False
    for ch in s:
        o = ord(ch)
        if escaped and ch in "0123456789abcdefABCDEF":
            out += '" "'
        escaped = False
        if ch in '"\\':
            out += "\\" + ch
        elif 0x20 <= o < 0x7F:
            out += ch
        else:
            out += "".join("\\x%02x" % b for b in ch.encode("utf-8"))
            escaped = True
    return out + '"'


def emit(r):
    def names(key):
        return "{" + ", ".join(cpp(x) + "sv" for x in r[key]) + "}"
    inv = r["code"] == ""
    mg = names("months") if inv else names("months_genitive")
    mag = names("months_abbreviated") if inv else names("months_abbreviated_genitive")
    return (
        "    {" + cpp(r["code"]) + "sv,\n"
        "     {" + ", ".join(cpp(r[k]) + "sv" for k in ("decimal", "group", "minus", "plus", "percent", "per_mille", "nan", "infinity"))
        + ", " + str(r["primary"]) + ", " + str(r["secondary"]) + ", " + str(r["decimals"]) + "},\n"
        "     {" + names("months") + ",\n      " + names("months_abbreviated") + ",\n      " + mg + ",\n      " + mag + ",\n      "
        + names("days") + ",\n      " + names("days_abbreviated") + ",\n      "
        + ", ".join(cpp(r[k]) + "sv" for k in ("am", "pm", "date_separator", "time_separator", "short_date", "short_time"))
        + ", " + str(r["year_offset"]) + "}},\n"
    )


def main():
    args = [a for a in sys.argv[1:] if a != "--fetch"]
    if len(args) != 2:
        sys.exit(__doc__)
    cldr, root = args
    load_pins()
    if "--fetch" in sys.argv:
        fetch(cldr)
    total = hashlib.sha256()
    rows = [row(code, cid, cldr, total) for code, cid in ROWS]
    if [r["code"] for r in rows] != sorted(r["code"] for r in rows):
        sys.exit("ROWS are not sorted by code")
    header = (
        "// Generated by tools/text/generate_format_tables.py from the Unicode CLDR JSON data, CLDR version " + CLDR_TAG + "\n"
        "// (cldr-json tag " + CLDR_TAG + ": cldr-numbers-full numbers.json and cldr-dates-full ca-gregorian.json of the\n"
        "// 31 Steam languages; SHA-256 over the " + str(len(inputs())) + " checked inputs " + total.hexdigest() + ").\n"
        "// Source: https://github.com/unicode-org/cldr-json (Unicode License v3, https://www.unicode.org/license.txt).\n"
        "// Patterns are in .NET's letters. Time patterns write a plain space (U+0020) where CLDR 48 writes U+202F before\n"
        "// or after AM and PM. Do not edit by hand - regenerate when updating CLDR.\n"
    )
    body = (
        '#include "jage/text/format.hpp"\n\n'
        "namespace jage::text::data {\n\n"
        "using namespace std::string_view_literals;\n\n"
        "extern const LanguageFormat kInvariantFormat;\n"
        "extern const LanguageFormat kLanguageFormats[];\n"
        "extern const std::size_t kLanguageFormatCount;\n\n"
        "constexpr LanguageFormat kInvariantFormat =\n" + emit(invariant()).rstrip(",\n").replace("    {", "    {", 1) + ";\n\n"
        "constexpr LanguageFormat kLanguageFormats[] = {\n" + "".join(emit(r) for r in rows) + "};\n"
        "constexpr std::size_t kLanguageFormatCount = " + str(len(rows)) + ";\n\n"
        "}  // namespace jage::text::data\n"
    )
    open(os.path.join(root, "engine/text/src/cldr_format_data.cpp"), "w", encoding="utf-8", newline="\n").write(header + body)
    print("CLDR", CLDR_TAG, len(rows), "languages, inputs", total.hexdigest())


if __name__ == "__main__":
    main()
