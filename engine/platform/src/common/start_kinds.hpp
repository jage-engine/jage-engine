#pragma once
#include <string_view>

#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"

namespace jage::platform::detail {

// False with one Error for a start that states nothing.
[[nodiscard]] bool thread_stated(ThreadKind kind) noexcept;
[[nodiscard]] bool program_stated(ProgramClass program_class, std::string_view program);

// The process test can hold the calling thread as soon as a tied tool has started.
inline constinit thread_local void (*tied_tool_started)(std::uint32_t) = nullptr;

}  // namespace jage::platform::detail
