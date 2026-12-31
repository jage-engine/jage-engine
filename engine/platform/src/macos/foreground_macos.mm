// macOS backend of foreground.hpp: cooperative activation (macOS 14 and later) and the window server's own order of windows.
#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>

#include <string>

#include "macos_foreground_reason.hpp"
#include "jage/platform/foreground.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

constexpr std::int64_t kShowWaitNs = 1'500'000'000;

// The owner of the first window of the normal level in the window server's front-to-back order; `of`: the first one that process owns.
std::uint32_t first_window_owner(CGWindowListOption option, std::uint32_t of) {
    @autoreleasepool {
        CFArrayRef list = CGWindowListCopyWindowInfo(option | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
        if (list == nullptr) return 0;
        std::uint32_t owner = 0;
        for (NSDictionary* w in (__bridge NSArray*)list) {
            NSNumber* layer = w[(__bridge NSString*)kCGWindowLayer];
            NSNumber* pid = w[(__bridge NSString*)kCGWindowOwnerPID];
            NSNumber* alpha = w[(__bridge NSString*)kCGWindowAlpha];
            if (layer == nil || pid == nil || layer.intValue != 0 || (alpha != nil && alpha.doubleValue <= 0.0)) continue;
            if (of != 0 && static_cast<std::uint32_t>(pid.intValue) != of) continue;
            owner = static_cast<std::uint32_t>(pid.intValue);
            break;
        }
        CFRelease(list);
        return owner;
    }
}
std::uint32_t front_window_owner() { return first_window_owner(kCGWindowListOptionOnScreenOnly, 0); }

}  // namespace

bool raise_process_window(std::uint32_t pid, std::string& why) {
    const std::string who = "process " + std::to_string(pid);
    bool caller_active = false, on_screen = false;
    @autoreleasepool {
        NSRunningApplication* app = pid != 0 ? [NSRunningApplication runningApplicationWithProcessIdentifier:static_cast<pid_t>(pid)] : nil;
        if (app == nil || app.terminated) {
            why = who + " is no running application of this session";
            return false;
        }
        if (app.activationPolicy == NSApplicationActivationPolicyProhibited) {
            why = who + " is no application with windows (a tool or a service)";
            return false;
        }
        if (first_window_owner(kCGWindowListOptionAll, pid) != pid) {
            why = who + " has no window";
            return false;
        }
        caller_active = NSApp != nil && NSApp.isActive;
        // a hidden application's windows come back with unhide; a minimised one's only through its own reopen or activation handling
        on_screen = app.hidden || first_window_owner(kCGWindowListOptionOnScreenOnly, pid) == pid;
        if (app.hidden) (void)[app unhide];
        // since macOS 14 the active application hands activation over: it yields, then asks for the target
        if (NSApp != nil) [NSApp yieldActivationToApplication:app];
        const BOOL asked = [app activateFromApplication:NSRunningApplication.currentApplication options:NSApplicationActivateAllWindows];
        if (!asked && ![app activateWithOptions:NSApplicationActivateAllWindows]) {
            why = caller_active ? "macOS refused to activate " + who : macos::raise_miss_text(macos::RaiseMiss::CallerInactive, pid, front_window_owner());
            return false;
        }
    }
    // on the main thread the run loop turns while it waits, so the hand-over of activation is delivered
    const bool main_thread = [NSThread isMainThread];
    const std::int64_t start = monotonic_ns();
    std::uint32_t front = front_window_owner();
    while (front != pid && monotonic_ns() - start < kShowWaitNs) {
        const std::int64_t turn = monotonic_ns();
        if (main_thread) {
            @autoreleasepool { (void)[NSRunLoop.currentRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.02]]; }
        }
        // a run loop without sources returns at once: no busy wait
        if (monotonic_ns() - turn < 10'000'000) sleep_ns(20'000'000);
        front = front_window_owner();
    }
    if (front == pid) return true;
    why = macos::raise_miss_text(macos::raise_miss(caller_active, on_screen), pid, front);
    return false;
}

std::uint32_t foreground_process_id() { return front_window_owner(); }

}  // namespace jage::platform
