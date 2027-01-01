// The start window over AppKit: the window is the main thread's, its picture and the lines of it are layer contents the window's thread sets (manual 04, "Start window").
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>

#include <cmath>

#include "../common/start_window.hpp"
#include "macos_internal.hpp"

namespace jage::platform::start_window {
namespace {

CGImageRef image_of(const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t first, std::uint32_t rows) {
    const std::size_t stride = std::size_t{width} * 4;
    CFDataRef bytes = CFDataCreate(kCFAllocatorDefault, rgba.data() + stride * first, static_cast<CFIndex>(stride * rows));
    CGDataProviderRef from = CGDataProviderCreateWithCFData(bytes);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGImageRef image = CGImageCreate(width, rows, 8, 32, stride, space, static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipLast), from, nullptr, false, kCGRenderingIntentDefault);
    CGColorSpaceRelease(space);
    CGDataProviderRelease(from);
    CFRelease(bytes);
    return image;
}

class MacSurface final : public Surface {
public:
    MacSurface(NSWindow* window, CALayer* picture, CALayer* lines) : window_(window), picture_(picture), lines_(lines), scale_(window.backingScaleFactor) {}
    void leave() noexcept override {
        NSWindow* const window = window_;
        if (NSThread.isMainThread) [window orderOut:nil];
        else dispatch_async(dispatch_get_main_queue(), ^{ [window orderOut:nil]; });
    }
    bool place(std::uint32_t& width, std::uint32_t& height, float& scale) override {
        points_ = height;
        scale = static_cast<float>(scale_);
        width_ = width = static_cast<std::uint32_t>(width * scale_ + 0.5);
        height = static_cast<std::uint32_t>(height * scale_ + 0.5);
        return true;
    }
    bool show(const std::vector<std::uint8_t>& rgba) override {
        set(picture_, rgba, 0, static_cast<std::uint32_t>(rgba.size() / 4 / width_));
        return true;
    }
    void rows(const std::vector<std::uint8_t>& rgba, std::uint32_t first, std::uint32_t count) override { set(lines_, rgba, first, count); }
    void raise(const NativeSurface& over) override {
        CALayer* const layer = (__bridge CALayer*)over.layer_or_hwnd;
        NSView* const view = static_cast<NSView*>(layer.delegate);  // AppKit makes the view its layer's delegate
        if (NSWindow* const window = view.window; window != nil && window.isVisible) [window_ orderWindow:NSWindowAbove relativeTo:window.windowNumber];
    }

private:
    // in a transaction of its own, which this thread hands to the window server at once: no run loop turns while the program starts
    void set(CALayer* layer, const std::vector<std::uint8_t>& rgba, std::uint32_t first, std::uint32_t count) {
        @autoreleasepool {
            CGImageRef image = image_of(rgba, width_, first, count);
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            if (layer == lines_) layer.frame = CGRectMake(0, points_ - (first + count) / scale_, width_ / scale_, count / scale_);
            layer.contentsScale = scale_;
            layer.contents = (__bridge id)image;
            [CATransaction commit];
            [CATransaction flush];
            CGImageRelease(image);
        }
    }
    NSWindow* window_;
    CALayer* picture_;
    CALayer* lines_;
    CGFloat scale_;
    std::uint32_t width_ = 0, points_ = 0;
};

NSScreen* screen_of(const StartWindowDesc& desc) {
    if (desc.on_screen_of) {
        const CGFloat primary_h = NSScreen.screens.firstObject.frame.size.height;
        for (NSScreen* screen in NSScreen.screens)
            if (NSPointInRect(NSMakePoint(desc.x, primary_h - desc.y), screen.frame)) return screen;
    }
    return NSScreen.mainScreen;
}

}  // namespace

std::unique_ptr<Surface> make_surface(const StartWindowDesc& desc) {
    if (!NSThread.isMainThread) return nullptr;
    @autoreleasepool {
        CFDictionaryRef session = CGSessionCopyCurrentDictionary();  // null without a window server, where AppKit would end the process
        if (session == nullptr) return nullptr;
        CFRelease(session);
        [NSApplication sharedApplication];
        // a program without a bundle may open no window before it says what it is; the editor's own window makes it a regular one
        if (NSApp.activationPolicy == NSApplicationActivationPolicyProhibited) [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        NSScreen* screen = screen_of(desc);
        if (screen == nil) return nullptr;
        const NSRect area = screen.visibleFrame;
        const NSRect frame = NSMakeRect(std::round(NSMidX(area) - desc.width / 2.0), std::round(NSMidY(area) - desc.height / 2.0), desc.width, desc.height);
        // borderless: it can become neither the key nor the main window
        NSWindow* window = [[NSWindow alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        window.releasedWhenClosed = NO;
        window.restorable = NO;
        window.animationBehavior = NSWindowAnimationBehaviorNone;
        window.hasShadow = YES;
        window.identifier = @(kStartWindow);
        window.title = [NSString stringWithUTF8String:desc.title.c_str()];
        window.backgroundColor = [NSColor colorWithSRGBRed:0x07 / 255.0 green:0x16 / 255.0 blue:0x1B / 255.0 alpha:1];
        CALayer* root = [CALayer layer];
        CALayer* picture = [CALayer layer];
        CALayer* lines = [CALayer layer];
        root.frame = picture.frame = CGRectMake(0, 0, desc.width, desc.height);
        [root addSublayer:picture];
        [root addSublayer:lines];
        NSView* view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, desc.width, desc.height)];
        view.layer = root;
        view.wantsLayer = YES;
        window.contentView = view;
        [window orderFrontRegardless];
        [CATransaction flush];
        return std::make_unique<MacSurface>(window, picture, lines);
    }
}

}  // namespace jage::platform::start_window
