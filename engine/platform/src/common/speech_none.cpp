// A build without a text-to-speech backend of its own (manual 04, "Text to speech"): the server profile, an external platform.
#include "speech_internal.hpp"

namespace jage::platform::speech::detail {

std::unique_ptr<SystemBackend> make_builtin_backend() { return nullptr; }
std::string_view builtin_backend_name() noexcept { return "none"; }
std::string_view builtin_missing_reason() noexcept {
#if defined(JAGE_SPEECH_SERVER_PROFILE)
    return "the server profile carries no text-to-speech";
#elif defined(JAGE_SPEECH_EXTERNAL_PLATFORM)
    return "this platform's port registers no text-to-speech backend";
#else
    return "no text-to-speech backend on this platform";
#endif
}
bool main_thread_slice(double) { return false; }

}  // namespace jage::platform::speech::detail
