// Windows joysticks: the multimedia joystick list without the devices the gamepad backends claim (manual 04, "Joysticks").
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <cstdint>
#include <span>

#include "../common/joystick_translate.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/window.hpp"
#include "win32_hid_internal.hpp"
#include "win32_joysticks.hpp"

namespace jage::platform {
namespace {

static_assert(JOY_POVCENTERED >= joystick::kWin32PovTurn);

constexpr UINT kListed = 16;  // the multimedia list's ids
constexpr std::size_t kMaxPads = 32;

struct Joysticks {
    bool changed = true;
    joystick::Slots slots;
    JOYCAPSW caps[kMaxJoysticks] = {};
};

Joysticks& joysticks() noexcept {
    static Joysticks j;
    return j;
}

bool read(UINT id, JOYINFOEX& info) noexcept {
    info = JOYINFOEX{};
    info.dwSize = sizeof info;
    info.dwFlags = JOY_RETURNALL | JOY_RETURNPOVCTS;
    return ::joyGetPosEx(id, &info) == JOYERR_NOERROR;
}

void rescan(Joysticks& j) {
    joystick::UsbId pads[kMaxPads];
    const std::size_t pad_count = win32_gamepad_ids(pads);
    bool present[kMaxJoysticks] = {};
    const UINT listed = std::min(::joyGetNumDevs(), kListed);
    for (UINT id = 0; id < listed; ++id) {
        JOYCAPSW caps{};
        JOYINFOEX info;
        if (::joyGetDevCapsW(id, &caps, sizeof caps) != JOYERR_NOERROR || !read(id, info)) continue;
        if (!joystick::win32_is_joystick(joystick::UsbId{caps.wMid, caps.wPid}, std::span<const joystick::UsbId>(pads, pad_count))) continue;
        const std::uint32_t slot = j.slots.take(id);
        if (slot == kNoJoystick) continue;
        j.caps[slot] = caps;
        present[slot] = true;
    }
    for (std::uint32_t slot = 0; slot < kMaxJoysticks; ++slot) {
        if (!j.slots.occupied[slot] || present[slot]) continue;
        (void)j.slots.release(j.slots.keys[slot]);
        backend::set_joystick(slot, JoystickState{});
    }
}

joystick::Win32Axis axis(DWORD value, UINT minimum, UINT maximum, bool has) noexcept {
    return joystick::Win32Axis{value, minimum, maximum, has};
}

}  // namespace

void win32_joysticks_changed() noexcept { joysticks().changed = true; }

void win32_poll_joysticks() {
    Joysticks& j = joysticks();
    if (j.changed) {
        j.changed = false;
        rescan(j);
    }
    for (std::uint32_t slot = 0; slot < kMaxJoysticks; ++slot) {
        if (!j.slots.occupied[slot]) continue;
        JOYINFOEX info;
        if (!read(static_cast<UINT>(j.slots.keys[slot]), info)) continue;  // its last state stays until the device list changes
        const JOYCAPSW& caps = j.caps[slot];
        joystick::Win32Sample sample;
        sample.x = axis(info.dwXpos, caps.wXmin, caps.wXmax, true);
        sample.y = axis(info.dwYpos, caps.wYmin, caps.wYmax, true);
        sample.z = axis(info.dwZpos, caps.wZmin, caps.wZmax, (caps.wCaps & JOYCAPS_HASZ) != 0);
        sample.r = axis(info.dwRpos, caps.wRmin, caps.wRmax, (caps.wCaps & JOYCAPS_HASR) != 0);
        sample.buttons = info.dwButtons;
        sample.pov = info.dwPOV;
        sample.has_pov = (caps.wCaps & JOYCAPS_HASPOV) != 0;
        backend::set_joystick(slot, joystick::win32_translate(sample));
    }
}

void win32_rest_joysticks() noexcept {
    Joysticks& j = joysticks();
    j.slots = joystick::Slots{};
    j.changed = true;
    for (std::uint32_t slot = 0; slot < kMaxJoysticks; ++slot) backend::set_joystick(slot, JoystickState{});
}

}  // namespace jage::platform
