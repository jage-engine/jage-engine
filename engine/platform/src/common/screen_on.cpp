// Keeping the display lit while the app runs (manual 04, "Screen on"): one switch, applied the way each platform has.
#include <atomic>
#include <cstdint>
#include <mutex>

#include "jage/core/apple_system.hpp"
#include "jage/platform/application.hpp"

#if defined(__ANDROID__)
#include <android/native_activity.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include "../android/android_internal.hpp"
#elif JAGE_OS_MACOS
#include <IOKit/pwr_mgt/IOPMLib.h>
#elif JAGE_OS_IOS
#include "../ios/ios_internal.hpp"
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace jage::platform {
namespace {
std::mutex g_screen_mutex;
std::atomic<bool> g_screen_on{false};
#if JAGE_OS_MACOS
IOPMAssertionID g_assertion = kIOPMNullAssertionID;
#elif defined(_WIN32)
struct PowerRequest {
    HANDLE handle = nullptr;
    bool display = false;  // the system grants this process the display; not in session 0 (ERROR_NOT_SUPPORTED)
};
// The process's one power request, created once and asked once whether the system grants it the display.
const PowerRequest& power_request() {
    static const PowerRequest request = [] {
        PowerRequest r;
        REASON_CONTEXT reason{};
        reason.Version = POWER_REQUEST_CONTEXT_VERSION;
        reason.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
        reason.Reason.SimpleReasonString = const_cast<LPWSTR>(L"JAGE Engine: the game keeps the screen on");
        const HANDLE handle = PowerCreateRequest(&reason);
        if (handle == INVALID_HANDLE_VALUE || handle == nullptr) return r;
        r.handle = handle;
        r.display = PowerSetRequest(handle, PowerRequestDisplayRequired) != 0;
        if (r.display) (void)PowerClearRequest(handle, PowerRequestDisplayRequired);
        return r;
    }();
    return request;
}
bool g_held = false;
#endif

// The platform's own switch; false where it has none.
bool apply(bool on) {
#if defined(__ANDROID__)
    // ANativeActivity_setWindowFlags may be called from any thread: it posts getWindow().setFlags() to the main thread
    android_app* a = android::app();
    if (a == nullptr || a->activity == nullptr) return false;
    constexpr auto flag = static_cast<std::uint32_t>(AWINDOW_FLAG_KEEP_SCREEN_ON);
    ANativeActivity_setWindowFlags(a->activity, on ? flag : 0u, on ? 0u : flag);
    return true;
#elif JAGE_OS_MACOS
    if (on && g_assertion == kIOPMNullAssertionID)
        return IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep, kIOPMAssertionLevelOn, CFSTR("JAGE Engine: the game keeps the screen on"), &g_assertion) == kIOReturnSuccess;
    if (!on && g_assertion != kIOPMNullAssertionID) {
        (void)IOPMAssertionRelease(g_assertion);
        g_assertion = kIOPMNullAssertionID;
    }
    return true;
#elif JAGE_OS_IOS
    // UIKit's idle timer on the main thread; the scene's activation applies the request again
    ios::request_idle_timer(on);
    return true;
#elif defined(_WIN32)
    // a power request of the process, unlike SetThreadExecutionState, holds whichever thread set or clears it
    const PowerRequest& r = power_request();
    if (!r.display) return false;
    if (on == g_held) return true;
    if (!on) {
        const bool display = PowerClearRequest(r.handle, PowerRequestDisplayRequired) != 0;
        const bool system = PowerClearRequest(r.handle, PowerRequestSystemRequired) != 0;
        g_held = false;
        return display && system;
    }
    // the display request alone lets the system sleep under it
    if (PowerSetRequest(r.handle, PowerRequestSystemRequired) == 0) return false;
    if (PowerSetRequest(r.handle, PowerRequestDisplayRequired) == 0) {
        (void)PowerClearRequest(r.handle, PowerRequestSystemRequired);
        return false;
    }
    g_held = true;
    return true;
#else
    (void)on;
    return false;
#endif
}
}  // namespace

bool keep_screen_on() noexcept { return g_screen_on.load(std::memory_order_relaxed); }

bool set_keep_screen_on(bool on) noexcept {
    const std::lock_guard lock(g_screen_mutex);
    g_screen_on.store(on, std::memory_order_relaxed);
    return apply(on);
}

bool keep_screen_on_supported() noexcept {
#if defined(_WIN32)
    return power_request().display;
#elif defined(__ANDROID__) || JAGE_OS_MACOS || JAGE_OS_IOS
    return true;
#else
    return false;
#endif
}

}  // namespace jage::platform
