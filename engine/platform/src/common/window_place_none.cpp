// A system that places no windows beside each other: nothing to fit.
#include "jage/platform/window.hpp"

namespace jage::platform {

bool window_place(WindowId, WindowPlace&) { return false; }

}  // namespace jage::platform
