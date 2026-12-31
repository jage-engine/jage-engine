// Cocoa dialogs and a process-owned fatal alert.
#import <Cocoa/Cocoa.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <mach/message.h>

#include <atomic>
#include <memory>

#include "macos_internal.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/termination.hpp"

namespace jage::platform::backend {
namespace {

NSString* ns(std::string_view s) {
    NSString* text = [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding];
    return text != nil ? text : @"";
}

// Cocoa panels belong to the main thread; a dispatch to a main loop nobody runs would hang, so other threads get `off_main`.
template <typename F>
auto on_main(F f, decltype(f()) off_main) -> decltype(f()) {
    return [NSThread isMainThread] ? f() : off_main;
}

bool prepare_application() {
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();  // null outside a GUI session, where AppKit cannot start
    if (session == nullptr) return false;
    CFRelease(session);
    [NSApplication sharedApplication];
    if (NSApp.activationPolicy == NSApplicationActivationPolicyProhibited) [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    if (NSScreen.screens.count == 0) return false;
    [NSApp activateIgnoringOtherApps:YES];
    return true;
}

void apply_filters(NSSavePanel* panel, std::span<const FileFilter> filters) {
    NSMutableArray<UTType*>* types = [NSMutableArray new];
    for (const FileFilter& f : filters) {
        std::string_view rest = f.extensions;
        while (!rest.empty()) {
            const std::size_t comma = rest.find(',');
            const std::string_view ext = rest.substr(0, comma);
            rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
            UTType* t = ext.empty() ? nil : [UTType typeWithFilenameExtension:ns(ext)];
            if (t != nil) [types addObject:t];
        }
    }
    if (types.count != 0) panel.allowedContentTypes = types;
}

void setup(NSSavePanel* panel, const FileDialogDesc& desc) {
    if (!desc.title.empty()) { panel.title = ns(desc.title); panel.message = ns(desc.title); }
    if (!desc.directory.empty()) panel.directoryURL = [NSURL fileURLWithPath:ns(desc.directory) isDirectory:YES];
    apply_filters(panel, desc.filters);
}

DialogOutcome run_open(const FileDialogDesc& desc, bool folder, std::vector<std::string>& out) {
    return on_main([&]() -> DialogOutcome {
        @autoreleasepool {
            if (!prepare_application()) return DialogOutcome::Unavailable;
            NSOpenPanel* panel = [NSOpenPanel openPanel];
            setup(panel, desc);
            panel.canChooseFiles = !folder;
            panel.canChooseDirectories = folder;
            panel.canCreateDirectories = folder;
            panel.allowsMultipleSelection = desc.multiple && !folder;
            if ([panel runModal] != NSModalResponseOK) return DialogOutcome::Cancelled;
            for (NSURL* url in panel.URLs) out.emplace_back(url.path.UTF8String);
            return out.empty() ? DialogOutcome::Cancelled : DialogOutcome::Accepted;
        }
    }, DialogOutcome::Unavailable);
}

NSAlertStyle style_of(MessageKind k) {
    return k == MessageKind::Error ? NSAlertStyleCritical : k == MessageKind::Warning ? NSAlertStyleWarning : NSAlertStyleInformational;
}

// The buttons in the order they are added; AppKit makes the first the default.
struct ButtonSet {
    const char* labels[3];
    MessageResult results[3];
    int count;
};

ButtonSet buttons_of(MessageButtons b) {
    switch (b) {
        case MessageButtons::OkCancel: return {{"OK", "Cancel", nullptr}, {MessageResult::Ok, MessageResult::Cancel, MessageResult::Cancel}, 2};
        case MessageButtons::YesNo: return {{"Yes", "No", nullptr}, {MessageResult::Yes, MessageResult::No, MessageResult::No}, 2};
        case MessageButtons::YesNoCancel: return {{"Yes", "No", "Cancel"}, {MessageResult::Yes, MessageResult::No, MessageResult::Cancel}, 3};
        case MessageButtons::SaveChanges: return {{"Save", "Don't Save", "Cancel"}, {MessageResult::Yes, MessageResult::No, MessageResult::Cancel}, 3};
        case MessageButtons::Recover: return {{"Recover", "Discard", "Later"}, {MessageResult::Yes, MessageResult::No, MessageResult::Cancel}, 3};
        case MessageButtons::Reload: return {{"Reload", "Keep Mine", "Cancel"}, {MessageResult::Yes, MessageResult::No, MessageResult::Cancel}, 3};
        case MessageButtons::ProjectPin: return {{"Update", "Open with its engine", "Cancel"}, {MessageResult::Yes, MessageResult::No, MessageResult::Cancel}, 3};
        case MessageButtons::RetryCancel: return {{"Retry", "Cancel", nullptr}, {MessageResult::Retry, MessageResult::Cancel, MessageResult::Cancel}, 2};
        case MessageButtons::Ok: break;
    }
    return {{"OK", nullptr, nullptr}, {MessageResult::Ok, MessageResult::Ok, MessageResult::Ok}, 1};
}

int default_button(const ButtonSet& set, const MessageBoxDesc& desc) {
    for (int i = 0; i < set.count; ++i) if (set.results[i] == default_answer(desc)) return i;
    return 0;
}

constexpr double kBoxPollSeconds = 0.2;

bool show_fatal_alert(NSString* title, NSString* text, double deadline) {
    if (NSProcessInfo.processInfo.systemUptime >= deadline || !prepare_application()) return false;
    NSAlert* alert = [NSAlert new];
    alert.messageText = title;
    alert.informativeText = text;
    alert.alertStyle = NSAlertStyleCritical;
    [alert addButtonWithTitle:@"OK"];
    if (NSProcessInfo.processInfo.systemUptime >= deadline) return false;
    const std::uint32_t terminations = termination_count();
    // repeats, so a modal window above the alert only delays the close
    NSTimer* watch = [NSTimer timerWithTimeInterval:kBoxPollSeconds repeats:YES block:^(NSTimer*) {
        if (termination_count() == terminations && NSProcessInfo.processInfo.systemUptime < deadline) return;
        if (NSApp.modalWindow != alert.window) return;
        [NSApp stopModalWithCode:NSModalResponseCancel];
        native_wake();
    }];
    [NSRunLoop.mainRunLoop addTimer:watch forMode:NSModalPanelRunLoopMode];
    [alert runModal];
    [watch invalidate];
    [alert.window orderOut:nil];
    return true;
}

// The system's own notification, for a main thread that takes no alert.
bool notify_fatal(NSString* title, NSString* text, double deadline) {
    NSDictionary* shown_text = @{(__bridge NSString*)kCFUserNotificationAlertHeaderKey: title, (__bridge NSString*)kCFUserNotificationAlertMessageKey: text,
                                 (__bridge NSString*)kCFUserNotificationDefaultButtonTitleKey: @"OK"};
    const std::uint32_t terminations = termination_count();
    SInt32 error = 0;
    CFUserNotificationRef box = CFUserNotificationCreate(kCFAllocatorDefault, 0, kCFUserNotificationStopAlertLevel, &error, (__bridge CFDictionaryRef)shown_text);
    const bool shown = box != nullptr && error == 0;
    CFOptionFlags response = 0;
    while (shown && CFUserNotificationReceiveResponse(box, kBoxPollSeconds, &response) == MACH_RCV_TIMED_OUT) {
        // a SIGTERM counts as a request to end, which nobody else reads while the box is open
        if (termination_count() == terminations && NSProcessInfo.processInfo.systemUptime < deadline) continue;
        (void)CFUserNotificationCancel(box);
        break;
    }
    if (box != nullptr) CFRelease(box);
    return shown;
}

bool fatal_alert(const MessageBoxDesc& desc) {
    @autoreleasepool {
        std::string shorter;
        const double seconds = get_fault_switch("JAGE_TEST_SHORT_FATAL_ALERT", shorter) && shorter == "1" ? 0.25 : 20.0;
        const double deadline = NSProcessInfo.processInfo.systemUptime + seconds;
        NSString* title = ns(desc.title);
        NSString* text = ns(desc.text);
        if (NSThread.isMainThread) return show_fatal_alert(title, text, deadline);

        // Only one presenter can claim the alert, even if the main queue resumes at the deadline.
        const auto claimed = std::make_shared<std::atomic<bool>>(false);
        dispatch_semaphore_t started = dispatch_semaphore_create(0);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block bool shown = false;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (claimed->exchange(true)) return;
            dispatch_semaphore_signal(started);
            shown = show_fatal_alert(title, text, deadline);
            dispatch_semaphore_signal(done);
        });
        const auto grace = dispatch_time(DISPATCH_TIME_NOW, seconds < 1.0 ? 50'000'000LL : 1'000'000'000LL);
        if (dispatch_semaphore_wait(started, grace) != 0 && !claimed->exchange(true)) {
            return NSProcessInfo.processInfo.systemUptime < deadline && notify_fatal(title, text, deadline);
        }
        const double left = deadline - NSProcessInfo.processInfo.systemUptime + 0.1;
        if (left <= 0) return false;
        const auto limit = dispatch_time(DISPATCH_TIME_NOW, static_cast<std::int64_t>(left * 1e9));
        return dispatch_semaphore_wait(done, limit) == 0 && shown;
    }
}

}  // namespace

DialogOutcome native_open_file(const FileDialogDesc& desc, std::vector<std::string>& out) { return run_open(desc, false, out); }
DialogOutcome native_pick_folder(const FileDialogDesc& desc, std::string& out) {
    std::vector<std::string> paths;
    const DialogOutcome r = run_open(desc, true, paths);
    if (r == DialogOutcome::Accepted) out = paths.front();
    return r;
}

DialogOutcome native_save_file(const FileDialogDesc& desc, std::string& out) {
    return on_main([&]() -> DialogOutcome {
        @autoreleasepool {
            if (!prepare_application()) return DialogOutcome::Unavailable;
            NSSavePanel* panel = [NSSavePanel savePanel];
            setup(panel, desc);
            panel.canCreateDirectories = YES;
            if (!desc.default_name.empty()) panel.nameFieldStringValue = ns(desc.default_name);
            if ([panel runModal] != NSModalResponseOK || panel.URL == nil) return DialogOutcome::Cancelled;
            out = panel.URL.path.UTF8String;
            return DialogOutcome::Accepted;
        }
    }, DialogOutcome::Unavailable);
}

bool native_message_box(const MessageBoxDesc& desc, bool fatal, MessageResult& out) {
    out = MessageResult::Ok;
    if (fatal) return fatal_alert(desc);
    return on_main([&]() -> bool {
        @autoreleasepool {
            if (!prepare_application()) return false;
            NSAlert* alert = [[NSAlert alloc] init];
            alert.messageText = ns(desc.title);
            alert.informativeText = ns(desc.text);
            alert.alertStyle = style_of(desc.kind);
            if (NSApp.applicationIconImage != nil) alert.icon = NSApp.applicationIconImage;  // without a bundle AppKit shows a folder
            const ButtonSet set = buttons_of(desc.buttons);
            for (int i = 0; i < set.count; ++i) [alert addButtonWithTitle:ns(set.labels[i])];
            if (const int d = default_button(set, desc); d > 0) {
                alert.buttons[0].keyEquivalent = @"";
                alert.buttons[static_cast<NSUInteger>(d)].keyEquivalent = @"\r";
                // with keyboard navigation on, Space presses the focused button
                [alert layout];
                alert.window.initialFirstResponder = alert.buttons[static_cast<NSUInteger>(d)];
            }
            if (desc.buttons == MessageButtons::SaveChanges) alert.window.identifier = @(kQuitQuestionWindow);
            const std::uint32_t terminations = termination_count();
            NSTimer* signals = [NSTimer timerWithTimeInterval:kBoxPollSeconds repeats:YES block:^(NSTimer*) { if (termination_count() != terminations) [NSApp abortModal]; }];
            [NSRunLoop.mainRunLoop addTimer:signals forMode:NSModalPanelRunLoopMode];
            const NSInteger index = [alert runModal] - NSAlertFirstButtonReturn;
            [signals invalidate];
            [alert.window orderOut:nil];
            out = (index >= 0 && index < set.count) ? set.results[index] : set.results[set.count - 1];
            return true;
        }
    }, false);
}

CapabilityInfo native_capability(Capability c) {
    switch (c) {
        case Capability::Touch: return {false, "nstouch", "trackpad fingers arrive as indirect touches; there is no touch screen"};
        case Capability::MotionSensors: return {false, "null", "a Mac carries no motion sensor the engine reads"};
        case Capability::Haptics:
            return macos_haptics_available() ? CapabilityInfo{true, "corehaptics", ""} : CapabilityInfo{false, "corehaptics", "no connected controller with haptics"};
        case Capability::FileDialogs: return has_display() ? CapabilityInfo{true, "cocoa", ""} : CapabilityInfo{false, "cocoa", "no display in this session"};
        default: return {false, "null", "unknown capability"};
    }
}

}  // namespace jage::platform::backend
