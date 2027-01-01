// Pure XInput 2 pen translation, compiled and tested on every host (manual 04, "Pen and tablet input").
#include "x11_pen_translate.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace jage::platform::x11 {
namespace {
constexpr double kDegree = 0.017453292519943295;

bool names(std::string_view name, std::string_view word) {
    return std::search(name.begin(), name.end(), word.begin(), word.end(), [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a - 'A' + 'a' : a) == b; }) != name.end();
}
bool ends(std::string_view name, std::string_view word) { return name.size() >= word.size() && names(name.substr(name.size() - word.size()), word); }

bool drop_end(std::string_view& name, std::string_view word) {
    if (!ends(name, word)) return false;
    name.remove_suffix(word.size());
    return true;
}

double share(double v, double min, double max) noexcept { return max > min && std::isfinite(v) ? std::clamp((v - min) / (max - min), 0.0, 1.0) : 0.0; }
}  // namespace

std::string tablet_name(std::string_view device) {
    std::string_view name = device;
    // the number a server under a compositor puts behind the kind, and the serial number of the pen in hexadecimal
    if (const std::size_t colon = name.rfind(':'); colon != std::string_view::npos && colon + 1 < name.size() && name.find_first_not_of("0123456789", colon + 1) == std::string_view::npos) name = name.substr(0, colon);
    if (const std::size_t serial = name.rfind(" (0"); serial != std::string_view::npos && name.ends_with(')')) name = name.substr(0, serial);
    while (drop_end(name, " stylus") || drop_end(name, " eraser") || drop_end(name, " pen")) {}
    return std::string(name.empty() ? device : name);
}

bool PenTranslator::add(int device, std::string_view name, std::span<const PenAxis> axes, std::uint32_t tablet) {
    if (knows(device)) return true;
    if (ends(name, "pad") || ends(name, "touch") || names(name, "-pad:") || names(name, "cursor") || names(name, "finger") || names(name, "touchpad")) return false;
    Pen pen;
    pen.device = device;
    pen.tablet = tablet;
    pen.eraser = names(name, "eraser");
    const bool labelled = std::any_of(axes.begin(), axes.end(), [](const PenAxis& a) { return !a.label.empty(); });
    const auto put = [&](Axis& to, std::string_view label, int place) {
        for (const PenAxis& a : axes) {
            if (!a.absolute || (labelled ? a.label != label : a.number != place)) continue;
            to = {a.number, a.min, a.max, a.value, 1};
            return;
        }
    };
    // a server that names no axis keeps the order the pen drivers agree on, and has all of them
    if (!labelled && axes.size() < 5) return false;
    put(pen.pressure, "Abs Pressure", 2);
    put(pen.tilt_x, "Abs Tilt X", 3);
    put(pen.tilt_y, "Abs Tilt Y", 4);
    put(pen.turn, "Abs Wheel", 5);
    if (pen.turn.number < 0) put(pen.turn, "Abs Rotary Z", 5);
    if (pen.pressure.number < 0) return false;
    // a tilt beyond 90 is no angle in degrees: its range is the 64 degrees a tablet sees
    for (Axis* a : {&pen.tilt_x, &pen.tilt_y})
        if (const double most = std::max(std::fabs(a->min), std::fabs(a->max)); most > 90) a->unit = 64 / most;
    pens_.push_back(pen);
    return true;
}

bool PenTranslator::knows(int device) const noexcept {
    return std::any_of(pens_.begin(), pens_.end(), [&](const Pen& p) { return p.device == device; });
}

Event PenTranslator::event(const Pen& pen, EventType type) {
    Event e;
    e.type = type;
    e.window = pen.window;
    e.touch = kPenContactBase + static_cast<std::uint32_t>(pen.device);
    e.pointer_kind = PointerKind::Pen;
    e.tablet = pen.tablet;
    e.x = pen.x;
    e.y = pen.y;
    e.mods = pen.mods;
    e.pressure = type == EventType::TouchBegan || type == EventType::TouchMoved ? static_cast<float>(share(pen.pressure.value, pen.pressure.min, pen.pressure.max)) : 0.0f;
    if (type == EventType::PenLeave) return e;
    const auto tilt = [](const Axis& a) { return a.number < 0 || !std::isfinite(a.value) ? 0.0f : static_cast<float>(std::clamp(a.value * a.unit / 90, -1.0, 1.0)); };
    e.tilt_x = tilt(pen.tilt_x);
    e.tilt_y = tilt(pen.tilt_y);
    if (pen.turn.number >= 0 && pen.turn.max > pen.turn.min && std::isfinite(pen.turn.value)) {
        const double round = pen.turn.value / (pen.turn.max - pen.turn.min + 1);  // the axis holds both ends of its steps once
        e.turn = static_cast<float>((round - std::floor(round)) * 360 * kDegree);
    }
    e.eraser = pen.eraser;
    e.barrel = pen.barrel;
    e.upper = pen.upper;
    return e;
}

void PenTranslator::gone(Pen& pen, std::vector<Event>& out) {
    if (std::exchange(pen.contact, false)) out.push_back(event(pen, EventType::TouchCancelled));
    if (std::exchange(pen.in_range, false)) out.push_back(event(pen, EventType::PenLeave));
    pen.barrel = pen.upper = false;
}

void PenTranslator::keep(std::span<const int> devices, std::vector<Event>& out) {
    std::erase_if(pens_, [&](Pen& pen) {
        if (std::find(devices.begin(), devices.end(), pen.device) != devices.end()) return false;
        gone(pen, out);
        return true;
    });
}

void PenTranslator::leave(std::vector<Event>& out) {
    for (Pen& pen : pens_) if (!pen.contact) gone(pen, out);
}

void PenTranslator::unmapped(WindowId window, std::vector<Event>& out) {
    for (Pen& pen : pens_) if (pen.window == window) gone(pen, out);
}

void PenTranslator::take(PenMessage message, const PenPacket& packet, WindowId window, std::vector<Event>& out) {
    const auto it = std::find_if(pens_.begin(), pens_.end(), [&](const Pen& p) { return p.device == packet.device; });
    if (it == pens_.end()) return;
    Pen& pen = *it;
    for (const PenValue& v : packet.values)
        for (Axis* a : {&pen.pressure, &pen.tilt_x, &pen.tilt_y, &pen.turn}) if (a->number == v.number) a->value = v.value;
    for (Pen& other : pens_) if (&other != &pen && !other.contact) gone(other, out);  // the pen was turned round
    // the lift got lost: the contact ends where it was
    if (message == PenMessage::Motion && !packet.tip && std::exchange(pen.contact, false)) out.push_back(event(pen, EventType::TouchEnded));
    pen.window = window;
    pen.x = packet.x;
    pen.y = packet.y;
    pen.mods = packet.mods;
    pen.in_range = true;
    const bool press = message == PenMessage::Press;
    if (message == PenMessage::Motion || packet.button > 3) { out.push_back(event(pen, pen.contact ? EventType::TouchMoved : EventType::PenHover)); return; }
    if (packet.button == 1) {
        if (press == pen.contact) return;
        pen.contact = press;
        out.push_back(event(pen, press ? EventType::TouchBegan : EventType::TouchEnded));
        return;
    }
    (packet.button == 3 ? pen.barrel : pen.upper) = press;
    out.push_back(event(pen, pen.contact ? EventType::TouchMoved : EventType::PenHover));
}

}  // namespace jage::platform::x11
