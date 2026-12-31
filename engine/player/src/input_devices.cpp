#include "input_devices.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <span>
#include <string_view>

#include "script_names.hpp"
#include "jage/core/docs.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/platform/backend.hpp"

namespace jage::player {
namespace {
namespace json = core::json;
namespace p = platform;
constexpr std::int64_t kMaxFrame = 1'000'000'000;
constexpr std::size_t kMaxSamples = 1'000'000;

bool fail(std::string& error, std::string_view message) {
    error = "input script: ";
    error += message;
    return false;
}

bool integer(const json::Value* value, std::int64_t low, std::int64_t high) {
    return value != nullptr && value->type() == json::Type::Int && value->as_int() >= low && value->as_int() <= high;
}

bool axis(const json::Value& value, float low, float& out) {
    if (value.type() != json::Type::Int && value.type() != json::Type::Double) return false;
    const double n = value.as_double();
    if (!std::isfinite(n) || n < static_cast<double>(low) || n > 1) return false;
    out = static_cast<float>(n);
    return true;
}

static_assert(std::size(kKeyNames) + 1 == static_cast<std::size_t>(p::Key::Count));
static_assert(std::size(kMouseButtonNames) == static_cast<std::size_t>(p::MouseButton::Count));
static_assert(std::size(kGamepadButtonNames) == static_cast<std::size_t>(p::GamepadButton::Count));

std::string choices(std::string_view given, std::span<const std::string_view> names) {
    std::vector<std::pair<std::size_t, std::string_view>> ranked;
    for (const auto name : names) ranked.emplace_back(core::edit_distance(given.substr(0, 64), name), name);
    std::sort(ranked.begin(), ranked.end());
    std::string result = ". Closest names:";
    for (std::size_t i = 0; i < std::min<std::size_t>(3, ranked.size()); ++i) {
        result += " ";
        result += ranked[i].second;
    }
    return result + ". See input-names.md";
}

p::Key key_named(std::string_view name, KeyScript::Label label) {
    const bool layout = name.starts_with("layout:");
    if (layout) name.remove_prefix(7);
    if (name.empty()) return p::Key::Unknown;
    if (!layout) {
        const auto it = std::find(std::begin(kKeyNames), std::end(kKeyNames), name);
        if (it != std::end(kKeyNames)) return static_cast<p::Key>(1 + (it - std::begin(kKeyNames)));
    }
    for (std::uint32_t k = 1; k < static_cast<std::uint32_t>(p::Key::Count); ++k) {
        const auto key = static_cast<p::Key>(k);
        if ((layout ? label(key) : p::backend::english_key_label(key)) == name) return key;
    }
    return p::Key::Unknown;
}
}  // namespace

void input_names_doc(std::string& out) {
    out += "# Input script names\n\nUse these names with `jage play --input` (manual 26).\n";
    const auto list = [&](std::string_view title, std::span<const std::string_view> names) {
        out += "\n## ";
        out += title;
        out += "\n\n";
        for (const auto name : names) { out += "`"; out += name; out += "` "; }
        out.back() = '\n';
    };
    list("Key for key, down, up and system-key", kKeyNames);
    list("MouseButton for the button of a click", kMouseButtonNames);
    list("GamepadButton for gamepad buttons", kGamepadButtonNames);
}

bool script_mouse_button(const json::Value& row, p::MouseButton& button, std::string& error) {
    button = row.find("right-click") != nullptr ? p::MouseButton::Right : p::MouseButton::Left;
    const auto* field = row.find("button");
    if (field == nullptr) return true;
    if (row.find("click") == nullptr || field->type() != json::Type::String) return fail(error, "button takes a name beside click");
    const auto it = std::find(std::begin(kMouseButtonNames), std::end(kMouseButtonNames), field->as_string());
    if (it == std::end(kMouseButtonNames)) return fail(error, "unknown mouse button " + field->as_string() + choices(field->as_string(), kMouseButtonNames));
    button = static_cast<p::MouseButton>(it - std::begin(kMouseButtonNames));
    return true;
}

bool KeyScript::recognizes(const json::Value& value) {
    for (const char* key : {"key", "down", "up", "system-key"}) if (value.find(key) != nullptr) return true;
    return false;
}

bool KeyScript::append(const json::Value& value, std::string& error, Label label) {
    const json::Value* frame = value.find("frame");
    if (!integer(frame, 1, kMaxFrame)) return fail(error, "key frame must be an integer from 1 to 1000000000");
    std::string_view kind;
    const json::Value* name = nullptr;
    for (const char* key : {"key", "down", "up", "system-key"}) {
        if (const json::Value* v = value.find(key)) {
            if (name != nullptr) return fail(error, "one key operation per row");
            name = v;
            kind = key;
        }
    }
    if (name == nullptr || name->type() != json::Type::String) return fail(error, "a key operation needs a name");
    for (const auto& field : value.as_object())
        if (field.first != "frame" && field.first != kind) return fail(error, "a key row cannot contain other operations or fields");
    Step step;
    step.frame = static_cast<std::uint64_t>(frame->as_int());
    step.key = key_named(name->as_string(), label);
    if (step.key == p::Key::Unknown) return fail(error, "unknown key name " + name->as_string() + choices(name->as_string(), kKeyNames));
    step.down = kind != "up";
    step.system = kind == "system-key";
    const bool pulse = kind == "key" || step.system;
    if ((pulse && step.frame == static_cast<std::uint64_t>(kMaxFrame)) || steps_.size() + ups_.size() > kMaxSamples - 2)
        return fail(error, "key steps exceed the script limits");
    steps_.push_back(step);
    if (pulse) {
        ++step.frame;
        step.down = false;
        ups_.push_back(step);
    }
    return true;
}

void KeyScript::finish() {
    const auto by_frame = [](const Step& a, const Step& b) { return a.frame < b.frame; };
    std::stable_sort(steps_.begin(), steps_.end(), by_frame);
    std::stable_sort(ups_.begin(), ups_.end(), by_frame);
}

void KeyScript::inject(const Step& step, p::WindowId window) {
    if (!step.system) { p::inject_key(window, step.key, step.down); return; }
    p::Event event;
    event.type = step.down ? p::EventType::KeyDown : p::EventType::KeyUp;
    event.window = window;
    event.key = step.key;
    p::backend::queue_event(event);
}

std::uint64_t KeyScript::apply(std::uint64_t frame, p::WindowId window) {
    release(frame, window);
    std::uint64_t count = 0;
    while (next_ < steps_.size() && steps_[next_].frame <= frame) {
        apply_next(window);
        ++count;
    }
    return count;
}

void KeyScript::take(const Step& step, p::WindowId window) {
    inject(step, window);
    (step.system ? system_held_ : held_)[static_cast<std::size_t>(step.key)] = step.down;
}

void KeyScript::release(std::uint64_t frame, p::WindowId window) {
    while (next_up_ < ups_.size() && ups_[next_up_].frame <= frame) take(ups_[next_up_++], window);
}

void KeyScript::apply_next(p::WindowId window) {
    if (next_ < steps_.size()) take(steps_[next_++], window);
}

void KeyScript::cancel(p::WindowId window) {
    for (std::size_t k = 1; k < held_.size(); ++k) {
        if (held_[k]) p::inject_key(window, static_cast<p::Key>(k), false);
        if (system_held_[k]) inject(Step{0, static_cast<p::Key>(k), false, true}, window);
    }
    held_.fill(false);
    system_held_.fill(false);
    steps_.clear();
    ups_.clear();
    next_ = 0;
    next_up_ = 0;
}

bool GamepadScript::append(const json::Value& value, std::string& error) {
    const json::Value* frame = value.find("frame");
    const json::Value* data = value.find("gamepad");
    if (!integer(frame, 1, kMaxFrame)) return fail(error, "gamepad frame must be an integer from 1 to 1000000000");
    if (data == nullptr || data->type() != json::Type::Object) return fail(error, "gamepad needs an object");
    for (const auto& field : value.as_object())
        if (field.first != "frame" && field.first != "gamepad") return fail(error, "a gamepad row cannot contain other operations or fields");
    const json::Value* id = data->find("id");
    const json::Value* frames = data->find("frames");
    if (!integer(id, 0, p::kMaxGamepads - 1)) return fail(error, "gamepad id must be an integer from 0 to 7");
    if (!integer(frames, 1, 36000)) return fail(error, "gamepad frames must be an integer from 1 to 36000");
    Step step;
    step.frame = static_cast<std::uint64_t>(frame->as_int());
    step.id = static_cast<std::uint32_t>(id->as_int());
    step.state.connected = true;
    const auto end = step.frame + static_cast<std::uint64_t>(frames->as_int());
    if (end > static_cast<std::uint64_t>(kMaxFrame) || steps_.size() > kMaxSamples - 2) return fail(error, "gamepad steps exceed the script limits");
    constexpr auto& buttons = kGamepadButtonNames;
    for (const auto& [name, field] : data->as_object()) {
        if (name == "id" || name == "frames") continue;
        if (name == "buttons") {
            if (field.type() != json::Type::Array) return fail(error, "gamepad buttons must be an array of names");
            for (const json::Value& button : field.as_array()) {
                if (button.type() != json::Type::String) return fail(error, "gamepad button must be a name");
                const auto found = std::find(std::begin(buttons), std::end(buttons), button.as_string());
                if (found == std::end(buttons)) return fail(error, "unknown gamepad button " + button.as_string() + choices(button.as_string(), buttons));
                step.state.buttons[static_cast<std::size_t>(found - std::begin(buttons))] = true;
            }
        } else if (name == "left-stick" || name == "right-stick") {
            const auto first = static_cast<int>(name == "left-stick" ? p::GamepadAxis::LeftX : p::GamepadAxis::RightX);
            if (field.type() != json::Type::Array || field.as_array().size() != 2 ||
                !axis(field.as_array()[0], -1, step.state.axes[first]) || !axis(field.as_array()[1], -1, step.state.axes[first + 1]))
                return fail(error, "gamepad stick needs two values from -1 to 1");
        } else if (name == "left-trigger" || name == "right-trigger") {
            const auto index = static_cast<int>(name == "left-trigger" ? p::GamepadAxis::LeftTrigger : p::GamepadAxis::RightTrigger);
            if (!axis(field, 0, step.state.axes[index])) return fail(error, "gamepad trigger must be from 0 to 1");
        } else if (name == "class") {
            p::DeviceClass cls = p::DeviceClass::None;
            if (field.type() != json::Type::String || !p::device_class_named(field.as_string(), cls) ||
                cls < p::DeviceClass::GamepadGeneric || cls > p::DeviceClass::PlatformOwn)
                return fail(error, "unknown gamepad class " + (field.type() == json::Type::String ? field.as_string() : std::string()));
            if (pads_[step.id].device_class != p::DeviceClass::None && pads_[step.id].device_class != cls)
                return fail(error, "gamepad id " + std::to_string(step.id) + " names more than one class");
            pads_[step.id].device_class = cls;
        } else return fail(error, "unknown gamepad field " + name);
    }
    pads_[step.id].used = true;
    steps_.push_back(step);
    step.frame = end;
    step.state = p::GamepadState{};
    step.state.connected = true;
    step.automatic = true;
    steps_.push_back(step);
    return true;
}

bool GamepadScript::finish(std::string& error) {
    std::stable_sort(steps_.begin(), steps_.end(), [](const Step& a, const Step& b) {
        return a.frame != b.frame ? a.frame < b.frame : a.automatic && !b.automatic;
    });
    std::array<bool, p::kMaxGamepads> active{};
    for (const Step& step : steps_) {
        if (!step.automatic && active[step.id]) return fail(error, "overlapping gamepad states for id " + std::to_string(step.id) + " at frame " + std::to_string(step.frame));
        active[step.id] = !step.automatic;
    }
    return true;
}

bool GamepadScript::start(std::string& error) {
    for (Pad& pad : pads_) {
        if (!pad.used) continue;
        const p::DeviceClass cls = pad.device_class != p::DeviceClass::None ? pad.device_class : p::DeviceClass::GamepadGeneric;
        pad.slot = p::add_virtual_gamepad(cls);
        if (pad.slot == p::kNoGamepad) { cancel(); return fail(error, "no free slot for a scripted gamepad"); }
    }
    return true;
}

std::uint64_t GamepadScript::apply(std::uint64_t frame) {
    std::uint64_t count = 0;
    while (next_ < steps_.size() && steps_[next_].frame <= frame) {
        const Step& step = steps_[next_++];
        (void)p::inject_gamepad_state(pads_[step.id].slot, step.state);
        if (!step.automatic) ++count;
    }
    return count;
}

void GamepadScript::cancel() {
    for (Pad& pad : pads_) {
        if (pad.slot != p::kNoGamepad) p::remove_virtual_gamepad(pad.slot);
        pad = Pad{};
    }
    steps_.clear();
    next_ = 0;
}

}  // namespace jage::player

JAGE_DOCS_SECTION("input-names.md", &jage::player::input_names_doc);
