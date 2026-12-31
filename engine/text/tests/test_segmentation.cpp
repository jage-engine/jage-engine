#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/test/test.hpp"
#include "jage/text/rtl.hpp"
#include "jage/text/segmentation.hpp"
#include "jage/text/unicode.hpp"
#include "test_support.hpp"

namespace t = jage::text;

namespace {
std::vector<char32_t> decode(std::string_view utf8) { std::vector<char32_t> cps; t::utf8_decode(utf8, cps); return cps; }

// "÷ 0041 × 0042 ÷": the code points and whether a break is allowed (÷) or not (×) before each and after the last.
struct ConformanceLine { std::vector<char32_t> cps; std::vector<bool> allowed; };
bool parse_conformance(std::string_view raw, ConformanceLine& out) {
    std::string_view line = raw.substr(0, raw.find('#'));
    out = ConformanceLine{};
    for (const std::string_view field : split(line, '\t')) {
        std::string_view f = trim(field);
        for (const std::string_view part : split(f, ' ')) {
            const std::string_view token = trim(part);
            if (token.empty()) continue;
            if (token == "\xC3\xB7") out.allowed.push_back(true);
            else if (token == "\xC3\x97") out.allowed.push_back(false);
            else out.cps.push_back(static_cast<char32_t>(std::strtoul(std::string(token).c_str(), nullptr, 16)));
        }
    }
    return !out.cps.empty() && out.allowed.size() == out.cps.size() + 1;
}

std::string visible(const std::vector<t::BreakKind>& breaks) { std::string s; for (std::size_t i = 1; i + 1 < breaks.size(); ++i) s += breaks[i] == t::BreakKind::None ? '.' : '|'; return s; }
std::vector<t::BreakKind> breaks_of(std::string_view utf8, const t::LineBreakOptions& o = {}) { std::vector<t::BreakKind> b; t::line_breaks(decode(utf8), o, b); return b; }
bool allowed_at(const std::vector<t::BreakKind>& b, std::size_t i) { return b[i] != t::BreakKind::None; }
}  // namespace

JAGE_TEST(grapheme, conformance_file_and_clusters) {
    std::string text;
    JAGE_CHECK(read_gzip(fixture("GraphemeBreakTest-17.0.0.txt.gz"), text));
    std::size_t total = 0, failures = 0;
    std::vector<std::uint8_t> boundaries;
    for (const std::string_view raw : split(text, '\n')) {
        ConformanceLine line;
        if (raw.empty() || raw[0] == '#' || !parse_conformance(raw, line)) continue;
        ++total;
        t::grapheme_boundaries(line.cps, boundaries);
        bool ok = boundaries.size() == line.allowed.size();
        for (std::size_t i = 0; ok && i < boundaries.size(); ++i) ok = (boundaries[i] != 0) == line.allowed[i];
        if (!ok) { if (failures < 10) std::printf("    %s\n", std::string(raw.substr(0, 90)).c_str()); ++failures; }
    }
    std::printf("    %zu lines, %zu failures\n", total, failures);
    JAGE_CHECK(total > 700 && failures == 0);
    // e + acute, a Japanese flag then a US flag, a family joined by ZWJ, a Hangul syllable of jamo and a Devanagari conjunct
    auto clusters = [](std::string_view s) { std::vector<char32_t> c = decode(s); std::vector<std::uint8_t> b; t::grapheme_boundaries(c, b); int n = 0; for (std::size_t i = 1; i < b.size(); ++i) n += b[i]; return n; };
    JAGE_CHECK(clusters("e\xCC\x81") == 1 && clusters("\xF0\x9F\x87\xAF\xF0\x9F\x87\xB5\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8") == 2);
    JAGE_CHECK(clusters("\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7") == 1);
    JAGE_CHECK(clusters("\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB") == 1 && clusters("\xE0\xA4\x95\xE0\xA5\x8D\xE0\xA4\xB7") == 1);
}

JAGE_TEST(line_break, conformance_file_and_kinsoku) {
    std::string text;
    JAGE_CHECK(read_gzip(fixture("LineBreakTest-17.0.0.txt.gz"), text));
    std::size_t total = 0, failures = 0;
    std::vector<t::BreakKind> breaks;
    t::LineBreakOptions plain;
    plain.words = false;
    for (const std::string_view raw : split(text, '\n')) {
        ConformanceLine line;
        if (raw.empty() || raw[0] == '#' || !parse_conformance(raw, line)) continue;
        ++total;
        t::line_breaks(line.cps, plain, breaks);
        bool ok = breaks.size() == line.allowed.size() && breaks.back() == t::BreakKind::Mandatory;
        for (std::size_t i = 1; ok && i + 1 < breaks.size(); ++i) ok = (breaks[i] != t::BreakKind::None) == line.allowed[i];
        if (!ok) { if (failures < 10) std::printf("    %s\n", std::string(raw.substr(0, 90)).c_str()); ++failures; }
    }
    std::printf("    %zu lines, %zu failures\n", total, failures);
    JAGE_CHECK(total > 19000 && failures == 0);
    // kinsoku shori: closing punctuation and small kana never start a line, opening brackets never end one
    t::LineBreakOptions strict, normal;
    normal.strictness = t::LineBreakStrictness::Normal;
    const auto japanese = breaks_of("\xE6\x97\xA5\xE6\x9C\xAC\xE3\x80\x82\xE3\x80\x8C\xE3\x81\x82\xE3\x82\x83\xE3\x80\x8D", strict);  // 日本。「あゃ」
    JAGE_CHECK(visible(japanese) == "|.|...");  // 日|本, 本.。 (closing), 。|「, 「.あ (opening), あ.ゃ (CJ is a non-starter), ゃ.」
    JAGE_CHECK(allowed_at(breaks_of("\xE3\x81\x82\xE3\x82\x83", normal), 1) && !allowed_at(breaks_of("\xE3\x81\x82\xE3\x82\x83", strict), 1));  // small ya after a: only the normal level may start a line with it
    JAGE_CHECK(allowed_at(breaks_of("\xE6\x97\xA5\xE6\x9C\xAC", strict), 1) && allowed_at(breaks_of("\xE6\x97\xA5\xE3\x80\x8C", strict), 1));  // between ideographs and before an opening bracket
}

JAGE_TEST(thai, dictionary_words_and_line_break_opportunities) {
    JAGE_CHECK(t::thai_dictionary_size() > 20000);
    auto words = [](std::string_view utf8) { std::vector<char32_t> c = decode(utf8); std::vector<std::uint8_t> b; t::thai_word_boundaries(c, b); std::string out; for (std::size_t i = 0; i < c.size(); ++i) { if (i > 0 && b[i]) out += '|'; t::utf8_append(out, c[i]); } return out; };
    JAGE_CHECK(words("\xE0\xB8\xAA\xE0\xB8\xA7\xE0\xB8\xB1\xE0\xB8\xAA\xE0\xB8\x94\xE0\xB8\xB5\xE0\xB8\x84\xE0\xB8\xA3\xE0\xB8\xB1\xE0\xB8\x9A") == "\xE0\xB8\xAA\xE0\xB8\xA7\xE0\xB8\xB1\xE0\xB8\xAA\xE0\xB8\x94\xE0\xB8\xB5|\xE0\xB8\x84\xE0\xB8\xA3\xE0\xB8\xB1\xE0\xB8\x9A");  // สวัสดี|ครับ
    JAGE_CHECK(words("\xE0\xB8\x89\xE0\xB8\xB1\xE0\xB8\x99\xE0\xB8\xA3\xE0\xB8\xB1\xE0\xB8\x81\xE0\xB8\xA0\xE0\xB8\xB2\xE0\xB8\xA9\xE0\xB8\xB2\xE0\xB9\x84\xE0\xB8\x97\xE0\xB8\xA2") == "\xE0\xB8\x89\xE0\xB8\xB1\xE0\xB8\x99|\xE0\xB8\xA3\xE0\xB8\xB1\xE0\xB8\x81|\xE0\xB8\xA0\xE0\xB8\xB2\xE0\xB8\xA9\xE0\xB8\xB2|\xE0\xB9\x84\xE0\xB8\x97\xE0\xB8\xA2");  // ฉัน|รัก|ภาษา|ไทย
    // the line breaker offers an opportunity between the words and none inside a word
    const std::string sentence = "\xE0\xB8\xAA\xE0\xB8\xA7\xE0\xB8\xB1\xE0\xB8\xAA\xE0\xB8\x94\xE0\xB8\xB5\xE0\xB8\x84\xE0\xB8\xA3\xE0\xB8\xB1\xE0\xB8\x9A";
    const std::vector<t::BreakKind> b = breaks_of(sentence);
    JAGE_CHECK(allowed_at(b, 6) && !allowed_at(b, 3) && !allowed_at(b, 8));
    t::LineBreakOptions no_words;
    no_words.words = false;
    JAGE_CHECK(!allowed_at(breaks_of(sentence, no_words), 6));
}

// Every line of NormalizationTest.txt of Unicode 17: c2 == NFC(c1, c2, c3), c4 == NFC(c4, c5), c3 == NFD(c1, c2, c3), c5 == NFD(c4, c5);
// a text that is not UTF-8 and an ASCII text come back unchanged.
JAGE_TEST(normalization, conformance_file_nfc_and_nfd) {
    std::string text;
    JAGE_CHECK(read_gzip(fixture("NormalizationTest-17.0.0.txt.gz"), text));
    JAGE_CHECK(jage::core::sha256(text).hex() == "5019ffd530751a741900c849c0e010332f142a3612234639bd200b82138a87db");  // the published file
    std::size_t lines = 0, failed = 0;
    for (std::string_view raw : split(text, '\n')) {
        const std::string_view line = trim(raw.substr(0, raw.find('#')));
        if (line.empty() || line.front() == '@') continue;
        const std::vector<std::string_view> fields = split(line, ';');
        if (fields.size() < 5) continue;
        std::string c[5];
        for (int i = 0; i < 5; ++i)
            for (std::string_view hex : split(trim(fields[static_cast<std::size_t>(i)]), ' '))
                if (!hex.empty()) t::utf8_append(c[i], static_cast<char32_t>(std::strtoul(std::string(hex).c_str(), nullptr, 16)));
        ++lines;
        const bool ok = t::nfc(c[0]) == c[1] && t::nfc(c[1]) == c[1] && t::nfc(c[2]) == c[1] && t::nfc(c[3]) == c[3] && t::nfc(c[4]) == c[3] &&
                        t::nfd(c[0]) == c[2] && t::nfd(c[1]) == c[2] && t::nfd(c[2]) == c[2] && t::nfd(c[3]) == c[4] && t::nfd(c[4]) == c[4];
        if (!ok && ++failed <= 5) std::printf("    %.*s\n", static_cast<int>(line.size()), line.data());
    }
    std::printf("    %zu lines, %zu failed\n", lines, failed);
    JAGE_CHECK(lines > 19000 && failed == 0);
    JAGE_CHECK(t::nfc("Spieler\xCC\x88") == "Spieler\xCC\x88" && t::nfc("a\xCC\x88.cs") == "\xC3\xA4.cs" && t::nfc("plain.cs") == "plain.cs");
    JAGE_CHECK(t::nfc("bad\xC3") == "bad\xC3" && t::nfc("\xED\xA0\x80") == "\xED\xA0\x80");
}
