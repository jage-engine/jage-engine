// Windows backend of foreground.hpp: the foreground lock's rules (SetForegroundWindow, AllowSetForegroundWindow).
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>

#include <string>

#include "jage/platform/foreground.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

constexpr std::int64_t kShowWaitNs = 1'500'000'000;

struct Search {
    DWORD pid = 0;
    HWND found = nullptr;
    bool cloaked = false;  // a window of the process was skipped as cloaked
};

// The first visible top-level window of the process in z order that is no owned popup, no tool window and not cloaked (another virtual desktop).
BOOL CALLBACK match_window(HWND hwnd, LPARAM param) {
    auto* s = reinterpret_cast<Search*>(param);
    DWORD owner = 0;
    (void)::GetWindowThreadProcessId(hwnd, &owner);
    if (owner != s->pid || !::IsWindowVisible(hwnd) || ::GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
    if ((::GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) return TRUE;
    DWORD cloaked = 0;
    if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, static_cast<DWORD>(sizeof cloaked))) && cloaked != 0) {
        s->cloaked = true;
        return TRUE;
    }
    s->found = hwnd;
    return FALSE;
}

std::uint32_t owner_of(HWND hwnd) {
    if (hwnd == nullptr) return 0;
    DWORD owner = 0;
    (void)::GetWindowThreadProcessId(hwnd, &owner);
    return static_cast<std::uint32_t>(owner);
}

}  // namespace

bool raise_process_window(std::uint32_t pid, std::string& why) {
    const std::string who = "process " + std::to_string(pid);
    if (pid == 0) {
        why = who + " is no process";
        return false;
    }
    Search s;
    s.pid = static_cast<DWORD>(pid);
    (void)::EnumWindows(&match_window, reinterpret_cast<LPARAM>(&s));
    if (s.found == nullptr) {
        why = who + (s.cloaked ? " has its windows on another virtual desktop" : " has no visible top-level window");
        return false;
    }
    // lets the target take the foreground itself as well, which only the process holding it may grant
    (void)::AllowSetForegroundWindow(s.pid);
    const bool asked = ::SetForegroundWindow(s.found) != 0;
    // restored without waiting on the target's thread, and only once Windows took the request
    if (asked && ::IsIconic(s.found)) (void)::ShowWindowAsync(s.found, SW_RESTORE);
    const std::int64_t start = monotonic_ns();
    while (::GetForegroundWindow() != s.found && monotonic_ns() - start < kShowWaitNs) sleep_ns(20'000'000);
    if (::GetForegroundWindow() == s.found) return true;
    const std::uint32_t front = owner_of(::GetForegroundWindow());
    const std::string kept = front != 0 ? "the window of process " + std::to_string(front) : std::string("another window");
    why = asked ? "the window of " + who + " did not come to the front within 1.5 s (" + kept + " stayed in front)"
                : "Windows kept " + kept + " in front of " + who + ": only the process that holds the foreground, the one used last, may hand it to another window";
    return false;
}

std::uint32_t foreground_process_id() { return owner_of(::GetForegroundWindow()); }

}  // namespace jage::platform
