#pragma once
// Pure translation of Win32 WM_POINTER* touch and pen packets into platform::Event; no <windows.h> needed.
#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/platform/window.hpp"

namespace jage::platform::win32 {

// Win32 POINTER_INPUT_TYPE, POINTER_FLAGS, TOUCH_MASK_*, PEN_MASK_* and PEN_FLAG_* (WinUser.h); asserted in window_win32.cpp.
constexpr std::uint32_t kPointerTouch = 2u;
constexpr std::uint32_t kPointerPen = 3u;
constexpr std::uint32_t kPointerFlagInRange = 0x00000002u;
constexpr std::uint32_t kPointerFlagInContact = 0x00000004u;
constexpr std::uint32_t kPointerFlagCanceled = 0x00008000u;
constexpr std::uint32_t kTouchMaskContactArea = 0x00000001u;
constexpr std::uint32_t kTouchMaskPressure = 0x00000004u;
constexpr std::uint32_t kPenFlagBarrel = 0x00000001u;
constexpr std::uint32_t kPenFlagInverted = 0x00000002u;
constexpr std::uint32_t kPenFlagEraser = 0x00000004u;
constexpr std::uint32_t kPenMaskPressure = 0x00000001u;
constexpr std::uint32_t kPenMaskTurn = 0x00000002u;
constexpr std::uint32_t kPenMaskTiltX = 0x00000004u;
constexpr std::uint32_t kPenMaskTiltY = 0x00000008u;

// Win32 GetMessageExtraInfo() signature for pen/touch-synthesized legacy WM_MOUSE* messages.
[[nodiscard]] constexpr bool is_pen_or_touch_extra_info(std::uintptr_t extra) noexcept {
    return (extra & 0xFFFFFF00u) == 0xFF515700u;
}

enum class PointerMessage : std::uint8_t { Enter, Down, Update, Up, Leave, CaptureChanged };

struct TouchPacket {
    std::uint32_t pointer_id = 0;
    float client_x = 0.0f, client_y = 0.0f;  // client pixels
    std::uint32_t touch_mask = 0;
    std::uint32_t pressure = 0;              // 0 to 1024 when kTouchMaskPressure is set
    std::int32_t contact_left = 0, contact_top = 0, contact_right = 0, contact_bottom = 0;  // screen pixels
    Modifiers mods;
};

struct PenPacket {
    std::uint32_t pointer_id = 0;
    float client_x = 0.0f, client_y = 0.0f;  // client pixels
    std::uint32_t pointer_flags = 0;         // POINTER_FLAG_*
    std::uint32_t pen_flags = 0;             // PEN_FLAG_*
    std::uint32_t pen_mask = 0;              // PEN_MASK_*
    std::uint32_t pressure = 0;              // 0 to 1024 when kPenMaskPressure is set
    std::int32_t tilt_x = 0, tilt_y = 0;     // degrees -90 to +90 (+x right, +y down)
    Modifiers mods;
    std::uint32_t turn = 0;                  // degrees 0 to 359 when kPenMaskTurn is set
    std::uint32_t tablet = 0;                // a pen_tablet() of pen.hpp
};

// Tracks held touch fingers and active pen hover/contact across WM_POINTER* packets (oldest to newest).
class PointerTranslator {
public:
    static constexpr std::size_t kCapacity = 32;
    void translate_touch(PointerMessage msg, std::span<const TouchPacket> packets, float scale, WindowId window, std::vector<Event>& out);
    void translate_pen(PointerMessage msg, std::span<const PenPacket> packets, float scale, WindowId window, std::vector<Event>& out);
    // Cancels held touch or pen contact, or ends pen hover, on WM_POINTERCAPTURECHANGED.
    [[nodiscard]] bool capture_changed(std::uint32_t pointer_id, WindowId window, std::vector<Event>& out);
    [[nodiscard]] bool tracks(std::uint32_t pointer_id) const noexcept;
    // The window lost the focus: fingers and hovering pens are forgotten, a pen that is down goes on (a pointer in contact stays captured).
    void blur() noexcept;

private:
    struct Slot {
        std::uint32_t pointer_id = 0;
        bool used = false;
        bool pen = false;
        bool in_contact = false;
        float x = 0.0f, y = 0.0f;
        bool eraser = false;
        bool barrel = false;
        std::uint32_t tablet = 0;
    };
    Slot* find(std::uint32_t pointer_id) noexcept;
    Slot* allocate(std::uint32_t pointer_id, bool pen) noexcept;
    std::array<Slot, kCapacity> slots_{};
};

}  // namespace jage::platform::win32
