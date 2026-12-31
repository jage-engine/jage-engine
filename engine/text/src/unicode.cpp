#include "jage/text/unicode.hpp"

#include <algorithm>
#include <memory>

#include "jage/text/unicode_data.hpp"

namespace jage::text {
namespace {

std::size_t range_index(const std::uint32_t* starts, std::size_t count, char32_t cp) noexcept {
    const std::uint32_t* it = std::upper_bound(starts, starts + count, static_cast<std::uint32_t>(cp));
    return static_cast<std::size_t>(it - starts) - 1;
}

const std::uint8_t* bmp_classes() {
    static const std::vector<std::uint8_t> table = [] {
        std::vector<std::uint8_t> t(0x10000, 0);
        for (std::size_t i = 0; i < data::kBidiRangeCount && data::kBidiRangeStarts[i] <= 0xFFFF; ++i) {
            const std::uint32_t end = i + 1 < data::kBidiRangeCount ? std::min<std::uint32_t>(data::kBidiRangeStarts[i + 1], 0x10000) : 0x10000;
            for (std::uint32_t cp = data::kBidiRangeStarts[i]; cp < end; ++cp) t[cp] = data::kBidiRangeClasses[i];
        }
        return t;
    }();
    return table.data();
}

constexpr char32_t kLam = 0x0644;

JoiningType effective_type(char32_t cp) noexcept {
    const JoiningType type = joining_type(cp);
    if ((type == JoiningType::DualJoining || type == JoiningType::RightJoining || type == JoiningType::LeftJoining)
        && !std::binary_search(data::kFormBases, data::kFormBases + data::kFormBaseCount, static_cast<std::uint32_t>(cp)))
        return JoiningType::NonJoining;
    return type;
}

int neighbour(std::span<const JoiningType> types, int index, int step) noexcept {
    for (int i = index + step; i >= 0 && i < static_cast<int>(types.size()); i += step)
        if (types[static_cast<std::size_t>(i)] != JoiningType::Transparent) return i;
    return -1;
}
bool joins_to_preceding(JoiningType t) noexcept { return t == JoiningType::DualJoining || t == JoiningType::RightJoining || t == JoiningType::JoinCausing; }
bool joins_to_following(JoiningType t) noexcept { return t == JoiningType::DualJoining || t == JoiningType::LeftJoining || t == JoiningType::JoinCausing; }

bool try_ligature(char32_t alef, bool final, char32_t& ligature) noexcept {
    for (std::size_t i = 0; i < data::kLigatureCount; ++i) {
        if (data::kLigatureAlefs[i] != alef) continue;
        ligature = final ? data::kLigatureFinal[i] : data::kLigatureIsolated[i];
        return true;
    }
    ligature = 0;
    return false;
}

}  // namespace

namespace {
// The code point at s[i] and its byte length; an invalid or cut sequence is U+FFFD of one byte.
char32_t decode_at(const unsigned char* s, std::size_t n, std::size_t i, std::size_t& length) noexcept {
    const unsigned char c = s[i];
    length = 1;
    if (c < 0x80) return c;
    std::size_t len = 0;
    char32_t cp = 0;
    if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
    else return 0xFFFD;
    if (i + len > n) return 0xFFFD;
    for (std::size_t k = 1; k < len; ++k) {
        if ((s[i + k] & 0xC0) != 0x80) return 0xFFFD;
        cp = (cp << 6) | (s[i + k] & 0x3F);
    }
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0xFFFD;
    length = len;
    return cp;
}
}  // namespace

void utf8_decode(std::string_view text, std::vector<char32_t>& out) {
    const auto* s = reinterpret_cast<const unsigned char*>(text.data());
    const std::size_t n = text.size();
    for (std::size_t i = 0, length = 0; i < n; i += length) out.push_back(decode_at(s, n, i, length));
}

char32_t utf8_first(std::string_view text) noexcept {
    std::size_t length = 0;
    return text.empty() ? char32_t{0xFFFD} : decode_at(reinterpret_cast<const unsigned char*>(text.data()), text.size(), 0, length);
}

void utf8_append(std::string& out, char32_t cp) {
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) { out.push_back(static_cast<char>(0xC0 | (cp >> 6))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else if (cp < 0x10000) { out.push_back(static_cast<char>(0xE0 | (cp >> 12))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else { out.push_back(static_cast<char>(0xF0 | (cp >> 18))); out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
}

std::string utf8_encode(std::span<const char32_t> code_points) {
    std::string s;
    s.reserve(code_points.size());
    for (const char32_t cp : code_points) utf8_append(s, cp);
    return s;
}

const char* unicode_version() noexcept { return data::kBidiUnicodeVersion; }

BidiClass bidi_class(char32_t cp) noexcept {
    if (cp <= 0xFFFF) return static_cast<BidiClass>(bmp_classes()[cp]);
    if (cp > 0x10FFFF) return BidiClass::L;
    return static_cast<BidiClass>(data::kBidiRangeClasses[range_index(data::kBidiRangeStarts, data::kBidiRangeCount, cp)]);
}

char32_t mirror(char32_t cp) noexcept {
    const std::uint32_t* it = std::lower_bound(data::kMirrorFrom, data::kMirrorFrom + data::kMirrorCount, static_cast<std::uint32_t>(cp));
    return it != data::kMirrorFrom + data::kMirrorCount && *it == cp ? data::kMirrorTo[it - data::kMirrorFrom] : cp;
}

int paired_bracket(char32_t cp, char32_t& pair) noexcept {
    const std::uint32_t* it = std::lower_bound(data::kBracketFrom, data::kBracketFrom + data::kBracketCount, static_cast<std::uint32_t>(cp));
    if (it == data::kBracketFrom + data::kBracketCount || *it != cp) { pair = cp; return 0; }
    const std::size_t i = static_cast<std::size_t>(it - data::kBracketFrom);
    pair = data::kBracketPair[i];
    return data::kBracketType[i];
}

bool is_directional_formatting(char32_t cp) noexcept {
    return cp == 0x200E || cp == 0x200F || cp == 0x061C || (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069);
}

JoiningType joining_type(char32_t cp) noexcept {
    if (cp > 0x10FFFF) return JoiningType::NonJoining;
    return static_cast<JoiningType>(data::kJoiningRangeTypes[range_index(data::kJoiningRangeStarts, data::kJoiningRangeCount, cp)]);
}

bool presentation_forms(char32_t cp, char32_t& isolated, char32_t& final, char32_t& initial, char32_t& medial) noexcept {
    const std::uint32_t* it = std::lower_bound(data::kFormBases, data::kFormBases + data::kFormBaseCount, static_cast<std::uint32_t>(cp));
    if (it == data::kFormBases + data::kFormBaseCount || *it != cp) { isolated = final = initial = medial = 0; return false; }
    const std::size_t i = static_cast<std::size_t>(it - data::kFormBases) * 4;
    isolated = data::kForms[i]; final = data::kForms[i + 1]; initial = data::kForms[i + 2]; medial = data::kForms[i + 3];
    return true;
}

bool is_arabic_diacritic(char32_t cp) noexcept {
    return (cp >= 0x064B && cp <= 0x065F) || cp == 0x0670 || (cp >= 0x06D6 && cp <= 0x06DC) || (cp >= 0x06DF && cp <= 0x06E4)
        || cp == 0x06E7 || cp == 0x06E8 || (cp >= 0x06EA && cp <= 0x06ED) || (cp >= 0x08D3 && cp <= 0x08FF && cp != 0x08E2);
}

bool contains_arabic(std::string_view text) {
    std::vector<char32_t> cps;
    utf8_decode(text, cps);
    for (const char32_t c : cps) if ((c >= 0x0600 && c <= 0x06FF) || (c >= 0x0750 && c <= 0x077F) || (c >= 0x08A0 && c <= 0x08FF)) return true;
    return false;
}

void shape_arabic(std::span<char32_t> code_points, std::span<bool> deleted, bool strip_diacritics) {
    std::vector<JoiningType> types;
    std::vector<char32_t> forms;
    shape_arabic(code_points, deleted, strip_diacritics, types, forms);
}

void shape_arabic(std::span<char32_t> code_points, std::span<bool> deleted, bool strip_diacritics, std::vector<JoiningType>& types, std::vector<char32_t>& forms,
                  std::vector<JoiningForm>* joining) {
    const int count = static_cast<int>(code_points.size());
    if (joining != nullptr) joining->assign(static_cast<std::size_t>(count), JoiningForm::None);
    if (strip_diacritics) for (int i = 0; i < count; ++i) if (is_arabic_diacritic(code_points[static_cast<std::size_t>(i)])) deleted[static_cast<std::size_t>(i)] = true;
    types.assign(static_cast<std::size_t>(count), JoiningType::NonJoining);
    // with `joining` a letter without presentation forms joins too: the font draws its form
    for (int i = 0; i < count; ++i) {
        const char32_t cp = code_points[static_cast<std::size_t>(i)];
        types[static_cast<std::size_t>(i)] = deleted[static_cast<std::size_t>(i)] ? JoiningType::Transparent : joining != nullptr ? joining_type(cp) : effective_type(cp);
    }
    forms.assign(static_cast<std::size_t>(count), 0);
    for (int i = 0; i < count; ++i) {
        const std::size_t ui = static_cast<std::size_t>(i);
        const JoiningType type = types[ui];
        if (deleted[ui] || type == JoiningType::Transparent || type == JoiningType::NonJoining || type == JoiningType::JoinCausing) continue;
        const int previous = neighbour(types, i, -1);
        const int next = neighbour(types, i, 1);
        const bool joins_previous = joins_to_preceding(type) && previous >= 0 && joins_to_following(types[static_cast<std::size_t>(previous)]);
        const bool joins_next = joins_to_following(type) && next >= 0 && joins_to_preceding(types[static_cast<std::size_t>(next)]);
        char32_t ligature = 0;
        if (code_points[ui] == kLam && next >= 0 && try_ligature(code_points[static_cast<std::size_t>(next)], joins_previous, ligature)) {
            forms[ui] = ligature;
            deleted[static_cast<std::size_t>(next)] = true;
            continue;
        }
        char32_t isolated = 0, final = 0, initial = 0, medial = 0;
        (void)presentation_forms(code_points[ui], isolated, final, initial, medial);
        char32_t form;
        JoiningForm kind;
        if (joins_previous && joins_next) { form = medial != 0 ? medial : final; kind = medial != 0 || final == 0 ? JoiningForm::Medial : JoiningForm::Final; }
        else if (joins_previous) { form = final; kind = JoiningForm::Final; }
        else if (joins_next) { form = initial; kind = JoiningForm::Initial; }
        else { form = isolated; kind = JoiningForm::Isolated; }
        forms[ui] = form;
        if (form == 0 && joining != nullptr) (*joining)[ui] = kind;
    }
    for (int i = 0; i < count; ++i) if (forms[static_cast<std::size_t>(i)] != 0) code_points[static_cast<std::size_t>(i)] = forms[static_cast<std::size_t>(i)];
}

std::string shape_arabic(std::string_view text, bool strip_diacritics) {
    if (!contains_arabic(text)) return std::string(text);
    std::vector<char32_t> cps;
    utf8_decode(text, cps);
    const std::size_t n = cps.size();
    std::unique_ptr<bool[]> deleted(new bool[n == 0 ? 1 : n]());
    shape_arabic(cps, std::span<bool>(deleted.get(), n), strip_diacritics);
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < n; ++i) if (!deleted[i]) utf8_append(out, cps[i]);
    return out;
}

}  // namespace jage::text
