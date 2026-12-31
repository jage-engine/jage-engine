#include "jage/framework/session.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/recent_lines.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"

#include <algorithm>
#include <cmath>

namespace jage::framework {
namespace {
using namespace jage;

void previous_tail(std::string_view path) {
    platform::MappedFile file;
    if (path.empty() || !file.open(path)) return;
    const auto bytes = file.bytes();
    if (bytes.empty()) return;
    std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (text.ends_with('\n')) text.remove_suffix(1);
    if (text.empty()) return;
    auto pos = text.size();
    for (int n = 0; pos && n < 30; ++n) {
        const auto line = text.rfind('\n', pos - 1);
        if (line == text.npos) { pos = 0; break; }
        pos = line;
    }
    const core::GameLineScope own;  // the game's lines are among them
    core::emit(core::Severity::Warning, "framework", "Previous session ended unexpectedly. Last log lines:\n" +
               std::string(text.substr(pos ? pos + 1 : 0)));
}
}  // namespace

PreviousSession::~PreviousSession() {
    if (!marker_.empty() && !platform::remove_file(marker_))
        core::emit(core::Severity::Warning, "framework", "Cannot clear the running session marker");
}

bool PreviousSession::begin(std::string_view folder, std::string_view version, std::string_view previous_log) {
    using namespace core::json;
    if (owner_.held() || !owner_.acquire(platform::join(folder, "jage-session.lock"))) return false;
    const auto path = platform::join(folder, "jage-session-running");
    std::string old;
    Value row;
    ParseError issue;
    if (platform::read_text(path, old) && parse(old, row, issue)) {
        const auto* pid = row.find("pid");
        const auto* started = row.find("start");
        const auto* build = row.find("version");
        if (pid && pid->type() == Type::Int && started && started->type() == Type::Int && build && build->type() == Type::String) {
            if (pid->as_int() > 0 && pid->as_int() <= UINT32_MAX && platform::process_alive(static_cast<std::uint32_t>(pid->as_int()))) {
                owner_.release();
                return false;
            }
            unexpected_ = pending_ = true;
            version_ = build->as_string();
            start_ = started->as_int();
            log_ = previous_log;
            previous_tail(previous_log);
        }
    }
    const auto data = write(Value(Object{{"pid", Value(static_cast<std::int64_t>(platform::current_process_id()))},
                                         {"version", Value(version)}, {"start", Value(platform::wall_ns())}}));
    const auto temp = platform::temp_sibling(path);
    if (!platform::write_text(temp, data) || !platform::replace_file(temp, path)) {
        core::emit(core::Severity::Warning, "framework", "Cannot write the running session marker");
        owner_.release();
        return false;
    }
    marker_ = path;
    return true;
}

ControllerInput controller_input() {
    using namespace platform;
    ControllerInput input;
    float x = 0, y = 0;
    frame_scroll(x, y);
    input.other = any_key_pressed() || x != 0 || y != 0 || !touches().empty();
    for (int b = 0; b < static_cast<int>(MouseButton::Count); ++b) input.other |= mouse_pressed(static_cast<MouseButton>(b));
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        const auto pad = gamepad_snapshot(i);
        if (!pad.connected) continue;
        input.connected |= 1u << i;
        bool used = false;
        for (int b = 0; b < static_cast<int>(GamepadButton::Count); ++b) used |= gamepad_pressed(i, static_cast<GamepadButton>(b));
        for (float axis : pad.axes) used |= std::abs(axis) > 0.4f;
        if (used && (input.used < 0 || active_gamepad() == i)) input.used = static_cast<int>(i);
    }
    return input;
}

void ControllerWatch::update(MenuStack& stack, ControllerInput input, bool paused, float dt) {
    const auto added = input.connected & ~connected_;
    const bool lost = (active_ & connected_ & ~input.connected) != 0;
    connected_ = input.connected;
    if (!enabled) {
        if (auto dismiss = dismiss_.lock()) *dismiss = true;
        remaining_ = -1;
        active_ = 0;
        initialized_ = false;
        return;
    }
    if (!initialized_) active_ = connected_ & (0u - connected_);
    if (lost) active_ = 0;
    if (added && (!active_ || lost || remaining_ >= 0 || !dismiss_.expired())) active_ = added & (0u - added);
    initialized_ = true;
    if (input.used >= 0 && input.used < 32) active_ = connected_ & (1u << input.used);
    if (input.other) active_ = 0;
    if (auto dismiss = dismiss_.lock()) {
        if (added) *dismiss = true;
        return;
    }
    if (added || input.other || (paused && !while_paused)) { remaining_ = -1; return; }
    if (lost) remaining_ = delay;
    if (remaining_ < 0) return;
    remaining_ -= std::max(dt, 0.0f);
    if (remaining_ > 0) return;
    remaining_ = -1;
    auto dismiss = std::make_shared<bool>(false);
    dismiss_ = dismiss;
    ScreenDesc prompt;
    prompt.id = "jage.reconnect";
    prompt.markup = "ui/menus/reconnect.xml";
    prompt.modal = prompt.overlay = prompt.pauses = true;
    prompt.default_focus = "continue";
    prompt.prepare = [dismiss](ui::Document& doc) {
        auto* button = doc.find("continue");
        if (!button) return false;
        button->on_click = [dismiss](ui::Element&) { *dismiss = true; };
        return true;
    };
    prompt.frame = [dismiss, &stack](ui::Document&, float) { if (*dismiss) stack.pop(); };
    stack.present(std::move(prompt));
}
}  // namespace jage::framework
