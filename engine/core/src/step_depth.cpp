#include "jage/core/step_depth.hpp"

namespace jage::core {

namespace {
constinit thread_local std::uint32_t t_step_depth = 0;
}  // namespace

std::uint32_t thread_step_depth() noexcept { return t_step_depth; }
void set_thread_step_depth(std::uint32_t depth) noexcept { t_step_depth = depth; }

}  // namespace jage::core
