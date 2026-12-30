#include "jage/ui/choices.hpp"

#include <algorithm>

namespace jage::ui {
namespace {
bool escape_at(std::string_view s, std::size_t i) { return s[i] == '\\' && i + 1 < s.size() && (s[i + 1] == ',' || s[i + 1] == '\\'); }
}  // namespace

bool next_choice(std::string_view& rest, std::string_view& text, std::string& scratch) {
    while (!rest.empty()) {
        std::size_t end = 0;
        bool escaped = false;
        while (end < rest.size() && rest[end] != ',') {
            const bool pair = escape_at(rest, end);
            escaped = escaped || pair;
            end += pair ? 2 : 1;
        }
        const std::string_view raw = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        if (raw.empty()) continue;
        text = raw;
        if (!escaped) return true;
        scratch.clear();
        for (std::size_t i = 0; i < raw.size(); ++i) scratch += raw[escape_at(raw, i) ? ++i : i];
        text = scratch;
        return true;
    }
    return false;
}

std::size_t choice_count(std::string_view choices) {
    std::size_t count = 0;
    std::string scratch;
    for (std::string_view text; next_choice(choices, text, scratch);) ++count;
    return count;
}

void append_choice(std::string& choices, std::string_view text) {
    if (text.empty()) return;
    if (!choices.empty()) choices += ',';
    for (const char c : text) {
        if (c == ',' || c == '\\') choices += '\\';
        choices += c;
    }
}

int name_rank(std::string_view name, std::string_view typed) noexcept {
    constexpr int kEnd = -1;
    const auto letter = [](std::string_view s, std::size_t& at) -> int {
        while (at < s.size() && s[at] == ' ') ++at;
        if (at == s.size()) return kEnd;
        const int c = static_cast<unsigned char>(s[at++]);
        return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
    };
    const auto rank = [&](std::string_view of) {
        std::size_t in_name = 0, in_typed = 0;
        int want = letter(typed, in_typed);
        if (want == kEnd) return 0;
        for (; want != kEnd; want = letter(typed, in_typed)) if (letter(of, in_name) != want) return 0;
        return letter(of, in_name) == kEnd ? 2 : 1;
    };
    const std::size_t slash = name.rfind('/');
    return slash == std::string_view::npos ? rank(name) : std::max(rank(name), rank(name.substr(slash + 1)));
}

}  // namespace jage::ui
