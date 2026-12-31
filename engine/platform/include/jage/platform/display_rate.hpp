#pragma once
#include "jage/platform/window.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::platform {
[[nodiscard]] std::int64_t fixed_refresh_ns(WindowId window) noexcept;
[[nodiscard]] double display_refresh_hz(WindowId window) noexcept;
}
JAGE_FP_STRICT_END
