// A build without a gallery or share sheet of its own (manual 04, "Gallery and share sheet"): desktops, the server profile, an external platform.
#include "share_internal.hpp"

namespace jage::platform::share::detail {

std::unique_ptr<SystemBackend> make_builtin_backend() { return nullptr; }
std::string_view builtin_missing_reason() noexcept {
#if defined(JAGE_SHARE_SERVER_PROFILE)
    return "the server profile carries no photo gallery or share sheet";
#elif defined(JAGE_SHARE_EXTERNAL_PLATFORM)
    return "this platform's port registers no photo gallery or share sheet";
#elif defined(__APPLE__)
    return "macOS has no photo gallery or share sheet backend: they are Android and iOS only";
#elif defined(_WIN32)
    return "Windows has no photo gallery or share sheet backend: they are Android and iOS only";
#elif defined(__linux__)
    return "Linux has no photo gallery or share sheet backend: they are Android and iOS only";
#else
    return "this platform has no photo gallery or share sheet backend";
#endif
}

}  // namespace jage::platform::share::detail
