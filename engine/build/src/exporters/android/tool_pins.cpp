// The Android module's parts, the table of android_tool_pins.inc (manual 28, "Platform modules").
#include <algorithm>
#include <span>
#include <string_view>

#include "jage/build/android.hpp"

namespace jage::build::android {
namespace {
#include "../../modules/android_tool_pins.inc"
}  // namespace

std::span<const ToolPart> tool_parts() noexcept { return kParts; }

std::span<const ToolLicence> tool_licences() noexcept { return kLicences; }

const ToolPart* tool_part(std::string_view id) noexcept {
    const auto it = std::find_if(std::begin(kParts), std::end(kParts), [&](const ToolPart& p) { return p.id == id; });
    return it == std::end(kParts) ? nullptr : &*it;
}

}  // namespace jage::build::android
