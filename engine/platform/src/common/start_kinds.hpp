#pragma once
#include <cstdint>

#include "jage/platform/os_sources.hpp"

namespace jage::platform::detail {

// The process test can hold the calling thread as soon as a tied tool has started.
inline constinit thread_local void (*tied_tool_started)(std::uint32_t) = nullptr;

}  // namespace jage::platform::detail
