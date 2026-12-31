// A build that carries no controller mapping file: an external platform reads its own pads.
#include "controller_map.hpp"

namespace jage::platform::controller_map {

std::string_view database() noexcept { return {}; }

}  // namespace jage::platform::controller_map
