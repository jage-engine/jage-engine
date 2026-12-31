#pragma once
// Windows joysticks for window_win32.cpp: the multimedia joystick list without the gamepad backends' devices (manual 04, "Joysticks").

namespace jage::platform {

void win32_joysticks_changed() noexcept;  // a device came or went: the next poll reads the list again
void win32_poll_joysticks();              // every joystick's state into the input core, on the thread that polls the events
void win32_rest_joysticks() noexcept;     // every slot empty: nothing polls until the next init()

}  // namespace jage::platform
