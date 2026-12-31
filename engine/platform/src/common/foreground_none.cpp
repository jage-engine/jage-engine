// A build that brings no other process's window forward (manual 04, "Other processes' windows"): the server profile, an external platform, iOS, Android.
#include <string>

#include "jage/platform/foreground.hpp"

namespace jage::platform {

bool raise_process_window(std::uint32_t pid, std::string& why) {
#if defined(JAGE_FOREGROUND_SERVER_PROFILE)
    why = "the server profile has no window system: it cannot bring the window of process " + std::to_string(pid) + " forward";
#elif defined(JAGE_FOREGROUND_EXTERNAL_PLATFORM)
    why = "this platform's port brings no other program's window forward (process " + std::to_string(pid) + ")";
#else
    why = "this system shows one application at a time and lets no program bring another one's window forward (process " + std::to_string(pid) + ")";
#endif
    return false;
}

std::uint32_t foreground_process_id() { return 0; }

}  // namespace jage::platform
