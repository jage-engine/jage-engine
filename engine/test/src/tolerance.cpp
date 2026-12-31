#include "jage/test/tolerance.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <type_traits>

#include "jage/platform/file.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/test.hpp"

namespace jage::test {
namespace {

// The value's place on one ordered line of its bit patterns: -0 and +0 meet at the line's middle.
template <class F>
std::uint64_t ordered(F v) noexcept {
    using U = std::conditional_t<sizeof(F) == 4, std::uint32_t, std::uint64_t>;
    constexpr U sign = U{1} << (sizeof(F) * 8 - 1);
    const U bits = std::bit_cast<U>(v);
    const U magnitude = bits & static_cast<U>(~sign);
    const std::uint64_t middle = std::uint64_t{1} << 63;
    return (bits & sign) != 0 ? middle - magnitude : middle + magnitude;
}

template <class F>
double ulps_apart(F a, F b) noexcept {
    const std::uint64_t x = ordered(a), y = ordered(b);
    return static_cast<double>(x > y ? x - y : y - x);
}

template <class F>
bool within(F a, F b, const Tolerance& t, double& ulps) noexcept {
    ulps = 0;
    if (std::isnan(a) || std::isnan(b)) {
        ulps = std::isnan(a) && std::isnan(b) ? 0.0 : std::numeric_limits<double>::infinity();
        return std::isnan(a) && std::isnan(b);
    }
    if (std::isinf(a) || std::isinf(b)) {
        ulps = a == b ? 0.0 : std::numeric_limits<double>::infinity();
        return a == b;
    }
    ulps = ulps_apart(a, b);
    const double da = static_cast<double>(a), db = static_cast<double>(b), apart = std::fabs(da - db);
    return apart <= t.absolute || apart <= t.relative * std::max(std::fabs(da), std::fabs(db)) || ulps <= static_cast<double>(t.ulps);
}

template <class F>
Mismatch compare(std::span<const F> actual, std::span<const F> reference, const Tolerance& t) noexcept {
    Mismatch m;
    if (actual.size() != reference.size()) {
        m.count = std::max(actual.size(), reference.size());
        m.worst = std::min(actual.size(), reference.size());
        m.worst_error = std::numeric_limits<double>::infinity();
        m.actual = static_cast<double>(actual.size());
        m.reference = static_cast<double>(reference.size());
        return m;
    }
    double worst = -1;
    bool worst_misses = false;
    for (std::size_t i = 0; i < actual.size(); ++i) {
        double ulps = 0;
        const bool miss = !within(actual[i], reference[i], t, ulps);
        if (miss) ++m.count;
        // the worst of the misses, else of all
        if ((miss && !worst_misses) || (miss == worst_misses && ulps > worst)) {
            worst = ulps;
            worst_misses = miss;
            m.worst = i;
            m.worst_error = ulps;
            m.actual = static_cast<double>(actual[i]);
            m.reference = static_cast<double>(reference[i]);
        }
    }
    return m;
}

template <class F>
bool check_values(std::string_view what, std::span<const F> actual, std::span<const F> reference, const Tolerance& t, std::size_t allowed, std::source_location where) {
    const Mismatch m = compare(actual, reference, t);
    if (m.count <= allowed) return true;
    std::string line;
    if (actual.size() != reference.size()) {
        line = std::string(what) + ": " + std::to_string(actual.size()) + " values against " + std::to_string(reference.size()) + " in the reference";
    } else {
        char text[256];
        std::snprintf(text, sizeof text, "%zu of %zu values outside the bounds (%zu allowed), worst at %zu: %.9g against %.9g, %.0f ulps", m.count, actual.size(), allowed,
                      m.worst, m.actual, m.reference, m.worst_error);
        line = std::string(what) + ": " + text;
    }
    std::printf("    %s\n", line.c_str());
    jage::test::check(false, line, where);
    return false;
}

template <class W>
std::vector<std::uint8_t> to_bytes(std::span<const W> words) {
    std::vector<std::uint8_t> out(words.size() * sizeof(W));
    for (std::size_t i = 0; i < words.size(); ++i)
        for (std::size_t b = 0; b < sizeof(W); ++b) out[i * sizeof(W) + b] = static_cast<std::uint8_t>((words[i] >> (8 * b)) & 0xFFu);
    return out;
}

template <class W>
bool from_bytes(std::string_view file, const std::vector<std::uint8_t>& bytes, std::vector<W>& out, std::source_location where) {
    out.clear();
    if (bytes.size() % sizeof(W) != 0) {
        const std::string line = "the reference " + std::string(file) + " is " + std::to_string(bytes.size()) + " bytes, not a whole number of values";
        std::printf("    %s\n", line.c_str());
        jage::test::check(false, line, where);
        return false;
    }
    out.assign(bytes.size() / sizeof(W), W{0});
    for (std::size_t i = 0; i < out.size(); ++i)
        for (std::size_t b = 0; b < sizeof(W); ++b) out[i] = static_cast<W>(out[i] | static_cast<W>(static_cast<W>(bytes[i * sizeof(W) + b]) << (8 * b)));
    return true;
}

template <class W>
Mismatch compare_words(std::span<const W> actual, std::span<const W> reference, std::uint32_t step) noexcept {
    Mismatch m;
    if (actual.size() != reference.size()) {
        m.count = std::max(actual.size(), reference.size());
        m.worst = std::min(actual.size(), reference.size());
        m.worst_error = std::numeric_limits<double>::infinity();
        m.actual = static_cast<double>(actual.size());
        m.reference = static_cast<double>(reference.size());
        return m;
    }
    double worst = -1;
    bool worst_misses = false;
    for (std::size_t i = 0; i < actual.size(); ++i) {
        const std::uint64_t a = actual[i], b = reference[i], apart = a > b ? a - b : b - a;
        const bool miss = apart > step;
        if (miss) ++m.count;
        if ((miss && !worst_misses) || (miss == worst_misses && static_cast<double>(apart) > worst)) {
            worst = static_cast<double>(apart);
            worst_misses = miss;
            m.worst = i;
            m.worst_error = worst;
            m.actual = static_cast<double>(a);
            m.reference = static_cast<double>(b);
        }
    }
    return m;
}

template <class W>
bool check_words(std::string_view what, std::span<const W> actual, std::span<const W> reference, std::uint32_t step, std::size_t allowed, std::source_location where) {
    const Mismatch m = compare_words(actual, reference, step);
    if (m.count <= allowed) return true;
    std::string line;
    if (actual.size() != reference.size()) {
        line = std::string(what) + ": " + std::to_string(actual.size()) + " values against " + std::to_string(reference.size()) + " in the reference";
    } else {
        char text[256];
        std::snprintf(text, sizeof text, "%zu of %zu values more than %u apart (%zu allowed), worst at %zu: %.0f against %.0f, %.0f apart", m.count, actual.size(), step, allowed, m.worst,
                      m.actual, m.reference, m.worst_error);
        line = std::string(what) + ": " + text;
    }
    std::printf("    %s\n", line.c_str());
    jage::test::check(false, line, where);
    return false;
}

// Loads `file` into `out` (true), writes `actual` under the switch (false, no failure) or fails a check that names it (false).
template <class W>
bool fetch_words(std::string_view file, std::span<const W> actual, std::vector<W>& out, std::source_location where) {
    std::vector<std::uint8_t> bytes;
    const ReferenceFetch fetched = fetch_reference(reference_policy(), file, platform::executable_directory(), to_bytes(actual), bytes, true);
    if (fetched.outcome == ReferenceOutcome::Missing) {
        std::printf("    %s\n", fetched.note.c_str());
        jage::test::check(false, fetched.note, where);
        return false;
    }
    if (!fetched.note.empty()) std::printf("    %s\n", fetched.note.c_str());
    return fetched.outcome == ReferenceOutcome::Loaded && from_bytes(file, bytes, out, where);
}

template <class F, class W>
bool fetch_values(std::string_view file, std::span<const F> actual, std::vector<F>& out, std::source_location where) {
    std::vector<W> words(actual.size()), read;
    for (std::size_t i = 0; i < actual.size(); ++i) words[i] = std::bit_cast<W>(actual[i]);
    if (!fetch_words<W>(file, words, read, where)) return false;
    out.resize(read.size());
    for (std::size_t i = 0; i < read.size(); ++i) out[i] = std::bit_cast<F>(read[i]);
    return true;
}

template <class F, class W>
bool check_reference(std::string_view file, std::span<const F> actual, const Tolerance& t, std::size_t allowed, std::source_location where) {
    std::vector<F> reference;
    if (!fetch_values<F, W>(file, actual, reference, where)) return reference_policy().writes();
    return check_values<F>(file, actual, reference, t, allowed, where);
}

template <class W>
bool check_words_reference(std::string_view file, std::span<const W> actual, std::uint32_t step, std::size_t allowed, std::source_location where) {
    std::vector<W> reference;
    if (!fetch_words<W>(file, actual, reference, where)) return reference_policy().writes();
    return check_words<W>(file, actual, reference, step, allowed, where);
}

}  // namespace

Mismatch compare_within(std::span<const float> actual, std::span<const float> reference, Tolerance t) noexcept { return compare(actual, reference, t); }
Mismatch compare_within(std::span<const double> actual, std::span<const double> reference, Tolerance t) noexcept { return compare(actual, reference, t); }

bool check_within(std::string_view what, std::span<const float> actual, std::span<const float> reference, Tolerance t, std::size_t allowed, std::source_location where) {
    return check_values(what, actual, reference, t, allowed, where);
}
bool check_within(std::string_view what, std::span<const double> actual, std::span<const double> reference, Tolerance t, std::size_t allowed, std::source_location where) {
    return check_values(what, actual, reference, t, allowed, where);
}

bool check_within_reference(std::string_view file, std::span<const float> actual, Tolerance t, std::size_t allowed, std::source_location where) {
    return check_reference<float, std::uint32_t>(file, actual, t, allowed, where);
}
bool check_within_reference(std::string_view file, std::span<const double> actual, Tolerance t, std::size_t allowed, std::source_location where) {
    return check_reference<double, std::uint64_t>(file, actual, t, allowed, where);
}

bool read_u32_reference(std::string_view file, std::vector<std::uint32_t>& out, std::source_location where) {
    std::vector<std::uint8_t> bytes;
    if (!read_reference(file, bytes, where)) return false;
    return from_bytes(file, bytes, out, where);
}
bool read_u32_reference(std::string_view file, std::span<const std::uint32_t> actual, std::vector<std::uint32_t>& out, std::source_location where) {
    return fetch_words(file, actual, out, where);
}
bool read_f32_reference(std::string_view file, std::span<const float> actual, std::vector<float>& out, std::source_location where) {
    return fetch_values<float, std::uint32_t>(file, actual, out, where);
}

Mismatch compare_within(std::span<const std::uint8_t> actual, std::span<const std::uint8_t> reference, std::uint32_t step) noexcept { return compare_words(actual, reference, step); }
Mismatch compare_within(std::span<const std::uint16_t> actual, std::span<const std::uint16_t> reference, std::uint32_t step) noexcept { return compare_words(actual, reference, step); }
Mismatch compare_within(std::span<const std::uint32_t> actual, std::span<const std::uint32_t> reference, std::uint32_t step) noexcept { return compare_words(actual, reference, step); }

bool check_within(std::string_view what, std::span<const std::uint8_t> actual, std::span<const std::uint8_t> reference, std::uint32_t step, std::size_t allowed, std::source_location where) {
    return check_words(what, actual, reference, step, allowed, where);
}
bool check_within(std::string_view what, std::span<const std::uint16_t> actual, std::span<const std::uint16_t> reference, std::uint32_t step, std::size_t allowed, std::source_location where) {
    return check_words(what, actual, reference, step, allowed, where);
}
bool check_within(std::string_view what, std::span<const std::uint32_t> actual, std::span<const std::uint32_t> reference, std::uint32_t step, std::size_t allowed, std::source_location where) {
    return check_words(what, actual, reference, step, allowed, where);
}

bool check_within_reference(std::string_view file, std::span<const std::uint8_t> actual, std::uint32_t step, std::size_t allowed, std::source_location where) {
    return check_words_reference(file, actual, step, allowed, where);
}
bool check_within_reference(std::string_view file, std::span<const std::uint16_t> actual, std::uint32_t step, std::size_t allowed, std::source_location where) {
    return check_words_reference(file, actual, step, allowed, where);
}
bool check_within_reference(std::string_view file, std::span<const std::uint32_t> actual, std::uint32_t step, std::size_t allowed, std::source_location where) {
    return check_words_reference(file, actual, step, allowed, where);
}

bool read_u16_reference(std::string_view file, std::span<const std::uint16_t> actual, std::vector<std::uint16_t>& out, std::source_location where) {
    return fetch_words(file, actual, out, where);
}
bool read_u8_reference(std::string_view file, std::span<const std::uint8_t> actual, std::vector<std::uint8_t>& out, std::source_location where) {
    return fetch_words(file, actual, out, where);
}

}  // namespace jage::test
