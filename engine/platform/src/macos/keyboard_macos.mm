// macOS keyboard layouts (window.hpp): the labels the current layout prints on keys and its id, through Text Input Sources.
#import <Carbon/Carbon.h>
#import <Foundation/Foundation.h>

#include <mutex>
#include <string>

#include "macos_internal.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {

namespace {
// source: own, manual 04 "macOS key labels"
std::string fixed_key_label(Key k) {
    switch (k) {
        case Key::Escape: return "Esc";
        case Key::Enter: return "Return";
        case Key::LeftAlt: return "Left Option";
        case Key::RightAlt: return "Right Option";
        case Key::LeftSuper: return "Left Command";
        case Key::RightSuper: return "Right Command";
        default: return backend::english_key_label(k);
    }
}

TISInputSourceRef g_test_source = nullptr;  // macos_use_keyboard_layout's

TISInputSourceRef copy_layout_source() {
    if (g_test_source != nullptr) { CFRetain(g_test_source); return g_test_source; }
    return TISCopyCurrentKeyboardLayoutInputSource();
}

// UCKeyTranslate with the current layout, empty when the key types nothing
NSString* translated(unsigned short code, UInt16 action, UInt32 modifiers) {
    TISInputSourceRef source = copy_layout_source();
    if (source == nullptr) return @"";
    NSString* out = @"";
    if (auto* data = static_cast<CFDataRef>(TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData)); data != nullptr) {
        UInt32 dead = 0;
        UniChar chars[4];
        UniCharCount n = 0;
        if (UCKeyTranslate(reinterpret_cast<const UCKeyboardLayout*>(CFDataGetBytePtr(data)), code, action, modifiers, LMGetKbdType(), kUCKeyTranslateNoDeadKeysBit, &dead, 4, &n, chars) == noErr)
            out = [NSString stringWithCharacters:chars length:n];
    }
    CFRelease(source);
    return out;
}
}  // namespace

std::string macos_key_text(unsigned short code, bool shift, bool option) {
    return translated(code, kUCKeyActionDown, ((shift ? shiftKey : 0u) | (option ? optionKey : 0u)) >> 8).UTF8String;
}

bool backend::macos_use_keyboard_layout(std::string_view source_id) {
    @autoreleasepool {
        TISInputSourceRef found = nullptr;
        if (!source_id.empty()) {
            NSString* id = [[NSString alloc] initWithBytes:source_id.data() length:source_id.size() encoding:NSUTF8StringEncoding];
            CFArrayRef list = TISCreateInputSourceList((__bridge CFDictionaryRef)@{(__bridge NSString*)kTISPropertyInputSourceID: id}, true);
            if (list != nullptr && CFArrayGetCount(list) > 0) { found = reinterpret_cast<TISInputSourceRef>(const_cast<void*>(CFArrayGetValueAtIndex(list, 0))); CFRetain(found); }
            if (list != nullptr) CFRelease(list);
            if (found == nullptr) return false;
        }
        if (g_test_source != nullptr) CFRelease(g_test_source);
        g_test_source = found;
    }
    note_keyboard_layout_changed();
    return true;
}

// a printable key: the character the current layout gives it without modifiers, upper case
std::string key_label(Key k) {
    if (k < Key::Apostrophe || k > Key::GraveAccent) return fixed_key_label(k);
    const std::string english = backend::english_key_label(k);
    int code = -1;
    for (unsigned short c = 0; c < 128 && code < 0; ++c) if (macos_translate_key(c) == k) code = c;
    if (code < 0) return english;
    @autoreleasepool {
        NSString* s = [translated(static_cast<unsigned short>(code), kUCKeyActionDisplay, 0) uppercaseString];
        return s.length > 0 && [s characterAtIndex:0] > 32 ? std::string(s.UTF8String) : english;
    }
}

std::string keyboard_layout() {
    @autoreleasepool {
        TISInputSourceRef source = copy_layout_source();
        if (source == nullptr) return {};
        auto* id = static_cast<CFStringRef>(TISGetInputSourceProperty(source, kTISPropertyInputSourceID));
        std::string out = id != nullptr ? std::string(static_cast<NSString*>((__bridge NSString*)id).UTF8String) : std::string();
        CFRelease(source);
        return out;
    }
}

void macos_watch_keyboard_layout() {
    static bool watching = false;
    if (watching) return;
    watching = true;
    @autoreleasepool {
        [[NSDistributedNotificationCenter defaultCenter]
            addObserverForName:(__bridge NSString*)kTISNotifySelectedKeyboardInputSourceChanged
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*) { backend::note_keyboard_layout_changed(); }];
    }
}

namespace {
struct MacSecureInputGuard {
    std::mutex mutex;
    std::uint32_t refs = 0;
    bool os_held = false;
    ~MacSecureInputGuard() {
        const std::lock_guard lock(mutex);
        if (os_held) { (void)DisableSecureEventInput(); os_held = false; }
        refs = 0;
    }
};
MacSecureInputGuard& mac_secure_guard() {
    static MacSecureInputGuard g;
    return g;
}
}  // namespace

void backend::native_set_secure_input(WindowId, bool enabled) {
    MacSecureInputGuard& g = mac_secure_guard();
    const std::lock_guard lock(g.mutex);
    if (enabled) {
        if (g.refs++ == 0 && EnableSecureEventInput() == noErr) g.os_held = true;
    } else if (g.refs > 0 && --g.refs == 0 && g.os_held) {
        (void)DisableSecureEventInput();
        g.os_held = false;
    }
}

bool backend::macos_secure_event_input_held() noexcept {
    MacSecureInputGuard& g = mac_secure_guard();
    const std::lock_guard lock(g.mutex);
    return g.os_held;
}

}  // namespace jage::platform
