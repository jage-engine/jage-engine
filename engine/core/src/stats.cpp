#include "jage/core/stats.hpp"

#include <algorithm>
#include <cmath>

namespace jage::core {
namespace {

// the 0-based index of the nearest rank: max(1, ceil(q * n)) - 1, q clamped to 0 to 1 and NaN counted as 0
std::size_t rank_index(std::size_t n, double q) noexcept {
    const double c = std::isnan(q) ? 0.0 : std::clamp(q, 0.0, 1.0);
    const double rank = std::ceil(c * static_cast<double>(n));
    const std::size_t k = rank < 1 ? 1 : std::min(n, static_cast<std::size_t>(rank));
    return k - 1;
}

template <typename T>
T nearest_rank(std::span<T> values, double q) noexcept {
    if (values.empty()) return T{0};
    const auto at = values.begin() + static_cast<std::ptrdiff_t>(rank_index(values.size(), q));
    std::nth_element(values.begin(), at, values.end());
    return *at;
}

}  // namespace

double quantile_nearest_rank(std::span<double> values, double q) noexcept { return nearest_rank(values, q); }

std::int64_t quantile_nearest_rank(std::span<std::int64_t> values, double q) noexcept { return nearest_rank(values, q); }

}  // namespace jage::core
