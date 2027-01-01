#include "settings_internal.hpp"

#include <algorithm>
#include <charconv>
#include "jage/platform/application.hpp"

namespace jage::framework::settings_detail {
namespace {
using namespace jage::core::json;
constexpr auto preference = "settings/controls.bindings";

bool one_of(std::string_view name, std::string_view words) {
    if (name.empty() || name.contains(' ')) return false;
    return words.contains(" " + std::string(name) + " ");
}

bool overrides(Value& root) {
    const auto text = jage::platform::preference(preference);
    if (!text) {
        root = Object{{"format", "jage-input-overrides"}, {"version", 1}, {"maps", Array{}}};
        return true;
    }
    ParseError error;
    if (!parse(*text, root, error)) return false;
    const auto* format = root.find("format");
    const auto* version = root.find("version");
    const auto* maps = root.find("maps");
    return format && format->as_string() == "jage-input-overrides" && version && version->as_int() == 1 &&
           maps && maps->type() == Type::Array;
}

Value* named(Array& items, const std::string& name, const char* field, bool create) {
    for (auto& item : items)
        if (const auto* n = item.find("name"); n && n->as_string() == name) return &item;
    return create ? &items.emplace_back(Object{{"name", name}, {field, Array{}}}) : nullptr;
}

bool slot(const Value& item, int index) {
    const auto* i = item.find("index");
    return i && i->type() == Type::Int && i->as_int() == index;
}

void prune(Array& items, const Value* child, const Array& children) {
    if (children.empty()) std::erase_if(items, [child](const Value& v) { return &v == child; });
}
}  // namespace

bool control(std::string_view device, std::string_view path) {
    const std::string prefix = "<" + std::string(device) + ">/";
    if (!path.starts_with(prefix)) return false;
    const auto name = path.substr(prefix.size());
    if (device == "Keyboard") {
        if (name.size() == 1) return std::string_view("abcdefghijklmnopqrstuvwxyz0123456789").contains(name);
        if (name.starts_with("numpad") && name.size() == 7 && name.back() >= '0' && name.back() <= '9') return true;
        if (name.starts_with('f') && name.size() > 1 && name[1] != '0') {
            int n = 0;
            const auto* end = name.data() + name.size();
            const auto r = std::from_chars(name.data() + 1, end, n);
            return r.ec == std::errc{} && r.ptr == end && n >= 1 && n <= 20;
        }
        return one_of(name, " space quote comma minus period slash semicolon equals leftBracket backslash rightBracket backquote "
                            "escape enter tab backspace insert delete rightArrow leftArrow downArrow upArrow pageUp pageDown home end "
                            "capsLock scrollLock numLock printScreen pause numpadPeriod numpadDivide numpadMultiply numpadMinus numpadPlus "
                            "numpadEnter numpadEquals leftShift leftCtrl leftAlt leftMeta rightShift rightCtrl rightAlt rightMeta contextMenu "
                            "leftCommand leftWindows leftApple rightCommand rightWindows rightApple altGr ");
    }
    if (device == "Mouse") return one_of(name, " leftButton rightButton middleButton backButton forwardButton delta/x delta/y scroll/x scroll/y ");
    if (device == "Pen") return one_of(name, " tip eraser barrel upper inRange pressure delta/x delta/y tilt/x tilt/y ");
    if (device != "Gamepad") return false;
    if (name.starts_with("leftStick/") || name.starts_with("rightStick/"))
        return one_of(name.substr(name.find('/') + 1), " x y up down left right ");
    return one_of(name, " buttonSouth buttonEast buttonWest buttonNorth leftShoulder rightShoulder select start guide "
                        "leftStickPress rightStickPress dpad/up dpad/right dpad/down dpad/left leftTrigger rightTrigger ");
}

std::optional<std::string> binding(const SettingDesc& d) {
    Value root;
    if (!overrides(root)) return std::string{};
    auto* map = named(root.find("maps")->as_array(), d.map, "actions", false);
    auto* actions = map ? map->find("actions") : nullptr;
    if (!actions || actions->type() != Type::Array) return {};
    auto* action = named(actions->as_array(), d.action, "bindings", false);
    auto* entries = action ? action->find("bindings") : nullptr;
    if (!entries || entries->type() != Type::Array) return {};
    for (const auto& entry : entries->as_array()) {
        if (!slot(entry, d.slot)) continue;
        const auto* now = entry.find("now");
        const auto* path = now ? now->find("path") : nullptr;
        return path ? path->as_string() : std::string{};
    }
    return {};
}

bool store_binding(const Setting& r) {
    const auto& d = r.desc;
    Value root;
    if (!overrides(root)) return false;
    auto& maps = root.find("maps")->as_array();
    auto* map = named(maps, d.map, "actions", true);
    auto* actions = map->find("actions");
    if (!actions || actions->type() != Type::Array) return false;
    auto* action = named(actions->as_array(), d.action, "bindings", true);
    auto* bindings = action->find("bindings");
    if (!bindings || bindings->type() != Type::Array) return false;
    auto& entries = bindings->as_array();
    std::erase_if(entries, [&](const Value& v) { return slot(v, d.slot); });
    const auto& value = d.apply == Apply::OnConfirm ? r.applied : r.value;
    if (value != d.initial) {
        entries.emplace_back(Object{{"index", d.slot}, {"was", Object{{"path", setting_text(d, d.initial)}}},
                                    {"now", Object{{"path", setting_text(d, value)}}}});
    }
    prune(actions->as_array(), action, entries);
    prune(maps, map, actions->as_array());
    if (maps.empty()) jage::platform::delete_preference(preference);
    else jage::platform::set_preference(preference, write_line(root));
    return true;
}
}  // namespace jage::framework::settings_detail
