// The device haptics rows of the ABI table (manual 22, "Engine services"; manual 04, "Device haptics").
#include <string_view>
#include <vector>

#include "jage/platform/haptics.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/text_output.hpp"

namespace jage::scripting {
namespace {

namespace hp = platform::haptics;

void haptics_select(std::uint32_t backend) { hp::select(backend == 1 ? hp::Backend::Null : hp::Backend::System); }

std::uint32_t haptics_state() {
    const hp::Availability a = hp::availability();
    return (a.available ? JAGE_HAPTICS_AVAILABLE : 0u) | (a.off ? JAGE_HAPTICS_SETTING_OFF : 0u);
}

std::uint32_t haptics_text_snapshot(std::uint32_t which, char** text) {
    if (text != nullptr) *text = nullptr;
    TextOutput out{nullptr, 0, text};
    if (which == JAGE_HAPTICS_TEXT_BACKEND) return out.copy(hp::availability().backend);
    if (which == JAGE_HAPTICS_TEXT_REASON) return out.copy(hp::availability().reason);
    return 0;
}

std::int32_t haptics_play(std::uint32_t kind, std::uint32_t style, float seconds) {
    hp::Status s = hp::Status::InvalidRequest;
    switch (kind) {
        case JAGE_HAPTICS_IMPACT:
            if (style <= static_cast<std::uint32_t>(hp::Impact::Heavy)) s = hp::impact(static_cast<hp::Impact>(style));
            break;
        case JAGE_HAPTICS_SELECTION: s = hp::selection(); break;
        case JAGE_HAPTICS_NOTIFICATION:
            if (style <= static_cast<std::uint32_t>(hp::Notification::Error)) s = hp::notification(static_cast<hp::Notification>(style));
            break;
        case JAGE_HAPTICS_VIBRATE: s = hp::vibrate(seconds); break;
        default: break;
    }
    return static_cast<std::int32_t>(s);
}

void haptics_null(std::uint32_t flags, const char* reason, std::uint32_t length) {
    hp::null_backend::Config c;
    c.available = (flags & JAGE_HAPTICS_NULL_AVAILABLE) != 0;
    c.off = (flags & JAGE_HAPTICS_NULL_OFF) != 0;
    c.reason = reason != nullptr ? std::string_view(reason, length) : std::string_view();
    hp::null_backend::configure(c);
}

std::uint32_t haptics_null_played(std::uint32_t index, std::uint32_t* kind, std::uint32_t* style, std::uint32_t* milliseconds) {
    const std::vector<hp::Play> played = hp::null_backend::played();
    if (index < played.size()) {
        const hp::Play& p = played[index];
        if (kind != nullptr) *kind = static_cast<std::uint32_t>(p.kind);
        if (style != nullptr) *style = p.style;
        if (milliseconds != nullptr) *milliseconds = p.ms;
    }
    return static_cast<std::uint32_t>(played.size());
}

}  // namespace

void fill_haptics_rows(JageApi& t) {
    t.haptics_select = &haptics_select;
    t.haptics_state = &haptics_state;
    t.haptics_text_snapshot = &haptics_text_snapshot;
    t.haptics_play = &haptics_play;
    t.haptics_null = &haptics_null;
    t.haptics_null_played = &haptics_null_played;
}

}  // namespace jage::scripting
