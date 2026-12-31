// Sort keys of natural order and the search folding (manual 12, "Natural order").
#include "jage/text/natural.hpp"

#include <algorithm>
#include <vector>

#include "jage/text/unicode.hpp"

namespace jage::text {
namespace {

constexpr char ascii_lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
constexpr bool digit(char c) noexcept { return c >= '0' && c <= '9'; }

// letters that carry no canonical decomposition
std::string_view spelled(char32_t c) noexcept {
    switch (c) {
        case 0xDF: case 0x1E9E: return "ss";
        case 0xC6: case 0xE6: return "ae";
        case 0x152: case 0x153: return "oe";
        case 0xD8: case 0xF8: return "o";
        case 0xD0: case 0xF0: case 0x110: case 0x111: return "d";
        case 0xDE: case 0xFE: return "th";
        case 0x131: return "i";
        case 0x141: case 0x142: return "l";
        default: return {};
    }
}

char32_t lower(char32_t c) noexcept {
    if (c >= 0x391 && c <= 0x3A9) return c + 0x20;
    if (c == 0x3C2) return 0x3C3;
    if (c >= 0x410 && c <= 0x42F) return c + 0x20;
    if (c >= 0x400 && c <= 0x40F) return c + 0x50;
    if (c >= 0x531 && c <= 0x556) return c + 0x30;
    if ((c >= 0x460 && c <= 0x481) || (c >= 0x48A && c <= 0x4BF) || (c >= 0x4D0 && c <= 0x52F)) return c | 1;
    return c;
}

void fold_into(std::string& out, std::string_view utf8) {
    if (std::all_of(utf8.begin(), utf8.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; })) {
        for (const char c : utf8) out.push_back(ascii_lower(c));
        return;
    }
    std::vector<char32_t> code_points;
    utf8_decode(nfd(utf8), code_points);
    for (const char32_t c : code_points) {
        if (c >= 0x300 && c <= 0x36F) continue;
        if (c < 0x80) out.push_back(ascii_lower(static_cast<char>(c)));
        else if (const std::string_view s = spelled(c); !s.empty()) out += s;
        else utf8_append(out, lower(c));
    }
}

void key_into(std::string& out, std::string_view utf8) {
    std::string folded;
    fold_into(folded, utf8);
    for (std::size_t i = 0; i < folded.size();) {
        if (!digit(folded[i])) { out.push_back(folded[i++]); continue; }
        std::size_t end = i;
        while (end < folded.size() && digit(folded[end])) ++end;
        while (i + 1 < end && folded[i] == '0') ++i;
        // a longer number is the larger one: its length goes before its digits
        out.push_back('0');
        out.push_back(static_cast<char>(static_cast<unsigned char>(std::min<std::size_t>(end - i, 255))));
        out.append(folded, i, end - i);
        i = end;
    }
    out.push_back('\0');
    out += utf8;
}

}  // namespace

std::string fold_for_search(std::string_view utf8) {
    std::string out;
    out.reserve(utf8.size());
    fold_into(out, utf8);
    return out;
}

std::string natural_key(std::string_view utf8) {
    std::string out;
    out.reserve(utf8.size() * 2 + 4);
    key_into(out, utf8);
    return out;
}

std::string natural_path_key(std::string_view path) {
    std::string out;
    out.reserve(path.size() * 2 + 8);
    for (std::size_t start = 0;;) {
        const std::size_t slash = path.find('/', start);
        key_into(out, path.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start));
        if (slash == std::string_view::npos) return out;
        out.push_back('\x01');
        start = slash + 1;
    }
}

}  // namespace jage::text
