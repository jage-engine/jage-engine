#pragma once
// State the Android backend's files share: the glue's app, the activity's lifecycle and the app's directories.
#include <cstdint>
#include <string>

#include "android_translate.hpp"

struct android_app;
struct AInputEvent;

namespace jage::platform::android {

constexpr const char* kAssetRoot = "/android_asset";  // where the APK's assets are mounted
constexpr const char* kLibraryRoot = "/android_lib";    // where the player mounts the APK's lib/<abi> entries
constexpr const char* kAssetIndex = "jage-assets.idx";
constexpr const char* kLogTag = "jage";

[[nodiscard]] android_app* app() noexcept;
// android_main (manual 04, "Activities in one process"): attach takes the glue's callbacks into a state of this activity's own,
// await_turn runs the looper until every earlier activity's android_main has returned (false: destroyed before that), detach ends it.
void attach(android_app* app);
[[nodiscard]] bool await_turn();
void announce_display();  // logs the display's density once logcat takes the diagnostics
void detach();
void pump(int timeout_ms);      // runs the glue's pending commands and input; -1 waits until one arrives
void await_resume();            // android_main: reads the launch's Start and Resume, for which the activity's thread waits

// Back on API 33 and higher (manual 04, "Back"): the shell's native jageBack, registered from android_main (a JNIEnv* and the activity's
// jobject); its presses reach the queue as Back's KeyDown and KeyUp at the end of each pump.
void attach_back(void* env, void* activity);
void deliver_backs(std::uint32_t window);
// From API 33 the callback is Back's one source: the key the system still forwards to the input queue is dropped.
[[nodiscard]] bool back_by_callback() noexcept;

// The shell's window insets and display rotation: its native jageInsets, registered from android_main, and the last view it gave.
void attach_insets(void* env, void* activity);
[[nodiscard]] ShellView current_shell_view();

// Waits on the window's thread for the display tick `vblanks` refreshes after the frame before's; the nanoseconds waited.
std::int64_t pace_to_display(int vblanks) noexcept;

// The app's private directories: files for saves and logs, cache for derived data; empty before android_main.
[[nodiscard]] const std::string& files_directory() noexcept;
[[nodiscard]] const std::string& cache_directory() noexcept;
void set_directories(std::string files, std::string cache);
[[nodiscard]] const std::string& external_directory() noexcept;  // ANativeActivity::externalDataPath; empty when the system gave none
void set_external_directory(std::string external);

// Gamepads and joysticks (manual 04, "Gamepads on Android", "Joysticks"): an event of one is taken and true; the poll reads the system's device list.
[[nodiscard]] bool pad_input(const AInputEvent* event);
void poll_pads();
void shutdown_pads() noexcept;
void set_pad_rumble(std::uint32_t slot, float low, float high);
[[nodiscard]] bool pads_have_vibrators() noexcept;

[[nodiscard]] bool mount_assets(std::string& error);  // the asset manager behind kAssetRoot
void install_logcat();                                // diagnostics, stdout and stderr to logcat

}  // namespace jage::platform::android
