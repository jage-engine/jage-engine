#pragma once
#include <span>
#include <string_view>

namespace jage::sequencer {
using RenderStills = int (*)(std::span<const std::string_view>);
void set_still_renderer(RenderStills render) noexcept;
}  // namespace jage::sequencer
