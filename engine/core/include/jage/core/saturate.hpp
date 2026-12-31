#pragma once
// A floating-point value as an integer for every input: NaN is 0 and a value outside the range of the type saturates. A plain static_cast is
// undefined for those inputs, and a number read from a file can be any of them.
#include <cstdint>
#include <limits>
#include <type_traits>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core {

template <typename I>
[[nodiscard]] constexpr I saturate_cast(double v) noexcept {
    static_assert(std::is_integral_v<I> && !std::is_same_v<I, bool>);
    if (v != v) return I{0};
    if (v <= static_cast<double>(std::numeric_limits<I>::min())) return std::numeric_limits<I>::min();
    if (v >= static_cast<double>(std::numeric_limits<I>::max())) return std::numeric_limits<I>::max();
    return static_cast<I>(v);
}
template <typename I, typename F>
    requires std::is_floating_point_v<F>
[[nodiscard]] constexpr I saturate_cast(F v) noexcept {
    return saturate_cast<I>(static_cast<double>(v));  // a float's every value is a double's: the same result, no implicit promotion
}

}  // namespace jage::core

JAGE_FP_STRICT_END
