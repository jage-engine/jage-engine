// Why a raise on macOS did not bring the window forward, chosen from what was seen; pure, so the tests check it on every host.
#pragma once

#include <cstdint>
#include <string>

namespace jage::platform::macos {

enum class RaiseMiss : std::uint8_t { CallerInactive, Minimised, Late };

// The caller's state decides first: macOS hands activation over only from the active application.
[[nodiscard]] inline RaiseMiss raise_miss(bool caller_active, bool target_on_screen) noexcept {
    if (!caller_active) return RaiseMiss::CallerInactive;
    return target_on_screen ? RaiseMiss::Late : RaiseMiss::Minimised;
}

[[nodiscard]] inline std::string raise_miss_text(RaiseMiss miss, std::uint32_t pid, std::uint32_t front) {
    const std::string who = "process " + std::to_string(pid);
    const std::string kept = front != 0 ? "the window of process " + std::to_string(front) : std::string("another window");
    switch (miss) {
    case RaiseMiss::CallerInactive:
        return "macOS kept " + kept + " in front of " + who + ": it hands the front to another application only when the calling application is the active one";
    case RaiseMiss::Minimised:
        return "the windows of " + who + " are minimised and did not come back within 1.5 s";
    case RaiseMiss::Late:
        break;
    }
    return "the window of " + who + " did not come to the front within 1.5 s (" + kept + " stayed in front)";
}

}  // namespace jage::platform::macos
