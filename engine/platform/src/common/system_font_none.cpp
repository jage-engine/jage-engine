#include "jage/platform/system_font.hpp"

namespace jage::platform {

bool system_ui_font(SystemFont& out) {
    out = SystemFont{};
    return false;
}

}  // namespace jage::platform
