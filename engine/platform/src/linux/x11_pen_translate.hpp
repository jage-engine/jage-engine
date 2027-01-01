#pragma once
// Pure translation of a pen's XInput 2 device events into platform::Event; no X header or server needed.
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/window.hpp"

namespace jage::platform::x11 {

constexpr std::uint32_t kPenContactBase = 0x20000u;  // the contact id of a device, apart from fingers

// One valuator of a device as XIQueryDevice lists it; the label is empty where the server names none.
struct PenAxis { int number = 0; std::string label; double min = 0, max = 0, value = 0; bool absolute = false; };
enum class PenMessage : std::uint8_t { Motion, Press, Release };
struct PenValue { int number = 0; double value = 0; };
struct PenPacket {
    int device = 0, button = 0;      // button: of a press and a release, 1 the tip
    float x = 0, y = 0;              // window points
    std::span<const PenValue> values;  // only the axes that changed
    Modifiers mods;
    bool tip = true;                 // of a motion: button 1 is down, as the device has it
};

// The tablet's own name in a device's: "Wacom Intuos Pro M Pen stylus" and "... Pen eraser" are one tablet.
[[nodiscard]] std::string tablet_name(std::string_view device);

// Button 1 is the tip, 3 the side button that stands for the right mouse button, 2 the one for the middle: the system's own setting says which is which.
class PenTranslator {
public:
    // Takes the device when it is a pen or an eraser end: one with an absolute pressure axis that is no pad, finger or puck.
    bool add(int device, std::string_view name, std::span<const PenAxis> axes, std::uint32_t tablet = 0);
    // The devices that are there now: a pen that is none of them was pulled out, and its contact ends where it was.
    void keep(std::span<const int> devices, std::vector<Event>& out);
    [[nodiscard]] bool knows(int device) const noexcept;
    [[nodiscard]] bool any() const noexcept { return !pens_.empty(); }
    void take(PenMessage message, const PenPacket& packet, WindowId window, std::vector<Event>& out);
    // Something else moves the pointer, or it left the window: a pen that hovers is gone.
    void leave(std::vector<Event>& out);
    // The window is no longer on the screen, so the press's grab is over and no lift comes: a contact in it ends where it was.
    void unmapped(WindowId window, std::vector<Event>& out);

private:
    struct Axis { int number = -1; double min = 0, max = 1, value = 0, unit = 1; };
    struct Pen {
        int device = 0;
        bool eraser = false, in_range = false, contact = false, barrel = false, upper = false;
        Axis pressure, tilt_x, tilt_y, turn;
        WindowId window = 0;
        std::uint32_t tablet = 0;
        float x = 0, y = 0;
        Modifiers mods;
    };
    [[nodiscard]] static Event event(const Pen& pen, EventType type);
    static void gone(Pen& pen, std::vector<Event>& out);
    std::vector<Pen> pens_;
};

}  // namespace jage::platform::x11
