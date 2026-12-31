#pragma once
#include <string_view>

namespace jage::platform {
// The profiler's rings as text into the file at `path`: `jage profile` and the Profiler panel's Save capture.
[[nodiscard]] bool save_profile(std::string_view path);
void link_output_commands() noexcept;  // keeps `jage docs` and `jage profile` in a binary that links the static library in parts
}  // namespace jage::platform
