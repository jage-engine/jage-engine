#pragma once
#include "jage/vegetation/drawn.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::vegetation {

// The one-chunk meadow of the render twin's tests drawn one frame on `r`, for tests outside the twin; it lives as long as the handle.
struct DrawnMeadow;
[[nodiscard]] std::shared_ptr<DrawnMeadow> draw_test_meadow(renderer::Renderer& r, std::string& error);

}  // namespace jage::vegetation

JAGE_FP_STRICT_END
