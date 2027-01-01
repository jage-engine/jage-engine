// The start window where the build has no window system of its own for it.
#include "start_window.hpp"

namespace jage::platform::start_window {

std::unique_ptr<Surface> make_surface(const StartWindowDesc&) { return nullptr; }

}  // namespace jage::platform::start_window
