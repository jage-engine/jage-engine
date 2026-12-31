#pragma once
#include "jage/tween/ease.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// In the package's sources only: they compile under the simulation floating-point policy (no contraction).
namespace jage::tween::detail {
// One table segment's cubic Hermite at `t` in [0, 1): the table path of `evaluate`.
[[nodiscard]] inline float ease_hermite(const EaseTable& tb, float t) noexcept {
    const float x = t * static_cast<float>(kEaseSegments);
    const auto whole = static_cast<std::int32_t>(x);
    const std::uint32_t i = whole < static_cast<std::int32_t>(kEaseSegments) ? static_cast<std::uint32_t>(whole) : kEaseSegments - 1;
    const float u = x - static_cast<float>(i);
    const EaseSample a = tb[i], b = tb[i + 1];
    const float d = b.value - a.value;
    const float c2 = 3.0f * d - 2.0f * a.slope - b.slope;
    const float c3 = a.slope + b.slope - 2.0f * d;
    return a.value + u * (a.slope + u * (c2 + u * c3));
}
}  // namespace jage::tween::detail

JAGE_FP_STRICT_END
