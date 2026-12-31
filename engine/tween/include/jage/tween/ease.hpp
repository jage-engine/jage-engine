#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The standard eases (manual chapter 43, "Easing"): one global table of 257 samples of value and slope per ease, built once
// through detmath, evaluated by one cubic Hermite; the eases with kinks or infinite slopes evaluate their closed form.
namespace jage::tween {

enum class Ease : std::uint16_t {
    Linear = 0,
    InSine, OutSine, InOutSine,
    InQuad, OutQuad, InOutQuad,
    InCubic, OutCubic, InOutCubic,
    InQuart, OutQuart, InOutQuart,
    InQuint, OutQuint, InOutQuint,
    InExpo, OutExpo, InOutExpo,
    InCirc, OutCirc, InOutCirc,
    InBack, OutBack, InOutBack,
    InElastic, OutElastic, InOutElastic,
    InBounce, OutBounce, InOutBounce,
};
inline constexpr std::uint16_t kEaseCount = 31;
inline constexpr std::uint32_t kEaseSegments = 256;

struct EaseSample {
    float value = 0;
    float slope = 0;  // the derivative times one segment's width (1/256)
};
using EaseTable = std::array<EaseSample, kEaseSegments + 1>;

[[nodiscard]] std::string_view ease_name(Ease e) noexcept;
// The ease of a name ("OutCubic"); false for an unknown name.
[[nodiscard]] bool parse_ease(std::string_view name, Ease& out) noexcept;
// True when the ease evaluates its closed form (Circ, Bounce), false when it evaluates the table (Linear is the identity).
[[nodiscard]] constexpr bool ease_is_closed_form(Ease e) noexcept {
    switch (e) {
        case Ease::InCirc: case Ease::OutCirc: case Ease::InOutCirc:
        case Ease::InBounce: case Ease::OutBounce: case Ease::InOutBounce: return true;
        default: return false;
    }
}

// The global table, every ease in enum order; built on the first call, the same bits on every platform.
[[nodiscard]] std::span<const EaseTable, kEaseCount> ease_tables() noexcept;
// XXH64 of the table's bytes.
[[nodiscard]] std::uint64_t ease_table_digest() noexcept;

// The eased share at `t` in 0..1: exactly 0 at or below 0 and exactly 1 at or above 1; NaN gives 0.
[[nodiscard]] float evaluate(Ease e, double t) noexcept;

// The closed form in double, the reference of the accuracy test.
[[nodiscard]] double reference(Ease e, double t) noexcept;
// XXH64 of the float bits of `samples` evaluations at i / samples for i in 0..samples-1.
[[nodiscard]] std::uint64_t evaluation_digest(Ease e, std::uint32_t samples) noexcept;

}  // namespace jage::tween

JAGE_FP_STRICT_END
