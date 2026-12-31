#pragma once
#include <algorithm>
#include <array>
#include <string>
#include <string_view>

namespace jage::core {

// A SemVer 2.0.0 version without build metadata (manual 45, "Versions and ranges").
struct SemVer {
    std::array<int, 3> numbers{};
    std::string prerelease;
};

[[nodiscard]] inline bool semver_digits_only(std::string_view s) noexcept {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// `<major>.<minor>.<patch>[-<prerelease>]`, each number at most 99999, no leading zero in a numeric prerelease identifier.
[[nodiscard]] inline bool parse_semver(std::string_view s, SemVer& out) {
    std::size_t at = 0;
    for (int i = 0; i < 3; ++i) {
        if (at >= s.size() || s[at] < '0' || s[at] > '9') return false;
        int v = 0;
        while (at < s.size() && s[at] >= '0' && s[at] <= '9') { v = v * 10 + (s[at] - '0'); if (v > 99999) return false; ++at; }
        out.numbers[static_cast<std::size_t>(i)] = v;
        if (i < 2) { if (at >= s.size() || s[at] != '.') return false; ++at; }
    }
    out.prerelease.clear();
    if (at == s.size()) return true;
    if (s[at] != '-') return false;
    const std::string_view pre = s.substr(at + 1);
    std::size_t start = 0;
    while (start <= pre.size()) {
        const std::size_t end = std::min(pre.find('.', start), pre.size());
        const std::string_view id = pre.substr(start, end - start);
        if (id.empty() || (semver_digits_only(id) && id.size() > 1 && id[0] == '0')) return false;
        for (const char c : id)
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-')) return false;
        start = end + 1;
    }
    out.prerelease = std::string(pre);
    return true;
}

// SemVer precedence: the numbers, then a prerelease below none, then its identifiers left to right (numeric below alphanumeric)
[[nodiscard]] inline int compare_semver(const SemVer& a, const SemVer& b) noexcept {
    if (a.numbers != b.numbers) return a.numbers < b.numbers ? -1 : 1;
    if (a.prerelease.empty() || b.prerelease.empty()) return a.prerelease.empty() == b.prerelease.empty() ? 0 : (a.prerelease.empty() ? 1 : -1);
    const std::string_view pa = a.prerelease, pb = b.prerelease;
    std::size_t ia = 0, ib = 0;
    while (ia <= pa.size() && ib <= pb.size()) {
        const std::size_t ea = std::min(pa.find('.', ia), pa.size()), eb = std::min(pb.find('.', ib), pb.size());
        const std::string_view x = pa.substr(ia, ea - ia), y = pb.substr(ib, eb - ib);
        const bool nx = semver_digits_only(x), ny = semver_digits_only(y);
        if (nx != ny) return nx ? -1 : 1;
        if (nx && x.size() != y.size()) return x.size() < y.size() ? -1 : 1;
        if (x != y) return x < y ? -1 : 1;
        ia = ea + 1;
        ib = eb + 1;
    }
    if (ia > pa.size() && ib > pb.size()) return 0;
    return ia > pa.size() ? -1 : 1;
}

[[nodiscard]] inline bool semver_below(std::string_view a, std::string_view b) {
    SemVer x, y;
    return parse_semver(a, x) && parse_semver(b, y) && compare_semver(x, y) < 0;
}

}  // namespace jage::core
