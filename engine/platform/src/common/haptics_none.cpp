// A build without device haptics of its own (manual 04, "Device haptics"): desktops, the server profile, an external platform.
#include "haptics_internal.hpp"

namespace jage::platform::haptics::detail {

std::unique_ptr<SystemBackend> make_builtin_backend() { return nullptr; }
std::string_view builtin_missing_reason() noexcept {
#if defined(JAGE_HAPTICS_SERVER_PROFILE)
    return "the server profile drives no device haptics";
#elif defined(JAGE_HAPTICS_EXTERNAL_PLATFORM)
    return "this platform's port registers no device haptics";
#elif defined(__APPLE__)
    return "macOS has no device haptics backend: a phone's vibrator is Android and iOS only, a controller rumbles through Gamepad.SetRumble";
#elif defined(_WIN32)
    return "Windows has no device haptics backend: a phone's vibrator is Android and iOS only, a controller rumbles through Gamepad.SetRumble";
#elif defined(__linux__)
    return "Linux has no device haptics backend: a phone's vibrator is Android and iOS only, a controller rumbles through Gamepad.SetRumble";
#else
    return "this platform has no device haptics backend";
#endif
}

}  // namespace jage::platform::haptics::detail
