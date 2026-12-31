#include "jage/framework/accessibility.hpp"
#include "jage/core/apple_system.hpp"
#if JAGE_OS_MACOS
#import <AppKit/AppKit.h>
#else
#import <UIKit/UIKit.h>
#endif

namespace jage::framework {
bool reader_running() {
#if JAGE_OS_MACOS
    return NSApp && NSWorkspace.sharedWorkspace.isVoiceOverEnabled;
#else
    return UIAccessibilityIsVoiceOverRunning();
#endif
}

bool reader_confirmed() { return reader_running(); }

void announce(std::string_view text) {
    if (text.empty()) return;
    @autoreleasepool {
        NSString* message = [[NSString alloc] initWithBytes:text.data() length:text.size() encoding:NSUTF8StringEncoding];
        if (!message) return;
        dispatch_async(dispatch_get_main_queue(), ^{
#if JAGE_OS_MACOS
            NSWindow* window = NSApp.keyWindow ? NSApp.keyWindow : NSApp.mainWindow;
            if (window) NSAccessibilityPostNotificationWithUserInfo(window, NSAccessibilityAnnouncementRequestedNotification,
                @{NSAccessibilityAnnouncementKey: message, NSAccessibilityPriorityKey: @(NSAccessibilityPriorityHigh)});
#else
            if (UIAccessibilityIsVoiceOverRunning()) UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification, message);
#endif
        });
#if !__has_feature(objc_arc)
        [message release];
#endif
    }
}
}  // namespace jage::framework
