#include "speech_letters.hpp"

#include <algorithm>
#include <array>
#include <string>

#include "jage/text/language.hpp"
#include "jage/text/segmentation.hpp"
#include "jage/text/unicode.hpp"

namespace jage::assets::speech {
namespace {
using enum Viseme;

enum Place : std::uint8_t { Anywhere, First, Last };  // where in a word a rule holds
struct Rule {
    std::u32string_view letters;
    std::array<Sound, 3> sounds{};
    Place place = Anywhere;
};

// Longer spellings stand before the ones they begin with.
constexpr Rule kGerman[] = {
    {U"tsch", {{{DD, 6}, {CH, 12}}}}, {U"auch", {{{AA, 9}, {OU, 8}, {KK, 9}}}},
    {U"sch", {{{CH, 13}}}}, {U"ach", {{{AA, 12}, {KK, 9}}}}, {U"och", {{{OH, 12}, {KK, 9}}}}, {U"uch", {{{OU, 13}, {KK, 9}}}}, {U"chs", {{{KK, 6}, {SS, 10}}}},
    {U"ch", {{{CH, 11}}}}, {U"ck", {{{KK, 8}}}}, {U"ng", {{{NN, 10}}}}, {U"nk", {{{NN, 6}, {KK, 8}}}}, {U"qu", {{{KK, 6}, {FF, 8}}}}, {U"pf", {{{PP, 5}, {FF, 9}}}},
    {U"ph", {{{FF, 11}}}}, {U"th", {{{DD, 8}}}}, {U"st", {{{CH, 10}, {DD, 6}}}, First}, {U"sp", {{{CH, 10}, {PP, 6}}}, First}, {U"tz", {{{DD, 4}, {SS, 10}}}},
    {U"ei", {{{AA, 9}, {IH, 8}}}}, {U"ai", {{{AA, 9}, {IH, 8}}}}, {U"ie", {{{IH, 17}}}}, {U"eu", {{{OH, 9}, {IH, 8}}}}, {U"\u00e4u", {{{OH, 9}, {IH, 8}}}}, {U"au", {{{AA, 9}, {OU, 8}}}},
    {U"aa", {{{AA, 18}}}}, {U"ee", {{{E, 18}}}}, {U"oo", {{{OH, 18}}}}, {U"ah", {{{AA, 18}}}}, {U"eh", {{{E, 18}}}}, {U"ih", {{{IH, 17}}}}, {U"oh", {{{OH, 18}}}}, {U"uh", {{{OU, 18}}}},
    {U"\u00e4h", {{{E, 18}}}}, {U"\u00f6h", {{{OH, 18}}}}, {U"\u00fch", {{{OU, 18}}}}, {U"\u00e4", {{{E, 13}}}}, {U"\u00f6", {{{OH, 13}}}}, {U"\u00fc", {{{OU, 12}}}},
    {U"er", {{{E, 9}, {AA, 5}}}, Last}, {U"en", {{{E, 5}, {NN, 8}}}, Last}, {U"z", {{{DD, 4}, {SS, 10}}}}, {U"v", {{{FF, 10}}}}, {U"w", {{{FF, 9}}}}, {U"j", {{{IH, 7}}}}, {U"y", {{{OU, 12}}}},
};
constexpr Rule kEnglish[] = {
    {U"tion", {{{CH, 9}, {NN, 9}}}}, {U"sion", {{{CH, 9}, {NN, 9}}}}, {U"ough", {{{OH, 14}}}}, {U"augh", {{{OH, 15}}}},
    {U"tch", {{{DD, 4}, {CH, 10}}}}, {U"igh", {{{AA, 9}, {IH, 8}}}}, {U"dge", {{{DD, 4}, {CH, 9}}}},
    {U"ch", {{{CH, 11}}}}, {U"sh", {{{CH, 12}}}}, {U"th", {{{TH, 9}}}}, {U"ph", {{{FF, 10}}}}, {U"wh", {{{OU, 7}}}}, {U"ck", {{{KK, 8}}}}, {U"ng", {{{NN, 10}}}},
    {U"qu", {{{KK, 6}, {OU, 6}}}}, {U"kn", {{{NN, 8}}}, First}, {U"wr", {{{RR, 9}}}, First}, {U"gh", {}},
    {U"ee", {{{IH, 17}}}}, {U"ea", {{{IH, 16}}}}, {U"oo", {{{OU, 16}}}}, {U"ou", {{{AA, 9}, {OU, 8}}}}, {U"ow", {{{OH, 9}, {OU, 8}}}}, {U"oa", {{{OH, 16}}}}, {U"ai", {{{E, 9}, {IH, 7}}}},
    {U"ay", {{{E, 9}, {IH, 7}}}}, {U"ey", {{{E, 8}, {IH, 6}}}}, {U"oi", {{{OH, 9}, {IH, 8}}}}, {U"oy", {{{OH, 9}, {IH, 8}}}}, {U"au", {{{OH, 16}}}}, {U"aw", {{{OH, 16}}}}, {U"ew", {{{OU, 14}}}},
    {U"ce", {{{SS, 10}}}, Last}, {U"ge", {{{CH, 9}}}, Last}, {U"es", {{{SS, 11}}}, Last}, {U"ed", {{{DD, 8}}}, Last}, {U"ce", {{{SS, 10}, {E, 10}}}}, {U"ci", {{{SS, 10}, {IH, 10}}}}, {U"cy", {{{SS, 10}, {IH, 11}}}},
    {U"e", {}, Last}, {U"y", {{{IH, 7}}}, First}, {U"y", {{{IH, 12}}}}, {U"j", {{{CH, 9}}}}, {U"w", {{{OU, 7}}}}, {U"i", {{{IH, 11}}}},
};
constexpr Rule kLatin[] = {
    {U"eau", {{{OH, 15}}}}, {U"sch", {{{CH, 12}}}}, {U"ch", {{{CH, 11}}}}, {U"sh", {{{CH, 12}}}}, {U"ph", {{{FF, 10}}}}, {U"th", {{{DD, 8}}}}, {U"ck", {{{KK, 8}}}}, {U"ng", {{{NN, 10}}}},
    {U"gn", {{{NN, 10}}}}, {U"qu", {{{KK, 8}}}}, {U"ou", {{{OU, 14}}}}, {U"ce", {{{SS, 10}, {E, 10}}}}, {U"ci", {{{SS, 10}, {IH, 10}}}},
    {U"a", {{{AA, 13}}}}, {U"b", {{{PP, 7}}}}, {U"c", {{{KK, 8}}}}, {U"d", {{{DD, 7}}}}, {U"e", {{{E, 11}}}}, {U"f", {{{FF, 10}}}}, {U"g", {{{KK, 7}}}}, {U"h", {{{E, 4}}}}, {U"i", {{{IH, 11}}}},
    {U"j", {{{CH, 9}}}}, {U"k", {{{KK, 8}}}}, {U"l", {{{NN, 8}}}}, {U"m", {{{PP, 9}}}}, {U"n", {{{NN, 8}}}}, {U"o", {{{OH, 13}}}}, {U"p", {{{PP, 8}}}}, {U"q", {{{KK, 8}}}}, {U"r", {{{RR, 8}}}},
    {U"s", {{{SS, 11}}}}, {U"t", {{{DD, 8}}}}, {U"u", {{{OU, 12}}}}, {U"v", {{{FF, 9}}}}, {U"w", {{{OU, 7}}}}, {U"x", {{{KK, 6}, {SS, 9}}}}, {U"y", {{{IH, 11}}}}, {U"z", {{{SS, 11}}}},
    {U"\u00df", {{{SS, 12}}}}, {U"\u00e6", {{{E, 13}}}}, {U"\u0153", {{{OH, 13}}}}, {U"\u00f8", {{{OH, 13}}}}, {U"\u00e7", {{{SS, 10}}}}, {U"\u00f1", {{{NN, 11}}}}, {U"\u0142", {{{OU, 7}}}}, {U"\u0131", {{{IH, 11}}}},
    {U"\u015f", {{{CH, 11}}}}, {U"\u0161", {{{CH, 11}}}}, {U"\u017e", {{{CH, 10}}}}, {U"\u010d", {{{CH, 10}}}}, {U"\u015b", {{{CH, 11}}}},
};

// The small form of a Latin letter; everything else as it is.
char32_t small(char32_t c) noexcept {
    if (c >= U'A' && c <= U'Z') return c + 32;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
    if (c == 0x1E9E) return 0xDF;
    if (c >= 0x139 && c <= 0x148) return (c & 1) != 0 ? c + 1 : c;
    if (c == 0x178) return 0xFF;
    if (c >= 0x179 && c <= 0x17E) return (c & 1) != 0 ? c + 1 : c;
    if (c >= 0x100 && c <= 0x177 && c != 0x130 && c != 0x131 && c != 0x138 && c != 0x149) return c | 1;
    return c;
}

bool knows(std::span<const Rule> rules, char32_t c) noexcept { return std::ranges::any_of(rules, [c](const Rule& r) { return r.letters.size() == 1 && r.letters[0] == c; }); }

const Rule* rule_at(std::span<const Rule> rules, std::u32string_view word, std::size_t at) noexcept {
    for (const Rule& r : rules) {
        if (word.substr(at, r.letters.size()) != r.letters) continue;
        const bool last = at + r.letters.size() == word.size();
        if (r.place == Anywhere || (r.place == First && at == 0 && !last) || (r.place == Last && last && at >= 2)) return &r;
    }
    return nullptr;
}

void spell(std::u32string_view word, std::span<const Rule> own, std::vector<Sound>& out) {
    for (std::size_t at = 0; at < word.size();) {
        // a doubled consonant sounds once
        if (at + 1 < word.size() && word[at] == word[at + 1] && std::u32string_view(U"bcdfgklmnprstvz").find(word[at]) != std::u32string_view::npos) { ++at; continue; }
        const Rule* r = rule_at(own, word, at);
        if (r == nullptr) r = rule_at(kLatin, word, at);
        if (r == nullptr) { ++at; continue; }
        for (const Sound& s : r->sounds) if (s.length != 0) out.push_back(s);
        at += r->letters.size();
    }
}

bool closing(char32_t c) noexcept {
    return c == U'"' || c == U'\'' || c == U')' || c == U']' || c == 0xBB || c == 0xAB || c == 0x2018 || c == 0x2019 || c == 0x201C || c == 0x201D || c == 0x300D || c == 0x300F || c == 0xFF09;
}
Pause pause_of(char32_t c) noexcept {
    switch (c) {
        case U'.': case U'!': case U'?': case 0x2026: case 0x3002: case 0xFF01: case 0xFF1F: case 0xFF0E: case 0x061F: case 0x06D4: case 0x0964: return Pause::Sentence;
        case U',': case U';': case U':': case U'-': case 0x2013: case 0x2014: case 0x3001: case 0xFF0C: case 0xFF1A: case 0xFF1B: case 0x060C: case 0x061B: return Pause::Clause;
        default: return Pause::None;
    }
}
bool blank(char32_t c) noexcept { return c == U' ' || c == U'\t' || c == U'\n' || c == U'\r' || c == 0xA0 || c == 0x202F || c == 0x3000 || c == 0x200B; }

// the text without the UI's markup tags: `<b>`, `</color>`, `<#ff8800>`
std::vector<char32_t> without_tags(std::string_view text) {
    std::vector<char32_t> all, out;
    text::utf8_decode(text, all);
    out.reserve(all.size());
    for (std::size_t i = 0; i < all.size(); ++i) {
        if (all[i] == U'<' && i + 1 < all.size()) {
            const char32_t n = all[i + 1];
            const bool tag = n == U'/' || n == U'#' || (small(n) >= U'a' && small(n) <= U'z');
            std::size_t end = i + 1;
            while (tag && end < all.size() && all[end] != U'>' && all[end] != U'<' && all[end] != U'\n') ++end;
            if (tag && end < all.size() && all[end] == U'>') { i = end; continue; }
        }
        if (all[i] != U'\r') out.push_back(all[i]);
    }
    return out;
}
}  // namespace

Letters read_letters(std::string_view text, std::string_view language) {
    Letters out;
    out.text = without_tags(text);
    const std::string base = text::language_base(language);
    text::LineBreakOptions options;
    options.east_asian = base == "ja" || base == "zh" || base == "ko";
    std::vector<text::BreakKind> breaks;
    text::line_breaks(out.text, options, breaks);
    const std::span<const Rule> own = base == "de" ? std::span<const Rule>(kGerman) : base == "en" ? std::span<const Rule>(kEnglish) : std::span<const Rule>();

    std::size_t latin = 0, foreign = 0;
    std::u32string word;
    Chunk chunk;
    const auto end_word = [&] {
        if (!word.empty()) spell(word, own, out.sounds);
        word.clear();
    };
    for (std::size_t i = 0; i < out.text.size(); ++i) {
        const char32_t c = out.text[i];
        const std::string_view script = text::script_code(c);
        const bool letter = script != "Zyyy" && script != "Zinh" && script != "Zzzz";
        const bool wide = script == "Hani" || script == "Hira" || script == "Kana" || script == "Hang" || (c >= 0x3000 && c <= 0x303F) || (c >= 0xFF01 && c <= 0xFF60);
        if (text::canonical_combining_class(c) == 0) chunk.cells += wide ? 2 : 1;
        if (letter && chunk.length == 0) chunk.capital = small(c) != c || script != "Latn";
        if (script == "Latn") {
            char32_t s = small(c);
            if (!knows(own, s) && !knows(kLatin, s)) {
                std::string one;
                text::utf8_append(one, s);
                s = text::utf8_first(text::nfd(one));
            }
            word.push_back(s);
            ++latin;
            chunk.length += 10;
        } else {
            // an apostrophe stays inside its word
            if (!((c == U'\'' || c == 0x2019) && !word.empty())) end_word();
            if (c >= U'0' && c <= U'9') {
                for (const Sound s : {Sound{SS, 9}, Sound{E, 12}, Sound{NN, 9}}) out.sounds.push_back(s);
                chunk.length += 30;
            } else if (letter && text::canonical_combining_class(c) == 0) {
                ++foreign;
                chunk.length += script == "Hani" || script == "Hang" ? 25 : script == "Hira" || script == "Kana" ? 17 : 10;
            }
        }
        if (i + 1 < out.text.size() && breaks[i + 1] == text::BreakKind::None) continue;
        end_word();
        chunk.end = static_cast<std::uint32_t>(i + 1);
        chunk.sounds = static_cast<std::uint32_t>(out.sounds.size()) - chunk.first_sound;
        std::size_t last = i + 1;
        while (last > chunk.begin && (blank(out.text[last - 1]) || closing(out.text[last - 1]))) --last;
        if (last > chunk.begin) chunk.pause = pause_of(out.text[last - 1]);
        if (i + 1 < out.text.size() && breaks[i + 1] == text::BreakKind::Mandatory) chunk.pause = Pause::Line;
        // punctuation alone belongs to the chunk before it
        if (chunk.length == 0 && !out.chunks.empty()) {
            Chunk& before = out.chunks.back();
            before.end = chunk.end;
            before.cells += chunk.cells;
            before.pause = std::max(before.pause, chunk.pause);
        } else {
            out.chunks.push_back(chunk);
        }
        chunk = Chunk{};
        chunk.begin = static_cast<std::uint32_t>(i + 1);
        chunk.first_sound = static_cast<std::uint32_t>(out.sounds.size());
    }
    if (foreign > latin) out.sounds.clear();
    if (out.sounds.empty()) {
        for (Chunk& c : out.chunks) c.first_sound = c.sounds = 0;
    } else {
        for (Chunk& c : out.chunks) {
            std::uint32_t length = 0;
            for (std::uint32_t s = 0; s < c.sounds; ++s) length += out.sounds[c.first_sound + s].length;
            c.length = length;
        }
    }
    return out;
}

}  // namespace jage::assets::speech
