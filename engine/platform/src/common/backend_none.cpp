// Backend hooks of a platform without native dialogs and sensors: a Linux server and console ports.
#include "jage/platform/backend.hpp"

namespace jage::platform::backend {

DialogOutcome native_open_file(const FileDialogDesc&, std::vector<std::string>&) { return DialogOutcome::Unavailable; }
DialogOutcome native_save_file(const FileDialogDesc&, std::string&) { return DialogOutcome::Unavailable; }
DialogOutcome native_pick_folder(const FileDialogDesc&, std::string&) { return DialogOutcome::Unavailable; }
bool native_message_box(const MessageBoxDesc&, bool, MessageResult&) { return false; }
bool native_post_pointer(WindowId, EventType, MouseButton, float, float) { return false; }
void native_confine_cursor(WindowId, bool) {}
void native_set_cursor_shape(WindowId, CursorShape) {}
bool native_cursor_hidden() noexcept { return false; }
bool native_cursor_matches_shape(WindowId) noexcept { return true; }
void native_set_secure_input(WindowId, bool) {}

CapabilityInfo native_capability(Capability c) {
    switch (c) {
        case Capability::Touch: case Capability::MotionSensors: return {false, "null", "no touch or motion hardware layer on this backend"};
        case Capability::Haptics:
#if defined(JAGE_PLATFORM_SERVER_PROFILE)
            return {false, "null", "the server profile carries no gamepads"};
#else
            return {false, "null", "no controller haptics layer on this backend"};
#endif
        case Capability::FileDialogs: return {false, "null", "no native dialogs on this backend"};
        default: return {false, "null", "unknown capability"};
    }
}

}  // namespace jage::platform::backend
