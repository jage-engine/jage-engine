#pragma once
#include <cstdint>
#include <span>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core {

// Small statistics of reports (manual 02, the file list: `jage/core/stats.hpp`).

// The k-th smallest value with k = max(1, ceil(q * n)), "nearest rank"; 0 for an empty span. Reorders `values`.
[[nodiscard]] double quantile_nearest_rank(std::span<double> values, double q) noexcept;
[[nodiscard]] std::int64_t quantile_nearest_rank(std::span<std::int64_t> values, double q) noexcept;

}  // namespace jage::core

JAGE_FP_STRICT_END
