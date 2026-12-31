#pragma once
#include <cstddef>
#include <cstdint>

#include "jage/player/lifecycle.hpp"

// The host's side of the lifecycle listeners (lifecycle.cpp).
namespace jage::player::detail {

std::size_t run_suspending_listeners(const platform::SuspendNotice& notice);  // the listeners that heard it
void run_resumed_listeners(std::int64_t slept_ns);

}  // namespace jage::player::detail
