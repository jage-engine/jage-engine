#include "input_contacts.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace jage::player {

bool ContactScript::recognizes(const core::json::Value& value) {
    for (const char* key : {"press", "drag", "release", "cancel", "multi-touch", "mouse-press", "mouse-move", "mouse-drag", "mouse-release"}) if (value.find(key) != nullptr) return true;
    return false;
}

bool ContactScript::append(const core::json::Value& value, std::uint32_t hz, std::string& error) {
    const core::json::Value* frame = value.find("frame");
    if (frame == nullptr || frame->type() != core::json::Type::Int || frame->as_int() < 1 || frame->as_int() > kMaxFrame)
        return fail(error, "frame must be an integer from 1 to 1000000000");
    return operation(value, static_cast<std::uint64_t>(frame->as_int()), hz, true, error);
}

bool ContactScript::finish(std::string& error) {
    std::stable_sort(steps_.begin(), steps_.end(), [](const Step& a, const Step& b) { return a.frame < b.frame; });
    struct Held { bool used = false; std::uint32_t id = 0; float x = 0, y = 0; };
    std::array<Held, platform::kMaxTouches> held{};
    auto buttons = buttons_;
    float x = 0, y = 0;
    for (const Step& s : steps_) {
        if (s.button != platform::MouseButton::Count) {
            bool& down = buttons[static_cast<std::size_t>(s.button)];
            if (s.phase == platform::TouchPhase::Began) {
                if (down) return fail(error, "mouse-press repeats a held button");
                down = true;
            } else if (!down) return fail(error, "mouse movement or release needs a pressed button");
            if (s.check_from && (s.x != x || s.y != y)) return fail(error, "mouse-drag from differs from the pointer position");
            if (s.phase == platform::TouchPhase::Ended) down = false;
            x = s.x;
            y = s.y;
            continue;
        }
        Held* at = nullptr;
        for (Held& h : held) if (h.used && h.id == s.id) { at = &h; break; }
        if (s.phase == platform::TouchPhase::Began) {
            if (at != nullptr) return fail(error, "press repeats an active id");
            for (Held& h : held) if (!h.used) { at = &h; break; }
            if (at == nullptr) return fail(error, "more than ten contacts held");
            *at = Held{true, s.id, s.x, s.y};
        } else {
            if (at == nullptr) return fail(error, "drag, release or cancel needs a pressed id");
            if (s.check_from && (s.x != at->x || s.y != at->y)) return fail(error, "drag from differs from the held position");
            at->x = s.x;
            at->y = s.y;
            if (s.phase == platform::TouchPhase::Ended || s.phase == platform::TouchPhase::Cancelled) at->used = false;
        }
    }
    return true;
}

void ContactScript::mouse(platform::WindowId window, bool native, platform::EventType type, platform::MouseButton button) {
    if (native && !platform::cursor_captured(window) && platform::post_native_pointer(window, type, button, mouse_x_, mouse_y_)) return;
    if (type == platform::EventType::MouseMove) platform::inject_mouse_move(window, mouse_x_, mouse_y_);
    else platform::inject_mouse_button(window, button, type == platform::EventType::MouseDown);
}

std::uint64_t ContactScript::apply(std::uint64_t frame, platform::WindowId window, bool native) {
    std::uint64_t count = 0;
    while (next_ < steps_.size() && steps_[next_].frame <= frame) {
        const Step& s = steps_[next_++];
        if (s.button != platform::MouseButton::Count) {
            mouse_x_ = s.x;
            mouse_y_ = s.y;
            mouse(window, native, platform::EventType::MouseMove, s.button);
            if (s.phase != platform::TouchPhase::Moved) {
                const bool down = s.phase == platform::TouchPhase::Began;
                buttons_[static_cast<std::size_t>(s.button)] = down;
                mouse(window, native, down ? platform::EventType::MouseDown : platform::EventType::MouseUp, s.button);
            }
        } else if (s.pen) {
            platform::PenInput pen;
            pen.phase = s.phase;
            pen.id = s.id;
            pen.x = s.x;
            pen.y = s.y;
            pen.pressure = s.pressure;
            pen.radius = s.radius;
            pen.tilt_x = s.tilt_x;
            pen.tilt_y = s.tilt_y;
            pen.eraser = s.eraser;
            pen.barrel = s.barrel;
            pen.in_range = s.phase != platform::TouchPhase::Cancelled;
            platform::inject_pen(window, pen);
        } else {
            platform::inject_touch(window, s.phase, s.id, s.x, s.y, s.pressure, s.radius);
        }
        ++count;
    }
    return count;
}

void ContactScript::cancel(platform::WindowId window, bool native) {
    for (std::size_t i = 0; i < buttons_.size(); ++i)
        if (buttons_[i]) mouse(window, native, platform::EventType::MouseUp, static_cast<platform::MouseButton>(i));
    buttons_.fill(false);
    for (const platform::TouchPoint& touch : platform::touches()) {
        if (touch.window != window) continue;
        for (std::size_t i = next_; i > 0; --i) {
            const Step& s = steps_[i - 1];
            if (s.button != platform::MouseButton::Count || s.id != touch.id) continue;
            if (s.phase == platform::TouchPhase::Began || s.phase == platform::TouchPhase::Moved) {
                if (s.pen) {
                    platform::PenInput pen;
                    pen.phase = platform::TouchPhase::Cancelled;
                    pen.id = touch.id;
                    pen.x = touch.x;
                    pen.y = touch.y;
                    pen.pressure = 0.0f;
                    pen.radius = 0.0f;
                    pen.eraser = s.eraser;
                    pen.in_range = false;
                    platform::inject_pen(window, pen);
                } else {
                    platform::inject_touch(window, platform::TouchPhase::Cancelled, touch.id, touch.x, touch.y, 0.0f, 0.0f);
                }
            }
            break;
        }
    }
    steps_.clear();
    next_ = 0;
}

bool ContactScript::fail(std::string& error, const char* text) { error = std::string("input contacts: ") + text; return false; }

bool ContactScript::position(const core::json::Value* value, float& x, float& y) {
    if (value == nullptr || value->type() != core::json::Type::Array || value->as_array().size() != 2) return false;
    float* out[] = {&x, &y};
    for (std::size_t i = 0; i < 2; ++i) {
        const core::json::Value& v = value->as_array()[i];
        if (v.type() != core::json::Type::Int && v.type() != core::json::Type::Double) return false;
        const double n = v.as_double();
        if (!std::isfinite(n) || std::abs(n) > 1'000'000.0) return false;
        *out[i] = static_cast<float>(n);
    }
    return true;
}

bool ContactScript::operation(const core::json::Value& value, std::uint64_t frame, std::uint32_t hz, bool group, std::string& error) {
    if (value.type() != core::json::Type::Object) return fail(error, "a contact operation must be an object");
    const core::json::Value* data = nullptr;
    std::string_view kind;
    for (const char* key : {"press", "drag", "release", "cancel", "multi-touch", "mouse-press", "mouse-move", "mouse-drag", "mouse-release"}) {
        if (const core::json::Value* v = value.find(key)) {
            if (data != nullptr) return fail(error, "one contact operation per step");
            kind = key;
            data = v;
        }
    }
    if (data == nullptr) return fail(error, "missing contact operation");
    for (const auto& field : value.as_object())
        if (field.first != kind && !(group && field.first == "frame")) return fail(error, "a contact row cannot contain other operations or fields");
    if (kind == "multi-touch") {
        if (!group || data->type() != core::json::Type::Array || data->as_array().empty() || data->as_array().size() > platform::kMaxTouches)
            return fail(error, "multi-touch needs one to ten contact operations");
        for (const core::json::Value& v : data->as_array()) if (!operation(v, frame, hz, false, error)) return false;
        return true;
    }
    if (data->type() != core::json::Type::Object) return fail(error, "a contact needs id and coordinates");
    Step s;
    s.frame = frame;
    if (kind.starts_with("mouse-")) {
        if (!group) return fail(error, "multi-touch cannot hold a mouse operation");
        kind.remove_prefix(6);
        const auto* button = data->find("button");
        if (!button || button->type() != core::json::Type::String) return fail(error, "a mouse step needs a button name");
        const std::string_view name = button->as_string();
        if (name == "left") s.button = platform::MouseButton::Left;
        else if (name == "right") s.button = platform::MouseButton::Right;
        else if (name == "middle") s.button = platform::MouseButton::Middle;
        else if (name == "button4") s.button = platform::MouseButton::Button4;
        else if (name == "button5") s.button = platform::MouseButton::Button5;
        else return fail(error, "button must be left, right, middle, button4 or button5");
        for (const auto& [key, unused] : data->as_object())
            if (key != "button" && (kind == "drag" ? key != "from" && key != "to" && key != "frames" && key != "duration" : key != "position"))
                return fail(error, "unexpected mouse step field");
    } else {
        const core::json::Value* id = data->find("id");
        if (id == nullptr || id->type() != core::json::Type::Int || id->as_int() < 0 || id->as_int() > std::numeric_limits<std::uint32_t>::max())
            return fail(error, "id must be an unsigned 32-bit integer");
        s.id = static_cast<std::uint32_t>(id->as_int());
    }
    const auto read_number = [](const core::json::Value& v, float lo, float hi, float& out) -> bool {
        if (v.type() != core::json::Type::Int && v.type() != core::json::Type::Double) return false;
        const double n = v.as_double();
        if (!std::isfinite(n) || n < static_cast<double>(lo) || n > static_cast<double>(hi)) return false;
        out = static_cast<float>(n);
        return true;
    };
    const auto read_range = [&](const core::json::Value* v, bool allow_pair, float lo, float hi, float& a, float& b) -> bool {
        if (v == nullptr) return true;
        if (read_number(*v, lo, hi, a)) { b = a; return true; }
        if (allow_pair && v->type() == core::json::Type::Array && v->as_array().size() == 2)
            return read_number(v->as_array()[0], lo, hi, a) && read_number(v->as_array()[1], lo, hi, b);
        return false;
    };
    if (const core::json::Value* v = data->find("pen")) {
        if (v->type() != core::json::Type::Bool) return fail(error, "pen must be a boolean");
        s.pen = v->as_bool();
    }
    if (const core::json::Value* v = data->find("eraser")) {
        if (v->type() != core::json::Type::Bool) return fail(error, "eraser must be a boolean");
        s.eraser = v->as_bool();
    }
    if (const core::json::Value* v = data->find("barrel")) {
        if (v->type() != core::json::Type::Bool) return fail(error, "barrel must be a boolean");
        s.barrel = v->as_bool();
    }
    if (const core::json::Value* v = data->find("tilt")) {
        if (v->type() != core::json::Type::Array || v->as_array().size() != 2 ||
            !read_number(v->as_array()[0], -1.0f, 1.0f, s.tilt_x) || !read_number(v->as_array()[1], -1.0f, 1.0f, s.tilt_y))
            return fail(error, "tilt must contain two numbers from -1 to 1");
    }
    if (!s.pen && (s.eraser || s.barrel || data->find("tilt") != nullptr))
        return fail(error, "eraser, barrel and tilt require pen: true");
    const bool is_drag = kind == "drag";
    float pressure_from = (kind == "release" || kind == "cancel") ? 0.0f : 1.0f;
    float pressure_to = pressure_from;
    if (!read_range(data->find("pressure"), is_drag, 0.0f, 1.0f, pressure_from, pressure_to))
        return fail(error, "pressure must be a number from 0 to 1");
    float radius_from = 0.0f, radius_to = 0.0f;
    if (!read_range(data->find("radius"), is_drag, 0.0f, 10000.0f, radius_from, radius_to))
        return fail(error, "radius must be a non-negative number");
    s.pressure = pressure_from;
    s.radius = radius_from;
    if (!is_drag) {
        if (!position(data->find("position"), s.x, s.y)) return fail(error, "position must contain two finite coordinates");
        s.phase = kind == "move" ? platform::TouchPhase::Moved : kind == "press" ? platform::TouchPhase::Began : kind == "release" ? platform::TouchPhase::Ended : platform::TouchPhase::Cancelled;
        if (steps_.size() == kMaxSteps) return fail(error, "more than 1000000 contact samples");
        steps_.push_back(s);
        return true;
    }
    float to_x = 0, to_y = 0;
    if (!position(data->find("from"), s.x, s.y) || !position(data->find("to"), to_x, to_y)) return fail(error, "drag needs finite from and to coordinates");
    const core::json::Value* frames = data->find("frames");
    const core::json::Value* duration = data->find("duration");
    if ((frames == nullptr) == (duration == nullptr)) return fail(error, "drag needs frames or duration in seconds");
    std::uint64_t span = 0;
    if (frames != nullptr) {
        if (frames->type() != core::json::Type::Int || frames->as_int() < 1 || frames->as_int() > 36000)
            return fail(error, "drag frames must be an integer from 1 to 36000");
        span = static_cast<std::uint64_t>(frames->as_int());
    } else {
        if (hz == 0 || (duration->type() != core::json::Type::Int && duration->type() != core::json::Type::Double))
            return fail(error, "drag duration requires fixed-hz and numeric seconds");
        const double ticks = std::ceil(duration->as_double() * static_cast<double>(hz));
        if (!std::isfinite(ticks) || ticks < 1 || ticks > 36000) return fail(error, "drag duration must span 1 to 36000 frames");
        span = static_cast<std::uint64_t>(ticks);
    }
    if (frame + span > static_cast<std::uint64_t>(kMaxFrame) || span + 1 > kMaxSteps - steps_.size())
        return fail(error, "drag exceeds the script limits");
    s.phase = platform::TouchPhase::Moved;
    for (std::uint64_t i = 0; i <= span; ++i) {
        Step move = s;
        move.frame += i;
        move.check_from = i == 0;
        const float t = static_cast<float>(i) / static_cast<float>(span);
        move.x = i == span ? to_x : s.x + (to_x - s.x) * t;
        move.y = i == span ? to_y : s.y + (to_y - s.y) * t;
        move.pressure = i == span ? pressure_to : pressure_from + (pressure_to - pressure_from) * t;
        move.radius = i == span ? radius_to : radius_from + (radius_to - radius_from) * t;
        steps_.push_back(move);
    }
    return true;
}

}  // namespace jage::player
