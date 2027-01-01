#pragma once
#include <cstdint>
#include <string>

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#import <GameController/GameController.h>
#endif

namespace jage::platform {
void native_wake() noexcept;

inline constexpr char kQuitQuestionWindow[] = "jage.quit-question";  // the alert that asks about unsaved changes: a second quit leaves it open
inline constexpr char kStartWindow[] = "jage.start-window";  // the picture that stands while a program starts (start_window_macos.mm)
// Controller haptics through CoreHaptics (haptics_macos.mm).
void macos_set_rumble(std::uint32_t index, float low, float high);
[[nodiscard]] bool macos_haptics_available();
// GameController pads on both Apple systems (gamepads_apple.mm): connect and disconnect events, and every slot's polled state.
void apple_watch_gamepads();
void apple_poll_gamepads();
void apple_rest_gamepads();  // every slot at rest: nothing polls the pads for a while
#ifdef __OBJC__
void apple_handle_controller_connect(id obj, NSArray<GCController*>* controllers);
void apple_handle_controller_disconnect(id obj);
// The rule of manual 04, "Joysticks": a controller with an extended profile is the gamepad list's, any other one a joystick.
[[nodiscard]] bool apple_gamepad_claims(GCController* controller);
void apple_poll_controllers(NSArray<GCController*>* controllers);  // apple_poll_gamepads over a list, GCController.controllers or a test's
#endif
[[nodiscard]] bool macos_menu_bar_installed() noexcept;  // a program's own menus are in the menu bar (menu_bar_macos.mm)
void macos_watch_keyboard_layout();  // observes Text Input Sources layout changes (keyboard_macos.mm)
enum class Key : std::uint16_t;
[[nodiscard]] Key macos_translate_key(unsigned short code);  // a virtual key code of the window system (window_macos.mm)
[[nodiscard]] std::string macos_key_text(unsigned short code, bool shift, bool option);  // what the layout types with the key (keyboard_macos.mm)
[[nodiscard]] std::int64_t macos_display_period_ns(std::uint32_t window) noexcept;  // the refresh period of the window's screen, 0 for no window (window_macos.mm)

}  // namespace jage::platform
