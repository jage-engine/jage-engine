// Thai word breaking: dictionary maximal matching over Thai character clusters.
#include <algorithm>
#include <limits>

#include "segmentation_internal.hpp"
#include "jage/text/segmentation.hpp"
#include "jage/text/unicode_data.hpp"

namespace jage::text {
namespace {

// The dictionary decoded once: words in code point order, as bytes of (code point - U+0DFF).
struct Dictionary {
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint32_t> starts;  // word i is bytes[starts[i], starts[i + 1])

    Dictionary() {
        std::vector<std::uint8_t> previous;
        std::vector<std::uint8_t> word;
        for (std::size_t i = 0; i < data::kThaiWordsSize;) {
            const std::size_t shared = data::kThaiWords[i++];
            word.assign(previous.begin(), previous.begin() + static_cast<std::ptrdiff_t>(std::min(shared, previous.size())));
            while (i < data::kThaiWordsSize && data::kThaiWords[i] != 0) word.push_back(data::kThaiWords[i++]);
            ++i;
            starts.push_back(static_cast<std::uint32_t>(bytes.size()));
            bytes.insert(bytes.end(), word.begin(), word.end());
            previous = word;
        }
        starts.push_back(static_cast<std::uint32_t>(bytes.size()));
    }
    [[nodiscard]] std::size_t size() const noexcept { return starts.size() - 1; }
    [[nodiscard]] std::size_t length(std::size_t w) const noexcept { return starts[w + 1] - starts[w]; }
    [[nodiscard]] int byte_at(std::size_t w, std::size_t depth) const noexcept { return depth < length(w) ? bytes[starts[w] + depth] : 0; }

    // Calls f(length) for every dictionary word that is a prefix of the encoded text, shortest first.
    template <class F> void prefixes(const std::uint8_t* text, std::size_t available, F&& f) const {
        std::size_t lo = 0, hi = size();
        for (std::size_t depth = 0; depth < available && lo < hi; ++depth) {
            // words of exactly `depth` bytes sort first in the range: one of them is a match
            if (depth > 0 && length(lo) == depth) { f(depth); ++lo; if (lo >= hi) break; }
            const int c = text[depth];
            std::size_t a = lo, b = hi;
            while (a < b) { const std::size_t m = (a + b) / 2; if (byte_at(m, depth) < c) a = m + 1; else b = m; }
            lo = a;
            b = hi;
            std::size_t e = lo;
            while (e < b) { const std::size_t m = (e + b) / 2; if (byte_at(m, depth) <= c) e = m + 1; else b = m; }
            hi = e;
        }
        if (lo < hi && available > 0 && length(lo) == available) f(available);
    }
};

const Dictionary& dictionary() { static const Dictionary d; return d; }

bool encode(char32_t cp, std::uint8_t& out) noexcept {
    if (cp < 0x0E01 || cp > 0x0E5B) return false;
    out = static_cast<std::uint8_t>(cp - 0x0DFF);
    return true;
}

// A cluster boundary: no break after a leading vowel, none before a following vowel, a sign or a tone mark.
bool cluster_boundary(std::span<const char32_t> cps, std::size_t i) noexcept {
    if (i == 0 || i >= cps.size()) return true;
    const char32_t prev = cps[i - 1], cur = cps[i];
    if (prev >= 0x0E40 && prev <= 0x0E44) return false;
    if ((cur >= 0x0E30 && cur <= 0x0E3A) || (cur >= 0x0E45 && cur <= 0x0E4E)) return false;
    return true;
}

using Cost = detail::ThaiCost;
constexpr std::uint32_t kInvalid = detail::kThaiInvalid;

}  // namespace

std::size_t thai_dictionary_size() { return dictionary().size(); }

bool thai_dictionary_contains(std::span<const char32_t> word) {
    std::vector<std::uint8_t> encoded;
    for (const char32_t cp : word) { std::uint8_t b; if (!encode(cp, b)) return false; encoded.push_back(b); }
    bool found = false;
    dictionary().prefixes(encoded.data(), encoded.size(), [&](std::size_t length) { if (length == encoded.size()) found = true; });
    return found && !encoded.empty();
}

void thai_word_boundaries(std::span<const char32_t> cps, std::vector<std::uint8_t>& boundaries) {
    detail::ThaiWork work;
    detail::thai_word_boundaries(cps, boundaries, work);
}

void detail::thai_word_boundaries(std::span<const char32_t> cps, std::vector<std::uint8_t>& boundaries, ThaiWork& work) {
    const std::size_t n = cps.size();
    boundaries.assign(n + 1, 0);
    boundaries[0] = boundaries[n] = 1;
    if (n < 2) return;
    std::vector<std::uint8_t>& encoded = work.encoded;
    std::vector<bool>& thai = work.thai;
    encoded.assign(n, 0);
    thai.assign(n, false);
    for (std::size_t i = 0; i < n; ++i) thai[i] = encode(cps[i], encoded[i]);
    const Dictionary& dict = dictionary();
    // Backward dynamic programme: best[i] segments cps[i..n); fewest unknown clusters, then fewest words, ties go to the longer first word.
    std::vector<Cost>& best = work.best;
    std::vector<std::uint32_t>& next = work.next;
    std::vector<bool>& known = work.known;
    best.assign(n + 1, Cost{});
    next.assign(n + 1, 0);
    known.assign(n + 1, false);
    best[n] = Cost{0, 0};
    for (std::size_t i = n; i-- > 0;) {
        Cost here;
        std::size_t to = i + 1;
        bool word = false;
        if (thai[i]) {
            std::size_t run = 0;
            while (i + run < n && thai[i + run]) ++run;
            dict.prefixes(encoded.data() + i, run, [&](std::size_t length) {
                const std::size_t j = i + length;
                if (!cluster_boundary(cps, j) || best[j].unknown >= kInvalid) return;
                const Cost c{best[j].unknown, best[j].words + 1};
                if (!(here < c)) { here = c; to = j; word = true; }
            });
        }
        std::size_t j = i + 1;
        while (j < n && !cluster_boundary(cps, j)) ++j;
        const Cost unknown{best[j].unknown + 1, best[j].words + 1};
        if (unknown < here) { here = unknown; to = j; word = false; }
        best[i] = here;
        next[i] = static_cast<std::uint32_t>(to);
        known[i] = word;
    }
    // Walk the segmentation; consecutive unknown clusters stay one piece.
    std::size_t i = 0;
    bool previous_unknown = false;
    while (i < n) {
        const std::size_t j = next[i];
        const bool unknown = !known[i];
        if (i > 0 && !(unknown && previous_unknown)) boundaries[i] = 1;
        previous_unknown = unknown;
        i = j;
    }
}

}  // namespace jage::text
