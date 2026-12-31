#pragma once
#include <cstdint>

namespace jage::core {

// The calling thread's simulation step depth: a world's step raises it, the jobs the step submits carry it (manual 02).
[[nodiscard]] std::uint32_t thread_step_depth() noexcept;
void set_thread_step_depth(std::uint32_t depth) noexcept;

}  // namespace jage::core
