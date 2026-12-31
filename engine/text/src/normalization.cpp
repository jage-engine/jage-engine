// Canonical normalisation of UAX #15 over the generated tables (manual 12, "Normalisation").
#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/text/unicode.hpp"
#include "jage/text/unicode_data.hpp"

namespace jage::text {
namespace {

constexpr char32_t kSBase = 0xAC00, kLBase = 0x1100, kVBase = 0x1161, kTBase = 0x11A7;
constexpr char32_t kLCount = 19, kVCount = 21, kTCount = 28, kNCount = kVCount * kTCount, kSCount = kLCount * kNCount;

// strict UTF-8 (no overlong forms, no surrogates, at most U+10FFFF); false for anything else
bool decode_strict(std::string_view text, std::vector<char32_t>& out) {
    for (std::size_t i = 0; i < text.size();) {
        const auto b0 = static_cast<std::uint8_t>(text[i]);
        if (b0 < 0x80) { out.push_back(b0); ++i; continue; }
        const int n = b0 >= 0xF0 ? 3 : b0 >= 0xE0 ? 2 : b0 >= 0xC2 ? 1 : 0;
        if (n == 0 || b0 > 0xF4 || i + static_cast<std::size_t>(n) >= text.size()) return false;
        char32_t cp = b0 & (0x3F >> n);
        for (int k = 1; k <= n; ++k) {
            const auto b = static_cast<std::uint8_t>(text[i + static_cast<std::size_t>(k)]);
            if ((b & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (b & 0x3F);
        }
        if ((n == 2 && cp < 0x800) || (n == 3 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        out.push_back(cp);
        i += static_cast<std::size_t>(n) + 1;
    }
    return true;
}

void decompose(char32_t cp, std::vector<char32_t>& out) {
    if (cp >= kSBase && cp < kSBase + kSCount) {
        const char32_t s = cp - kSBase;
        out.push_back(kLBase + s / kNCount);
        out.push_back(kVBase + (s % kNCount) / kTCount);
        if (s % kTCount != 0) out.push_back(kTBase + s % kTCount);
        return;
    }
    const std::uint32_t* end = data::kDecompositionCodePoints + data::kDecompositionCount;
    const std::uint32_t* at = std::lower_bound(data::kDecompositionCodePoints, end, static_cast<std::uint32_t>(cp));
    if (at == end || *at != cp) { out.push_back(cp); return; }
    const auto i = static_cast<std::size_t>(at - data::kDecompositionCodePoints);
    for (std::size_t k = 0; k < data::kDecompositionLengths[i]; ++k) out.push_back(data::kDecompositionPool[data::kDecompositionOffsets[i] + k]);
}

// the code points decomposed and each run of non-starters in canonical order (a stable sort by combining class)
void canonical_decomposition(const std::vector<char32_t>& in, std::vector<char32_t>& out) {
    for (const char32_t cp : in) decompose(cp, out);
    for (std::size_t i = 0; i < out.size();) {
        if (canonical_combining_class(out[i]) == 0) { ++i; continue; }
        std::size_t j = i;
        while (j < out.size() && canonical_combining_class(out[j]) != 0) ++j;
        std::stable_sort(out.begin() + static_cast<std::ptrdiff_t>(i), out.begin() + static_cast<std::ptrdiff_t>(j),
                         [](char32_t a, char32_t b) { return canonical_combining_class(a) < canonical_combining_class(b); });
        i = j;
    }
}

bool compose_pair(char32_t a, char32_t b, char32_t& out) {
    if (a >= kLBase && a < kLBase + kLCount && b >= kVBase && b < kVBase + kVCount) {
        out = kSBase + ((a - kLBase) * kVCount + (b - kVBase)) * kTCount;
        return true;
    }
    if (a >= kSBase && a < kSBase + kSCount && (a - kSBase) % kTCount == 0 && b > kTBase && b < kTBase + kTCount) {
        out = a + (b - kTBase);
        return true;
    }
    const std::uint64_t key = (static_cast<std::uint64_t>(a) << 21) | b;
    const std::uint64_t* end = data::kCompositionPairs + data::kCompositionCount;
    const std::uint64_t* at = std::lower_bound(data::kCompositionPairs, end, key);
    if (at == end || *at != key) return false;
    out = data::kCompositionResults[at - data::kCompositionPairs];
    return true;
}

// UAX #15 canonical composition: a character joins the last starter unless a character between them blocks it
void compose(std::vector<char32_t>& cps) {
    if (cps.empty()) return;
    std::size_t starter = 0, write = 1;
    int last_class = canonical_combining_class(cps[0]) == 0 ? 0 : 256;
    for (std::size_t i = 1; i < cps.size(); ++i) {
        const char32_t c = cps[i];
        const int cls = canonical_combining_class(c);
        char32_t composite = 0;
        if ((last_class < cls || last_class == 0) && compose_pair(cps[starter], c, composite)) {
            cps[starter] = composite;
            continue;
        }
        if (cls == 0) starter = write;
        last_class = cls;
        cps[write++] = c;
    }
    cps.resize(write);
}

bool all_ascii(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](char c) { return static_cast<std::uint8_t>(c) < 0x80; });
}

}  // namespace

std::uint8_t canonical_combining_class(char32_t code_point) noexcept {
    const std::uint32_t* end = data::kCombiningClassFirst + data::kCombiningClassCount;
    const std::uint32_t* at = std::upper_bound(data::kCombiningClassFirst, end, static_cast<std::uint32_t>(code_point));
    if (at == data::kCombiningClassFirst) return 0;
    const auto i = static_cast<std::size_t>(at - data::kCombiningClassFirst) - 1;
    return code_point <= data::kCombiningClassLast[i] ? data::kCombiningClassValue[i] : std::uint8_t{0};
}

std::string nfd(std::string_view utf8) {
    std::vector<char32_t> in, out;
    if (all_ascii(utf8) || !decode_strict(utf8, in)) return std::string(utf8);
    canonical_decomposition(in, out);
    return utf8_encode(out);
}

std::string nfc(std::string_view utf8) {
    std::vector<char32_t> in, out;
    if (all_ascii(utf8) || !decode_strict(utf8, in)) return std::string(utf8);
    canonical_decomposition(in, out);
    compose(out);
    return utf8_encode(out);
}

}  // namespace jage::text
