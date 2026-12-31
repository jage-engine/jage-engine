#include "jage/core/recent_lines.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <source_location>
#include <string>
#include <vector>

namespace jage::core {
namespace {

bool letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool digit(char c) { return c >= '0' && c <= '9'; }
bool hex(char c) { return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
bool plain(char c) { return letter(c) || digit(c); }
unsigned char byte_at(std::string_view s, std::size_t k) { return k < s.size() ? static_cast<unsigned char>(s[k]) : 0; }
// a letter or digit of any script at byte `k`; the quotes, dashes and blanks of U+00A0.., U+2000.. and U+3000.. are none
bool word_at(std::string_view s, std::size_t k) {
    if (k >= s.size()) return false;
    if (byte_at(s, k) < 0x80) return plain(s[k]);
    std::size_t first = k;
    while (first > 0 && k - first < 3 && (byte_at(s, first) & 0xC0) == 0x80) --first;
    const unsigned char lead = byte_at(s, first);
    return lead != 0xC2 && !((lead == 0xE2 || lead == 0xE3) && byte_at(s, first + 1) == 0x80);
}
bool blank(char c) { return static_cast<unsigned char>(c) <= 32 || c == 127; }
bool separator(char c) { return c == '/' || c == '\\'; }
bool quote(char c) { return c == '"' || c == '\'' || c == '`'; }
bool closes(char c) { return quote(c) || c == ',' || c == ';' || c == ')' || c == ']' || c == '>' || c == '\n' || c == '\r'; }
char fold(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }
// with the accented letters of U+00C0..U+00DE
char fold_at(std::string_view s, std::size_t k) {
    const unsigned char c = byte_at(s, k);
    return k > 0 && byte_at(s, k - 1) == 0xC3 && c >= 0x80 && c <= 0x9E && c != 0x97 ? static_cast<char>(c + 0x20) : fold(s[k]);
}
bool same(std::string_view a, std::string_view small) {
    return a.size() == small.size() && std::equal(a.begin(), a.end(), small.begin(), [](char x, char y) { return fold(x) == y; });
}
bool ends_like(std::string_view a, std::string_view small) { return a.size() >= small.size() && same(a.substr(a.size() - small.size()), small); }

struct Quote {
    char kind = 0;  // two of one kind belong together
    std::size_t size = 0;
};
Quote quote_at(std::string_view s, std::size_t k) {
    const unsigned char a = byte_at(s, k), b = byte_at(s, k + 1), c = byte_at(s, k + 2);
    if (quote(static_cast<char>(a))) return {static_cast<char>(a), 1};
    if (a == 0xC2 && (b == 0xAB || b == 0xBB)) return {'d', 2};
    if (a != 0xE2 || b != 0x80) return {};
    return c >= 0x9C && c <= 0x9F ? Quote{'d', 3} : (c >= 0x98 && c <= 0x9B) || c == 0xB9 || c == 0xBA ? Quote{'s', 3} : Quote{};
}
Quote quote_before(std::string_view s, std::size_t k) {
    for (const std::size_t size : {std::size_t{1}, std::size_t{2}, std::size_t{3}})
        if (k >= size) if (const Quote q = quote_at(s, k - size); q.size == size) return q;
    return {};
}

struct Out {
    std::span<char> data;
    std::size_t size = 0;
    bool full = false;
    void put(std::string_view s) {
        if (full) return;
        const std::size_t room = data.size() - size, n = utf8_prefix(s, room);
        if (n != 0) std::memcpy(data.data() + size, s.data(), n);
        size += n;
        full = n != s.size();
    }
    void put(char c) { put(std::string_view(&c, 1)); }
};

// `folder` at the start of `text`, either separator, ASCII case ignored; the bytes it covers, 0 when it is not there
std::size_t folder_at(std::string_view text, std::string_view folder) {
    while (!folder.empty() && separator(folder.back())) folder.remove_suffix(1);
    if (folder.size() < 2) return 0;
    const auto matches = [&](std::string_view t) {
        if (t.size() < folder.size()) return false;
        for (std::size_t i = 0; i < folder.size(); ++i)
            if (fold(t[i]) != fold(folder[i]) && !(separator(t[i]) && separator(folder[i]))) return false;
        return true;
    };
    // macOS names /var, /tmp and /etc below /private as well
    constexpr std::string_view real = "/private";
    std::size_t extra = 0;
    if (!matches(text)) {
        if (!text.starts_with(real) || !matches(text.substr(real.size()))) return 0;
        extra = real.size();
    }
    return extra + folder.size();
}

struct Accent {
    std::string_view joined, apart;
};
// the letters of U+00C0..U+017F as one code point, and as macOS writes them in file names
constexpr Accent kAccents[] = {
    {"\xC3\x80", "A" "\xCC\x80"}, {"\xC3\x81", "A" "\xCC\x81"}, {"\xC3\x82", "A" "\xCC\x82"}, {"\xC3\x83", "A" "\xCC\x83"}, {"\xC3\x84", "A" "\xCC\x88"},
    {"\xC3\x85", "A" "\xCC\x8A"}, {"\xC3\x87", "C" "\xCC\xA7"}, {"\xC3\x88", "E" "\xCC\x80"}, {"\xC3\x89", "E" "\xCC\x81"}, {"\xC3\x8A", "E" "\xCC\x82"},
    {"\xC3\x8B", "E" "\xCC\x88"}, {"\xC3\x8C", "I" "\xCC\x80"}, {"\xC3\x8D", "I" "\xCC\x81"}, {"\xC3\x8E", "I" "\xCC\x82"}, {"\xC3\x8F", "I" "\xCC\x88"},
    {"\xC3\x91", "N" "\xCC\x83"}, {"\xC3\x92", "O" "\xCC\x80"}, {"\xC3\x93", "O" "\xCC\x81"}, {"\xC3\x94", "O" "\xCC\x82"}, {"\xC3\x95", "O" "\xCC\x83"},
    {"\xC3\x96", "O" "\xCC\x88"}, {"\xC3\x99", "U" "\xCC\x80"}, {"\xC3\x9A", "U" "\xCC\x81"}, {"\xC3\x9B", "U" "\xCC\x82"}, {"\xC3\x9C", "U" "\xCC\x88"},
    {"\xC3\x9D", "Y" "\xCC\x81"}, {"\xC3\xA0", "a" "\xCC\x80"}, {"\xC3\xA1", "a" "\xCC\x81"}, {"\xC3\xA2", "a" "\xCC\x82"}, {"\xC3\xA3", "a" "\xCC\x83"},
    {"\xC3\xA4", "a" "\xCC\x88"}, {"\xC3\xA5", "a" "\xCC\x8A"}, {"\xC3\xA7", "c" "\xCC\xA7"}, {"\xC3\xA8", "e" "\xCC\x80"}, {"\xC3\xA9", "e" "\xCC\x81"},
    {"\xC3\xAA", "e" "\xCC\x82"}, {"\xC3\xAB", "e" "\xCC\x88"}, {"\xC3\xAC", "i" "\xCC\x80"}, {"\xC3\xAD", "i" "\xCC\x81"}, {"\xC3\xAE", "i" "\xCC\x82"},
    {"\xC3\xAF", "i" "\xCC\x88"}, {"\xC3\xB1", "n" "\xCC\x83"}, {"\xC3\xB2", "o" "\xCC\x80"}, {"\xC3\xB3", "o" "\xCC\x81"}, {"\xC3\xB4", "o" "\xCC\x82"},
    {"\xC3\xB5", "o" "\xCC\x83"}, {"\xC3\xB6", "o" "\xCC\x88"}, {"\xC3\xB9", "u" "\xCC\x80"}, {"\xC3\xBA", "u" "\xCC\x81"}, {"\xC3\xBB", "u" "\xCC\x82"},
    {"\xC3\xBC", "u" "\xCC\x88"}, {"\xC3\xBD", "y" "\xCC\x81"}, {"\xC3\xBF", "y" "\xCC\x88"}, {"\xC4\x80", "A" "\xCC\x84"}, {"\xC4\x81", "a" "\xCC\x84"},
    {"\xC4\x82", "A" "\xCC\x86"}, {"\xC4\x83", "a" "\xCC\x86"}, {"\xC4\x84", "A" "\xCC\xA8"}, {"\xC4\x85", "a" "\xCC\xA8"}, {"\xC4\x86", "C" "\xCC\x81"},
    {"\xC4\x87", "c" "\xCC\x81"}, {"\xC4\x88", "C" "\xCC\x82"}, {"\xC4\x89", "c" "\xCC\x82"}, {"\xC4\x8A", "C" "\xCC\x87"}, {"\xC4\x8B", "c" "\xCC\x87"},
    {"\xC4\x8C", "C" "\xCC\x8C"}, {"\xC4\x8D", "c" "\xCC\x8C"}, {"\xC4\x8E", "D" "\xCC\x8C"}, {"\xC4\x8F", "d" "\xCC\x8C"}, {"\xC4\x92", "E" "\xCC\x84"},
    {"\xC4\x93", "e" "\xCC\x84"}, {"\xC4\x94", "E" "\xCC\x86"}, {"\xC4\x95", "e" "\xCC\x86"}, {"\xC4\x96", "E" "\xCC\x87"}, {"\xC4\x97", "e" "\xCC\x87"},
    {"\xC4\x98", "E" "\xCC\xA8"}, {"\xC4\x99", "e" "\xCC\xA8"}, {"\xC4\x9A", "E" "\xCC\x8C"}, {"\xC4\x9B", "e" "\xCC\x8C"}, {"\xC4\x9C", "G" "\xCC\x82"},
    {"\xC4\x9D", "g" "\xCC\x82"}, {"\xC4\x9E", "G" "\xCC\x86"}, {"\xC4\x9F", "g" "\xCC\x86"}, {"\xC4\xA0", "G" "\xCC\x87"}, {"\xC4\xA1", "g" "\xCC\x87"},
    {"\xC4\xA2", "G" "\xCC\xA7"}, {"\xC4\xA3", "g" "\xCC\xA7"}, {"\xC4\xA4", "H" "\xCC\x82"}, {"\xC4\xA5", "h" "\xCC\x82"}, {"\xC4\xA8", "I" "\xCC\x83"},
    {"\xC4\xA9", "i" "\xCC\x83"}, {"\xC4\xAA", "I" "\xCC\x84"}, {"\xC4\xAB", "i" "\xCC\x84"}, {"\xC4\xAC", "I" "\xCC\x86"}, {"\xC4\xAD", "i" "\xCC\x86"},
    {"\xC4\xAE", "I" "\xCC\xA8"}, {"\xC4\xAF", "i" "\xCC\xA8"}, {"\xC4\xB0", "I" "\xCC\x87"}, {"\xC4\xB4", "J" "\xCC\x82"}, {"\xC4\xB5", "j" "\xCC\x82"},
    {"\xC4\xB6", "K" "\xCC\xA7"}, {"\xC4\xB7", "k" "\xCC\xA7"}, {"\xC4\xB9", "L" "\xCC\x81"}, {"\xC4\xBA", "l" "\xCC\x81"}, {"\xC4\xBB", "L" "\xCC\xA7"},
    {"\xC4\xBC", "l" "\xCC\xA7"}, {"\xC4\xBD", "L" "\xCC\x8C"}, {"\xC4\xBE", "l" "\xCC\x8C"}, {"\xC5\x83", "N" "\xCC\x81"}, {"\xC5\x84", "n" "\xCC\x81"},
    {"\xC5\x85", "N" "\xCC\xA7"}, {"\xC5\x86", "n" "\xCC\xA7"}, {"\xC5\x87", "N" "\xCC\x8C"}, {"\xC5\x88", "n" "\xCC\x8C"}, {"\xC5\x8C", "O" "\xCC\x84"},
    {"\xC5\x8D", "o" "\xCC\x84"}, {"\xC5\x8E", "O" "\xCC\x86"}, {"\xC5\x8F", "o" "\xCC\x86"}, {"\xC5\x90", "O" "\xCC\x8B"}, {"\xC5\x91", "o" "\xCC\x8B"},
    {"\xC5\x94", "R" "\xCC\x81"}, {"\xC5\x95", "r" "\xCC\x81"}, {"\xC5\x96", "R" "\xCC\xA7"}, {"\xC5\x97", "r" "\xCC\xA7"}, {"\xC5\x98", "R" "\xCC\x8C"},
    {"\xC5\x99", "r" "\xCC\x8C"}, {"\xC5\x9A", "S" "\xCC\x81"}, {"\xC5\x9B", "s" "\xCC\x81"}, {"\xC5\x9C", "S" "\xCC\x82"}, {"\xC5\x9D", "s" "\xCC\x82"},
    {"\xC5\x9E", "S" "\xCC\xA7"}, {"\xC5\x9F", "s" "\xCC\xA7"}, {"\xC5\xA0", "S" "\xCC\x8C"}, {"\xC5\xA1", "s" "\xCC\x8C"}, {"\xC5\xA2", "T" "\xCC\xA7"},
    {"\xC5\xA3", "t" "\xCC\xA7"}, {"\xC5\xA4", "T" "\xCC\x8C"}, {"\xC5\xA5", "t" "\xCC\x8C"}, {"\xC5\xA8", "U" "\xCC\x83"}, {"\xC5\xA9", "u" "\xCC\x83"},
    {"\xC5\xAA", "U" "\xCC\x84"}, {"\xC5\xAB", "u" "\xCC\x84"}, {"\xC5\xAC", "U" "\xCC\x86"}, {"\xC5\xAD", "u" "\xCC\x86"}, {"\xC5\xAE", "U" "\xCC\x8A"},
    {"\xC5\xAF", "u" "\xCC\x8A"}, {"\xC5\xB0", "U" "\xCC\x8B"}, {"\xC5\xB1", "u" "\xCC\x8B"}, {"\xC5\xB2", "U" "\xCC\xA8"}, {"\xC5\xB3", "u" "\xCC\xA8"},
    {"\xC5\xB4", "W" "\xCC\x82"}, {"\xC5\xB5", "w" "\xCC\x82"}, {"\xC5\xB6", "Y" "\xCC\x82"}, {"\xC5\xB7", "y" "\xCC\x82"}, {"\xC5\xB8", "Y" "\xCC\x88"},
    {"\xC5\xB9", "Z" "\xCC\x81"}, {"\xC5\xBA", "z" "\xCC\x81"}, {"\xC5\xBB", "Z" "\xCC\x87"}, {"\xC5\xBC", "z" "\xCC\x87"}, {"\xC5\xBD", "Z" "\xCC\x8C"},
    {"\xC5\xBE", "z" "\xCC\x8C"},
};

struct Cleaner {
    std::string_view in;
    const LineRules& rules;
    const RecentLineName* also;
    Out out;
    std::size_t i = 0;

    [[nodiscard]] bool letters(std::size_t k) const { return word_at(in, k); }
    [[nodiscard]] bool boundary(std::size_t k) const { return k == 0 || !letters(k - 1); }
    [[nodiscard]] bool closes_at(std::size_t k) const { return closes(in[k]) || quote_at(in, k).size != 0; }
    [[nodiscard]] char at(std::size_t k) const { return k < in.size() ? in[k] : '\0'; }

    // `name` as a whole word, a genitive's s behind it allowed
    [[nodiscard]] std::size_t name_at(std::string_view name) const {
        if (name.empty() || fold(in[i]) != fold(name[0])) return 0;
        std::size_t size = 0;
        for (std::size_t k = 0; k < name.size(); ++k) size += word_at(name, k) ? 1 : 0;
        if (size < 3 || in.size() - i < name.size()) return 0;
        for (std::size_t k = 0; k < name.size(); ++k)
            if (fold_at(in, i + k) != fold_at(name, k)) return 0;
        const std::size_t end = i + name.size();
        return !letters(end) || (fold(in[end]) == 's' && !letters(end + 1)) ? name.size() : 0;
    }
    // the longest name that starts here
    [[nodiscard]] std::size_t longest_name(std::string_view& shown) const {
        std::size_t n = 0;
        for (const LineName& w : rules.words)
            if (const std::size_t size = name_at(w.text); size > n) { n = size; shown = w.shown; }
        for (const RecentLineName* w = also; w != nullptr; w = w->before)
            if (const std::size_t size = name_at(w->name.text); size > n) { n = size; shown = w->name.shown; }
        return n;
    }

    // copies up to `end` with the names cut out
    void words(std::size_t end) {
        while (i < end && !out.full) {
            std::string_view shown;
            if (const std::size_t n = boundary(i) ? longest_name(shown) : 0; n != 0) { out.put(shown); i += n; continue; }
            if (blank(in[i])) { out.put(' '); ++i; continue; }
            const std::size_t start = i++;
            while (i < end && letters(start) == letters(i) && (letters(i) || (byte_at(in, i) & 0xC0) == 0x80)) ++i;
            out.put(in.substr(start, i - start));
        }
    }

    [[nodiscard]] std::size_t skip_blanks(std::size_t k) const {
        while (k < in.size() && blank(in[k])) ++k;
        return k;
    }
    // where the secret after "Bearer", "token=", "password:" and the like starts; 0 when none starts here
    [[nodiscard]] std::size_t secret() const {
        std::size_t e = i;
        while (e < in.size() && plain(in[e])) ++e;
        const std::string_view key = in.substr(i, e - i);
        if (same(key, "bearer") && blank(at(e))) return skip_blanks(e);
        if (same(key, "api") && (at(e) == '_' || at(e) == '-') && same(in.substr(e + 1, 3), "key") && !letters(e + 4)) e += 4;
        else if (!ends_like(key, "token") && !ends_like(key, "password") && !ends_like(key, "passwd") && !ends_like(key, "secret") && !ends_like(key, "apikey") && !same(key, "authorization")) return 0;
        const bool quoted = quote(at(e));
        std::size_t k = skip_blanks(quoted ? e + 1 : e);
        // "unexpected token: name" is a parser's word, not a key
        if (at(k) != '=' && (at(k) != ':' || (ends_like(key, "token") && !quoted))) return 0;
        k = skip_blanks(k + 1);
        return quote(at(k)) ? k + 1 : k;
    }
    void cut_secret(std::size_t from) {
        const char before = in[from - 1];
        const bool rest = same(in.substr(i, 13), "authorization");
        words(from);
        i = from = std::max(i, from);
        while (i < in.size() && in[i] != '\n' && (quote(before) ? in[i] != before : rest || (!blank(in[i]) && !closes_at(i) && in[i] != '&'))) ++i;
        if (i != from) out.put("<secret>");
    }

    [[nodiscard]] std::size_t scheme() const {
        std::size_t k = i;
        while (k < in.size() && (letter(in[k]) || (k > i && (digit(in[k]) || in[k] == '+' || in[k] == '.' || in[k] == '-')))) ++k;
        return k - i >= 2 && in.substr(k).starts_with("://") ? k - i : 0;
    }

    void url(std::size_t scheme_size) {
        out.put(in.substr(i, scheme_size + 3));
        out.put("<host>");
        i += scheme_size + 3;
        const auto ends = [&](std::size_t k) { return k >= in.size() || blank(in[k]) || closes_at(k); };
        const std::size_t bracket = at(i) == '[' ? in.find(']', i) : std::string_view::npos;
        if (bracket != std::string_view::npos) i = bracket + 1;
        while (!ends(i) && in[i] != '/' && in[i] != '?' && in[i] != '#') ++i;
        std::size_t end = i;
        while (!ends(end) && in[end] != '?' && in[end] != '#') ++end;
        // folders of an address name customers and accounts as those of a disk do: the last part stays
        const std::size_t last = in.substr(0, end).rfind('/');
        if (i < end && last != std::string_view::npos && last > i) { out.put("/<path>"); i = last; }
        words(end);
        if (!ends(i)) out.put(in[i]);
        while (!ends(i)) ++i;
    }

    // "-I/home/x" and "-I../x": the letters of an option directly before a folder
    [[nodiscard]] bool after_option() const {
        if (!(in[i] == '/' && letters(i + 1)) && !(in[i] == '.' && at(i + 1) == '.' && separator(at(i + 2)))) return false;
        std::size_t k = i;
        while (k > 0 && (plain(in[k - 1]) || in[k - 1] == '-' || in[k - 1] == '_')) --k;
        if (k == i || in[k] != '-' || !(k == 0 || blank(in[k - 1]) || quote_before(in, k).size != 0)) return false;
        while (in[k] == '-') ++k;
        return k < i && letter(in[k]);
    }

    [[nodiscard]] bool path_starts() const {
        const char c = in[i], next = at(i + 1), before = i == 0 ? ' ' : in[i - 1];
        if (letter(c) && next == ':' && separator(at(i + 2)) && at(i + 3) != '\0' && !blank(at(i + 3))) return boundary(i);
        if (c == '~') return separator(next) || letters(i + 1);
        if (c == '.' && next == '.' && separator(at(i + 2))) return before != '.' && before != '/' && boundary(i);
        if (!separator(c) || next == '\0' || blank(next)) return false;
        return after_option() || (boundary(i) && before != '.' && before != '_' && before != '-' && before != '*' && before != '%');
    }

    // the project's and the engine's folders; what follows them stays, since it is below them
    [[nodiscard]] bool known_folder() {
        for (const LineName& f : rules.folders) {
            const std::size_t n = folder_at(in.substr(i), f.text);
            if (n == 0) continue;
            const char next = at(i + n);
            const bool quoted = quote_before(in, i).size != 0;
            if (next != '\0' && !separator(next) && !closes_at(i + n) && next != ':' && (!blank(next) || quoted)) continue;
            // a blank may go on with the name of another folder
            if (blank(next) && in.find_first_of("/\\", i + n) != std::string_view::npos) continue;
            const std::string_view rest = in.substr(i + n);
            if (separator(next) && (rest.substr(1).starts_with("..") || rest.find("/../") != rest.npos || rest.find("\\..\\") != rest.npos)) continue;
            out.put(f.shown);
            i += n;
            if (separator(next)) { out.put('/'); ++i; }
            return true;
        }
        return false;
    }

    // with an ending such as .png
    [[nodiscard]] static bool file_name(std::string_view word) {
        const std::size_t dot = word.rfind('.');
        if (dot == std::string_view::npos || dot == 0 || word.size() - dot < 2 || word.size() - dot > 11 || !letter(word[dot + 1])) return false;
        return std::all_of(word.begin() + static_cast<std::ptrdiff_t>(dot) + 1, word.end(), [](char c) { return letter(c) || digit(c); });
    }

    void foreign_path() {
        const Quote before = quote_before(in, i);
        std::size_t end = in.size();
        for (std::size_t k = i; before.size != 0 && k < in.size(); ++k)
            if (const Quote q = quote_at(in, k); q.kind == before.kind && !letters(k + q.size)) { end = k; break; }
        const bool closed = end != in.size();
        if (!closed) end = std::min(in.find('\n', i), in.size());
        // where a path with blanks ends nobody can tell: it goes up to the line's last separator
        std::size_t last = end;
        while (last > i && !separator(in[last - 1])) --last;
        std::size_t stop = last;
        while (stop < end && (closed || (!closes_at(stop) && !(in[stop] == ':' && (stop + 1 == end || blank(in[stop + 1])))))) ++stop;
        std::size_t word = closed ? stop : last;
        while (word < stop && !blank(in[word])) ++word;
        std::size_t name = word;
        while (name > last && (in[name - 1] == '.' || in[name - 1] == ':')) --name;
        if (const std::size_t colon = in.substr(last, name - last).find(':'); colon != std::string_view::npos) name = last + colon;
        out.put("<path>");
        if (file_name(in.substr(last, name - last))) {
            out.put('/');
            i = last;
            words(name);
        } else {
            i = stop;
        }
    }

    [[nodiscard]] std::size_t ipv4() const {
        std::size_t k = i;
        for (int group = 0; group < 4; ++group) {
            if (group != 0 && at(k++) != '.') return 0;
            unsigned value = 0, digits = 0;
            for (; digit(at(k)) && digits < 4; ++k, ++digits) value = value * 10 + static_cast<unsigned>(at(k) - '0');
            if (digits == 0 || digits > 3 || value > 255) return 0;
        }
        return letters(k) || (at(k) == '.' && digit(at(k + 1))) ? 0 : k - i;
    }

    // an IPv6 or a hardware address: hex groups with "::" in them or at least five colons
    [[nodiscard]] std::size_t colon_address() const {
        std::size_t k = i, colons = 0, digits = 0;
        bool twice = false;
        for (; hex(at(k)) || at(k) == ':' || (at(k) == '.' && digits != 0 && digit(at(k + 1))); ++k) {
            if (at(k) == ':') { ++colons; twice = twice || at(k + 1) == ':'; }
            else ++digits;
        }
        if (digits == 0 || (!twice && colons < 5)) return 0;
        if (at(k) == '%') for (++k; letters(k); ++k) {}
        return letters(k) ? 0 : k - i;
    }

    // a mail address or a host name with an ending of the network
    [[nodiscard]] std::size_t network_name(bool& person) const {
        std::size_t k = i, dot = 0, sign = 0;
        for (; letters(k) || at(k) == '.' || at(k) == '-' || at(k) == '_' || at(k) == '+' || at(k) == '@'; ++k) {
            if (at(k) == '.') dot = k;
            if (at(k) == '@') sign = k;
        }
        if (dot + 1 == k && dot > i) { --k; dot = in.substr(0, k).rfind('.'); if (dot == std::string_view::npos || dot < i) dot = 0; }
        // "person@machine" too; "1920x1080@60" and "icon@2x.png" are none
        person = sign > i && sign + 1 < k && (dot > sign || !digit(at(sign + 1))) && !(digit(at(sign + 1)) && fold(at(sign + 2)) == 'x' && !letters(sign + 3));
        if (person) return k - i;
        if (dot <= i) return 0;
        const std::string_view ending = in.substr(dot + 1, k - dot - 1);
        // small letters only: System.Net is no host
        for (const std::string_view known : {"com", "net", "org", "io", "de", "eu", "ch", "uk", "fr", "nl", "dev", "gg", "local", "lan", "box", "internal"})
            if (ending == known) return k - i;
        // name:port from 1000 on, unless it is a source file with its line
        for (const std::string_view source : {"cpp", "hpp", "cs", "mm", "slang", "py", "json", "uss", "uxml"})
            if (ending == source) return 0;
        std::size_t port = k;
        if (at(port) == ':') for (++port; digit(at(port)); ++port) {}
        return port - k >= 5 && !letters(port) ? k - i : 0;
    }

    std::size_t run() {
        while (i < in.size() && !out.full) {
            if (boundary(i)) {
                if (const std::size_t n = scheme(); n != 0) {
                    const std::string_view name = in.substr(i, n);
                    if (n == 4 && fold(name[0]) == 'f' && fold(name[1]) == 'i' && fold(name[2]) == 'l' && fold(name[3]) == 'e') foreign_path();
                    else url(n);
                    continue;
                }
                if (path_starts()) {
                    if (!known_folder()) foreign_path();
                    continue;
                }
                std::size_t n = digit(in[i]) ? ipv4() : 0;
                if (n == 0 && (hex(in[i]) || in[i] == ':')) n = colon_address();
                if (n != 0) { out.put("<host>"); i += n; continue; }
                if (letters(i)) {
                    if (n = secret(); n != 0) { cut_secret(n); continue; }
                    bool person = false;
                    std::string_view shown;
                    if (n = network_name(person); n != 0 && longest_name(shown) <= n) { out.put(person ? "<address>" : "<host>"); i += n; continue; }
                }
            } else if (after_option()) {
                if (!known_folder()) foreign_path();
                continue;
            }
            std::size_t end = i + 1;
            while (end < in.size() && letters(i) == letters(end) && (letters(end) || (byte_at(in, end) & 0xC0) == 0x80)) ++end;
            words(end);
        }
        return out.size;
    }
};

constexpr std::size_t kSubsystemWords = kRecentSubsystemBytes / 8, kTextWords = kRecentLineBytes / 8;

// even: a whole line, odd: being written, 0: none yet; the words are atomics, so a reader races nothing
struct Slot {
    std::atomic<std::uint64_t> sequence{0}, time{0}, head{0};
    std::atomic<std::uint64_t> subsystem[kSubsystemWords] = {}, text[kTextWords] = {};
};
constinit Slot g_slots[kRecentLines];
constinit std::atomic<std::uint64_t> g_next{0}, g_left_out{0};
constinit thread_local bool t_game = false;
constinit thread_local const RecentLineName* t_name = nullptr;

struct Rules {
    std::deque<std::string> texts;
    std::vector<LineName> folders, words;
    LineRules view;
    Rules* before = nullptr;  // never freed: a thread may still clean a line with them
};
constinit std::atomic<const Rules*> g_rules{nullptr};
Rules* g_all_rules = nullptr;
std::mutex g_rules_gate;

void publish(std::span<const LineName> folders, std::span<const LineName> words) {
    auto* made = new Rules;
    const auto keep = [&](std::string_view text, std::string_view shown, std::vector<LineName>& to) {
        const std::string_view kept = made->texts.emplace_back(text);
        to.push_back({kept, made->texts.emplace_back(shown)});
    };
    for (const LineName& f : folders) keep(f.text, f.shown, made->folders);
    for (const LineName& w : words)
        for (const std::string& form : name_forms(w.text)) keep(form, w.shown, made->words);
    // the deepest folder first, so a project inside the engine's folder is the project
    std::stable_sort(made->folders.begin(), made->folders.end(), [](const LineName& a, const LineName& b) { return a.text.size() > b.text.size(); });
    made->view = {made->folders, made->words};
    const std::lock_guard lock(g_rules_gate);
    made->before = g_all_rules;
    g_all_rules = made;
    g_rules.store(made, std::memory_order_release);
}

bool under(std::string_view file, std::string_view folder) {
    return file.size() > folder.size() && std::equal(folder.begin(), folder.end(), file.begin(), [](char a, char b) { return a == b || (separator(a) && separator(b)); });
}
// the engine's own files as the compiler names them; those of a game's module lie elsewhere
bool engine_source(std::string_view file) {
    constexpr std::string_view here = std::source_location::current().file_name(), tail = "engine/core/src/recent_lines.cpp";
    constexpr std::string_view root = here.size() < tail.size() ? std::string_view() : here.substr(0, here.size() - tail.size());
    if (!under(file, root)) return false;
    file.remove_prefix(root.size());
    return under(file, "engine/") || under(file, "cli/");
}

void store(std::atomic<std::uint64_t>* words, std::string_view text) noexcept {
    for (std::size_t at = 0; at < text.size(); at += 8) {
        std::uint64_t word = 0;
        std::memcpy(&word, text.data() + at, std::min<std::size_t>(8, text.size() - at));
        words[at / 8].store(word, std::memory_order_relaxed);
    }
}

// a byte that is no text would make the whole record unreadable
void keep_text(char* text, std::size_t size) noexcept {
    if (valid_utf8(std::string_view(text, size))) return;
    for (std::size_t k = 0; k < size; ++k)
        if (static_cast<unsigned char>(text[k]) >= 0x80) text[k] = '?';
}

void load(const std::atomic<std::uint64_t>* words, char* text, std::size_t size) noexcept {
    for (std::size_t at = 0; at < size; at += 8) {
        const std::uint64_t word = words[at / 8].load(std::memory_order_relaxed);
        std::memcpy(text + at, &word, std::min<std::size_t>(8, size - at));
    }
}

}  // namespace

GameLineScope::GameLineScope() noexcept : before_(t_game) { t_game = true; }
GameLineScope::~GameLineScope() { t_game = before_; }
bool in_game_line() noexcept { return t_game; }
RecentLineName::RecentLineName(std::string_view text, std::string_view shown) noexcept : name{text, shown}, before(t_name) { t_name = this; }
RecentLineName::~RecentLineName() { t_name = before; }

std::int64_t recent_lines_clock_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::size_t clean_line(std::string_view line, const LineRules& rules, std::span<char> out) noexcept {
    return Cleaner{line, rules, t_name, Out{out}}.run();
}

std::vector<std::string> name_forms(std::string_view name) {
    std::string joined, apart;
    for (std::size_t k = 0; k < name.size();) {
        const Accent* found = nullptr;
        const auto starts = [&](std::string_view t) { return name.substr(k).starts_with(t); };
        for (const Accent& a : kAccents)
            if (starts(a.joined) || (name[k] == a.apart[0] && starts(a.apart))) { found = &a; break; }
        joined += found != nullptr ? found->joined : name.substr(k, 1);
        apart += found != nullptr ? found->apart : name.substr(k, 1);
        k += found == nullptr ? 1 : starts(found->joined) ? found->joined.size() : found->apart.size();
    }
    std::vector<std::string> forms;
    const auto add = [&](std::string form) { if (std::find(forms.begin(), forms.end(), form) == forms.end()) forms.push_back(std::move(form)); };
    for (const std::string_view form : {name, std::string_view(joined), std::string_view(apart)}) {
        add(std::string(form));
        std::string encoded;
        for (const char c : form) {
            const auto byte = static_cast<unsigned char>(c);
            if (plain(c) || c == '-' || c == '.' || c == '_' || c == '~') encoded += c;
            else for (const char h : {'%', "0123456789ABCDEF"[byte >> 4], "0123456789ABCDEF"[byte & 15]}) encoded += h;
        }
        add(std::move(encoded));
    }
    return forms;
}

void keep_recent_lines(const LineRules& rules) { publish(rules.folders, rules.words); }

void stop_recent_lines() noexcept { g_rules.store(nullptr, std::memory_order_release); }

std::uint64_t game_lines_left_out() noexcept { return g_left_out.load(std::memory_order_relaxed); }

void detail::keep_line(Severity severity, std::string_view subsystem, std::string_view message, const char* file) noexcept {
    const Rules* rules = g_rules.load(std::memory_order_acquire);
    if (rules == nullptr || severity < Severity::Info) return;
    if (t_game || (file != nullptr && !engine_source(file))) {
        g_left_out.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    char text[kRecentLineBytes], from[kRecentSubsystemBytes];
    const std::size_t size = clean_line(message, rules->view, text), named = clean_line(subsystem, rules->view, from);
    keep_text(text, size);
    keep_text(from, named);
    const std::uint64_t ticket = g_next.fetch_add(1, std::memory_order_acq_rel), whole = (ticket + 1) * 2;
    Slot& s = g_slots[ticket % kRecentLines];
    std::uint64_t now = s.sequence.load(std::memory_order_relaxed);
    // another thread still writes here, or a newer line came in: this one is dropped, nobody waits
    if ((now & 1) != 0 || now > whole || !s.sequence.compare_exchange_strong(now, whole - 1, std::memory_order_acq_rel)) return;
    std::atomic_thread_fence(std::memory_order_release);
    s.time.store(static_cast<std::uint64_t>(recent_lines_clock_ns()), std::memory_order_relaxed);
    s.head.store(static_cast<std::uint64_t>(severity) | (static_cast<std::uint64_t>(named) << 8) | (static_cast<std::uint64_t>(size) << 16), std::memory_order_relaxed);
    store(s.subsystem, std::string_view(from, named));
    store(s.text, std::string_view(text, size));
    s.sequence.store(whole, std::memory_order_release);
}

std::uint64_t recent_line_count() noexcept { return g_next.load(std::memory_order_acquire); }

bool recent_line(std::uint64_t number, RecentLine& out) noexcept {
    const std::uint64_t whole = (number + 1) * 2;
    const Slot& s = g_slots[number % kRecentLines];
    if (s.sequence.load(std::memory_order_acquire) != whole) return false;
    const std::uint64_t head = s.head.load(std::memory_order_relaxed);
    out.time_ns = static_cast<std::int64_t>(s.time.load(std::memory_order_relaxed));
    out.severity = static_cast<Severity>(head & 0xff);
    out.subsystem_size = std::min<std::size_t>((head >> 8) & 0xff, kRecentSubsystemBytes);
    out.text_size = static_cast<std::size_t>(std::min<std::uint64_t>(head >> 16, kRecentLineBytes));
    load(s.subsystem, out.subsystem, out.subsystem_size);
    load(s.text, out.text, out.text_size);
    std::atomic_thread_fence(std::memory_order_acquire);
    return s.sequence.load(std::memory_order_relaxed) == whole;
}

}  // namespace jage::core
