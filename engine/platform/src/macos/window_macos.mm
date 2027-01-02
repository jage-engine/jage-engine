// macOS backend of window.hpp: Cocoa windows on a CAMetalLayer, trackpad touches, GameController gamepads, NSPasteboard clipboard.
#import <Cocoa/Cocoa.h>
#import <CoreServices/CoreServices.h>
#import <GameController/GameController.h>
#import <QuartzCore/CAMetalLayer.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hidsystem/IOLLEvent.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <ctime>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "macos_internal.hpp"
#include "macos_tablet_translate.hpp"
#include "macos_window_focus.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/pen.hpp"
#include "jage/platform/display_rate.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace {

struct WindowRecord;
std::unordered_map<WindowId, WindowRecord*> g_windows;
WindowId g_next_id = 1;
macos::WindowFocus g_focus;
bool g_initialised = false;
bool g_has_display = false;
bool g_running = false;  // from init() to shutdown(): the window system and the pads are polled
bool g_modifiers_held[static_cast<int>(Key::Count)] = {};  // flagsChanged only says a modifier changed: this says which way

void push(const Event& e) { backend::queue_event(e); }

Key translate_key(unsigned short code) {
    switch (code) {
        case 0x00: return Key::A; case 0x0B: return Key::B; case 0x08: return Key::C; case 0x02: return Key::D; case 0x0E: return Key::E;
        case 0x03: return Key::F; case 0x05: return Key::G; case 0x04: return Key::H; case 0x22: return Key::I; case 0x26: return Key::J;
        case 0x28: return Key::K; case 0x25: return Key::L; case 0x2E: return Key::M; case 0x2D: return Key::N; case 0x1F: return Key::O;
        case 0x23: return Key::P; case 0x0C: return Key::Q; case 0x0F: return Key::R; case 0x01: return Key::S; case 0x11: return Key::T;
        case 0x20: return Key::U; case 0x09: return Key::V; case 0x0D: return Key::W; case 0x07: return Key::X; case 0x10: return Key::Y; case 0x06: return Key::Z;
        case 0x1D: return Key::D0; case 0x12: return Key::D1; case 0x13: return Key::D2; case 0x14: return Key::D3; case 0x15: return Key::D4;
        case 0x17: return Key::D5; case 0x16: return Key::D6; case 0x1A: return Key::D7; case 0x1C: return Key::D8; case 0x19: return Key::D9;
        case 0x31: return Key::Space; case 0x27: return Key::Apostrophe; case 0x2B: return Key::Comma; case 0x1B: return Key::Minus; case 0x2F: return Key::Period;
        case 0x2C: return Key::Slash; case 0x29: return Key::Semicolon; case 0x18: return Key::Equal; case 0x21: return Key::LeftBracket; case 0x2A: return Key::Backslash;
        case 0x1E: return Key::RightBracket; case 0x32: return Key::GraveAccent; case 0x35: return Key::Escape; case 0x24: return Key::Enter; case 0x30: return Key::Tab;
        case 0x33: return Key::Backspace; case 0x72: return Key::Insert; case 0x75: return Key::Delete; case 0x7C: return Key::Right; case 0x7B: return Key::Left;
        case 0x7D: return Key::Down; case 0x7E: return Key::Up; case 0x74: return Key::PageUp; case 0x79: return Key::PageDown; case 0x73: return Key::Home; case 0x77: return Key::End;
        case 0x39: return Key::CapsLock; case 0x7A: return Key::F1; case 0x78: return Key::F2; case 0x63: return Key::F3; case 0x76: return Key::F4; case 0x60: return Key::F5;
        case 0x61: return Key::F6; case 0x62: return Key::F7; case 0x64: return Key::F8; case 0x65: return Key::F9; case 0x6D: return Key::F10; case 0x67: return Key::F11; case 0x6F: return Key::F12;
        case 0x69: return Key::F13; case 0x6B: return Key::F14; case 0x71: return Key::F15; case 0x6A: return Key::F16; case 0x40: return Key::F17; case 0x4F: return Key::F18; case 0x50: return Key::F19; case 0x5A: return Key::F20;
        case 0x52: return Key::Kp0; case 0x53: return Key::Kp1; case 0x54: return Key::Kp2; case 0x55: return Key::Kp3; case 0x56: return Key::Kp4; case 0x57: return Key::Kp5;
        case 0x58: return Key::Kp6; case 0x59: return Key::Kp7; case 0x5B: return Key::Kp8; case 0x5C: return Key::Kp9; case 0x41: return Key::KpDecimal; case 0x4B: return Key::KpDivide;
        case 0x43: return Key::KpMultiply; case 0x4E: return Key::KpSubtract; case 0x45: return Key::KpAdd; case 0x4C: return Key::KpEnter; case 0x51: return Key::KpEqual;
        case 0x38: return Key::LeftShift; case 0x3B: return Key::LeftControl; case 0x3A: return Key::LeftAlt; case 0x37: return Key::LeftSuper;
        case 0x3C: return Key::RightShift; case 0x3E: return Key::RightControl; case 0x3D: return Key::RightAlt; case 0x36: return Key::RightSuper; case 0x6E: return Key::Menu;
        default: return Key::Unknown;
    }
}

// The flag a modifier key sets, 0 for a key that is none.
NSEventModifierFlags modifier_flag(Key k) {
    switch (k) {
        case Key::LeftShift: case Key::RightShift: return NSEventModifierFlagShift;
        case Key::LeftControl: case Key::RightControl: return NSEventModifierFlagControl;
        case Key::LeftAlt: case Key::RightAlt: return NSEventModifierFlagOption;
        case Key::LeftSuper: case Key::RightSuper: return NSEventModifierFlagCommand;
        case Key::CapsLock: return NSEventModifierFlagCapsLock;
        default: return 0;
    }
}

// The flag of the one key of a modifier pair (NX_DEVICE*KEYMASK), 0 for a key that is none.
NSEventModifierFlags device_flag(Key k) {
    switch (k) {
        case Key::LeftShift: return NX_DEVICELSHIFTKEYMASK; case Key::RightShift: return NX_DEVICERSHIFTKEYMASK;
        case Key::LeftControl: return NX_DEVICELCTLKEYMASK; case Key::RightControl: return NX_DEVICERCTLKEYMASK;
        case Key::LeftAlt: return NX_DEVICELALTKEYMASK; case Key::RightAlt: return NX_DEVICERALTKEYMASK;
        case Key::LeftSuper: return NX_DEVICELCMDKEYMASK; case Key::RightSuper: return NX_DEVICERCMDKEYMASK;
        default: return 0;
    }
}
constexpr NSEventModifierFlags kDeviceFlags = NX_DEVICELSHIFTKEYMASK | NX_DEVICERSHIFTKEYMASK | NX_DEVICELCTLKEYMASK | NX_DEVICERCTLKEYMASK |
    NX_DEVICELALTKEYMASK | NX_DEVICERALTKEYMASK | NX_DEVICELCMDKEYMASK | NX_DEVICERCMDKEYMASK;

// Whether the keyboard holds the key now, asked of the system and not of the events that reached this process.
bool key_held_by_keyboard(Key k) {
    static unsigned short codes[static_cast<int>(Key::Count)];
    static bool filled = false;
    if (!filled) {
        std::fill(std::begin(codes), std::end(codes), static_cast<unsigned short>(0xFFFF));
        for (unsigned short code = 0; code < 0x80; ++code)
            if (const Key key = translate_key(code); key != Key::Unknown) codes[static_cast<int>(key)] = code;
        filled = true;
    }
    const unsigned short code = codes[static_cast<int>(k)];
    return code == 0xFFFF || CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, static_cast<CGKeyCode>(code));
}

Modifiers translate_mods(NSEventModifierFlags f) {
    Modifiers m;
    m.shift = (f & NSEventModifierFlagShift) != 0;
    m.control = (f & NSEventModifierFlagControl) != 0;
    m.alt = (f & NSEventModifierFlagOption) != 0;
    m.super = (f & NSEventModifierFlagCommand) != 0;
    return m;
}

Modifiers modifiers_now() { return translate_mods(NSEvent.modifierFlags); }

// The modifiers are read from the system's state; the other keys only with Input Monitoring, which asking for would prompt.
backend::KeyboardProbe keyboard_probe() {
    backend::KeyboardProbe probe;
    probe.modifiers = &modifiers_now;
    if (CGPreflightListenEventAccess()) probe.key = &key_held_by_keyboard;
    return probe;
}

// One NSImage whose representations are the embedded PNGs (point size = pixels / 2 where a 2x partner exists).
NSImage* build_app_icon_image() {
    NSImage* image = [[NSImage alloc] initWithSize:NSMakeSize(512, 512)];
    for (const AppIconImage& png : app_icon_images()) {
        NSData* data = [NSData dataWithBytes:png.png.data() length:png.png.size()];
        NSBitmapImageRep* source = [NSBitmapImageRep imageRepWithData:data];
        if (source == nil) continue;
        const NSInteger side = static_cast<NSInteger>(png.size);
        NSBitmapImageRep* rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr pixelsWide:side pixelsHigh:side
            bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
        if (rep == nil) continue;
        NSGraphicsContext* context = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
        if (context == nil) continue;
        const MacIconGrid grid = mac_icon_grid(png.size);
        const NSRect rect = NSMakeRect(grid.inset, grid.inset, grid.side, grid.side);
        [NSGraphicsContext saveGraphicsState];
        NSGraphicsContext.currentContext = context;
        CGContextClearRect(context.CGContext, CGRectMake(0, 0, static_cast<CGFloat>(side), static_cast<CGFloat>(side)));
        [[NSBezierPath bezierPathWithRoundedRect:rect xRadius:grid.radius yRadius:grid.radius] addClip];
        [source drawInRect:rect];
        [NSGraphicsContext restoreGraphicsState];
        // 16 to 512 pixels are 1x representations of their own size, 1024 is the 2x of the 512 point image
        const CGFloat points = png.size == 1024 ? 512 : static_cast<CGFloat>(png.size);
        rep.size = NSMakeSize(points, points);
        [image addRepresentation:rep];
    }
    return image;
}

}  // namespace
}  // namespace jage::platform

@interface JageView : NSView <NSDraggingSource>
@property(nonatomic) jage::platform::WindowId windowId;
@property(nonatomic) NSEvent* leftPress;  // the newest event of the held left button, which a drag of files out begins with
@property(nonatomic) NSMutableDictionary<id, NSNumber*>* fingers;
@property(nonatomic) std::uint32_t nextFinger;
@end

// A borderless window takes the keys too: the cover over every display (WindowDesc::cover_displays).
@interface JageCoverWindow : NSWindow
@end
@implementation JageCoverWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

@interface JageWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic) jage::platform::WindowId windowId;
@end

namespace jage::platform {
namespace {
static_assert(NSPointingDeviceTypeUnknown == macos::kPointingDeviceUnknown);
static_assert(NSPointingDeviceTypePen == macos::kPointingDevicePen);
static_assert(NSPointingDeviceTypeCursor == macos::kPointingDeviceCursor);
static_assert(NSPointingDeviceTypeEraser == macos::kPointingDeviceEraser);
static_assert(NSEventSubtypeTabletPoint == macos::kSubtypeTabletPoint);
static_assert(NSEventSubtypeTabletProximity == macos::kSubtypeTabletProximity);

struct WindowRecord {
    NSWindow* window = nil;
    JageView* view = nil;
    JageWindowDelegate* delegate = nil;
    CAMetalLayer* layer = nil;
    bool captured = false;
    bool capture_began = false;  // the first delta after it can hold the way of a warp
    NSTimeInterval captured_move = -1.0;  // the time stamp of the captured pointer's last move: one move can come two ways
    bool high_dpi = true;  // false: one framebuffer pixel per point
    bool activated = false;  // its first show asked for the foreground
    bool click_through = false;
    FileDrops file_drops = FileDrops::Off;
    bool confined = false;  // the cursor is put back when it gets out of the view
    CursorShape cursor_shape = CursorShape::Arrow;
    CGFloat scale = 1.0;  // framebuffer pixels per point, the one the drawable was sized with
    macos::TabletTranslator tablet;
    std::vector<Event> tablet_scratch;
    std::int64_t tablet_up_ns = 0;  // since when a contact of the pen has no button down
    bool hosted = false;    // the view lives in a host's view (WindowDesc::host); `window` stays nil, the host's window is the view's
    __weak NSView* host = nil;
    bool host_gone = false;  // WindowClose was sent for a host that let the view go
    std::uint32_t hosted_width = 0, hosted_height = 0;  // the framebuffer size the last WindowResize named
};
void finish_first_show(WindowRecord* r) {
    NSWindow* w = r->window;
    if (!w.isVisible || w.isMiniaturized) return;
    g_focus.finish_show(r->delegate.windowId, NSApp.isActive, w.isKeyWindow, [w] {
        if (NSApp.modalWindow != nil || NSApp.keyWindow != nil) return false;
        [w makeKeyWindow];
        return static_cast<bool>(w.isKeyWindow);
    });
}

void order_front(WindowRecord* r) {
    const bool first = !std::exchange(r->activated, true);
    if (first) g_focus.first_show(r->delegate.windowId);
    [r->window makeKeyAndOrderFront:nil];
    if (!first) return;
    [r->window orderFrontRegardless];
    [NSApp activateIgnoringOtherApps:YES];
    finish_first_show(r);
}
// the window and its layer show this colour until the first drawable is presented (first-frame contract)
void set_record_background(WindowRecord* r, float red, float green, float blue) {
    NSColor* c = [NSColor colorWithSRGBRed:static_cast<CGFloat>(red) green:static_cast<CGFloat>(green) blue:static_cast<CGFloat>(blue) alpha:1.0];
    r->window.backgroundColor = c;
    r->layer.backgroundColor = c.CGColor;
}
int g_cursor_hide_count = 0;

// A picture the system has no cursor for: `draw` fills dark on a light rim, so it stands out over any frame.
NSCursor* drawn_cursor(NSPoint hot, void (^draw)()) {
    NSImage* image = [NSImage imageWithSize:NSMakeSize(24, 24) flipped:YES drawingHandler:^BOOL(NSRect) { draw(); return YES; }];
    return [[NSCursor alloc] initWithImage:image hotSpot:hot];
}
void fill_with_rim(NSBezierPath* path) {
    path.lineJoinStyle = NSLineJoinStyleRound;
    path.lineWidth = 2.5;
    [NSColor.whiteColor setStroke];
    [path stroke];
    [NSColor.blackColor setFill];
    [path fill];
}
// The nib is the hot spot.
NSCursor* pen_cursor() {
    static NSCursor* const cursor = drawn_cursor(NSMakePoint(3, 21), ^{
        NSBezierPath* pen = [NSBezierPath bezierPath];
        [pen moveToPoint:NSMakePoint(3, 21)];
        for (const NSPoint p : {NSMakePoint(4.5, 15.5), NSMakePoint(16, 4), NSMakePoint(20, 8), NSMakePoint(8.5, 19.5)}) [pen lineToPoint:p];
        [pen closePath];
        fill_with_rim(pen);
        [NSColor.whiteColor setStroke];
        [NSBezierPath strokeLineFromPoint:NSMakePoint(13.5, 6.5) toPoint:NSMakePoint(17.5, 10.5)];
    });
    return cursor;
}
// The point under the head is the hot spot.
NSCursor* pin_cursor() {
    static NSCursor* const cursor = drawn_cursor(NSMakePoint(12, 22), ^{
        NSBezierPath* pin = [NSBezierPath bezierPath];
        [pin moveToPoint:NSMakePoint(12, 22)];
        [pin curveToPoint:NSMakePoint(5.5, 8.5) controlPoint1:NSMakePoint(11, 16) controlPoint2:NSMakePoint(5.5, 13)];
        [pin curveToPoint:NSMakePoint(18.5, 8.5) controlPoint1:NSMakePoint(5.5, -0.2) controlPoint2:NSMakePoint(18.5, -0.2)];
        [pin curveToPoint:NSMakePoint(12, 22) controlPoint1:NSMakePoint(18.5, 13) controlPoint2:NSMakePoint(13, 16)];
        [pin closePath];
        fill_with_rim(pin);
        [NSColor.whiteColor setFill];
        [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(9.5, 6, 5, 5)] fill];
    });
    return cursor;
}

NSCursor* macos_cursor(CursorShape shape) {
    switch (shape) {
        case CursorShape::Arrow: return [NSCursor arrowCursor];
        case CursorShape::Text: return [NSCursor IBeamCursor];
        case CursorShape::Hand: return [NSCursor pointingHandCursor];
        case CursorShape::ResizeHorizontal: return [NSCursor columnResizeCursor];
        case CursorShape::ResizeVertical: return [NSCursor rowResizeCursor];
        case CursorShape::ResizeDiagNWSE:
            return [NSCursor frameResizeCursorFromPosition:NSCursorFrameResizePositionTopLeft
                                              inDirections:NSCursorFrameResizeDirectionsAll];
        case CursorShape::ResizeDiagNESW:
            return [NSCursor frameResizeCursorFromPosition:NSCursorFrameResizePositionTopRight
                                              inDirections:NSCursorFrameResizeDirectionsAll];
        case CursorShape::Move: return [NSCursor openHandCursor];
        case CursorShape::NotAllowed: return [NSCursor operationNotAllowedCursor];
        case CursorShape::Crosshair: return [NSCursor crosshairCursor];
        case CursorShape::Pen: return pen_cursor();
        case CursorShape::Pin: return pin_cursor();
        case CursorShape::Count: return [NSCursor arrowCursor];
    }
    return [NSCursor arrowCursor];
}
// The pointer without a held button lies where the system resizes the window and shows its own pointer: the outer 3 points of the content and 8 beside it.
bool on_resize_frame(const WindowRecord* r) {
    if ((r->window.styleMask & NSWindowStyleMaskResizable) == 0 || NSEvent.pressedMouseButtons != 0) return false;
    const NSPoint p = [r->view convertPoint:r->window.mouseLocationOutsideOfEventStream fromView:nil];
    const NSSize s = r->view.bounds.size;
    if (p.x < -8 || p.y < -8 || p.x > s.width + 8 || p.y > s.height + 8) return false;
    return p.x <= 3 || p.y <= 3 || p.x >= s.width - 3 || p.y >= s.height - 3;
}

WindowRecord* record(WindowId id) {
    auto it = g_windows.find(id);
    return it == g_windows.end() ? nullptr : it->second;
}
// The window the view is in: its own, or for a hosted view the host's (nil while the host is in none).
NSWindow* win(const WindowRecord* r) { return r->hosted ? r->view.window : r->window; }
// A hosted view's pixels per point: its window's, else the main display's.
CGFloat hosted_scale(const WindowRecord* r) {
    if (!r->high_dpi) return 1.0;
    if (NSWindow* w = r->view.window; w != nil) return w.backingScaleFactor > 0 ? w.backingScaleFactor : 1.0;
    return NSScreen.mainScreen != nil ? NSScreen.mainScreen.backingScaleFactor : 1.0;
}
// A hosted view follows its host: the drawable takes the view's size and scale, and a change is a WindowResize (and WindowDpiChanged).
void hosted_follow(WindowRecord* r, WindowId id) {
    const CGFloat scale = hosted_scale(r);
    const NSSize s = r->view.bounds.size;
    const auto w = static_cast<std::uint32_t>(std::max<CGFloat>(0.0, std::round(s.width * scale)));
    const auto h = static_cast<std::uint32_t>(std::max<CGFloat>(0.0, std::round(s.height * scale)));
    const bool rescaled = scale != r->scale;
    if (!rescaled && w == r->hosted_width && h == r->hosted_height) return;
    r->scale = scale;
    r->hosted_width = w;
    r->hosted_height = h;
    r->layer.contentsScale = scale;
    r->layer.drawableSize = CGSizeMake(w, h);
    Event ev; ev.type = EventType::WindowResize; ev.window = id; ev.width = w; ev.height = h; ev.dpi_scale = static_cast<float>(scale);
    push(ev);
    if (rescaled) { Event d; d.type = EventType::WindowDpiChanged; d.window = id; d.dpi_scale = static_cast<float>(scale); push(d); }
}
// The host let the view go (removed it or went away itself): one WindowClose, as the close button of an own window sends.
void hosted_check(WindowRecord* r, WindowId id) {
    if (!r->hosted || r->host_gone) return;
    NSView* host = r->host;
    if (host != nil && r->view.superview == host) return;
    r->host_gone = true;
    Event ev; ev.type = EventType::WindowClose; ev.window = id;
    push(ev);
}
// The tablets by the device id their events carry; maker and model come with the pen's arrival alone.
std::unordered_map<NSUInteger, std::uint32_t> g_tablets;
std::uint32_t tablet_of(NSUInteger device) {
    const auto known = g_tablets.find(device);
    return known != g_tablets.end() ? known->second : 0;
}
// The product's name as its USB or Bluetooth side tells it; empty when the system lists no such device.
std::string product_name(NSUInteger maker, NSUInteger model) {
    CFMutableDictionaryRef wanted = IOServiceMatching(kIOHIDDeviceKey);
    if (wanted == nullptr) return {};
    CFDictionarySetValue(wanted, CFSTR(kIOHIDVendorIDKey), (__bridge CFNumberRef)@(maker));
    CFDictionarySetValue(wanted, CFSTR(kIOHIDProductIDKey), (__bridge CFNumberRef)@(model));
    const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, wanted);  // takes the dictionary
    if (service == IO_OBJECT_NULL) return {};
    const CFTypeRef name = IORegistryEntryCreateCFProperty(service, CFSTR(kIOHIDProductKey), kCFAllocatorDefault, 0);
    IOObjectRelease(service);
    std::string out;
    if (name != nullptr && CFGetTypeID(name) == CFStringGetTypeID()) out = ((__bridge NSString*)name).UTF8String;
    if (name != nullptr) CFRelease(name);
    return out;
}
// A tablet pulled out sends no lift: a contact whose button is up for a quarter second ends where it was.
void tablet_check(WindowRecord* r, WindowId id) {
    if (!r->tablet.in_contact() || ([NSEvent pressedMouseButtons] & 1u) != 0) { r->tablet_up_ns = 0; return; }
    const std::int64_t now = monotonic_ns();
    if (r->tablet_up_ns == 0) { r->tablet_up_ns = now; return; }
    if (now - r->tablet_up_ns < 250'000'000) return;
    r->tablet_up_ns = 0;
    r->tablet_scratch.clear();
    r->tablet.lose(id, r->tablet_scratch);
    for (const Event& ev : r->tablet_scratch) push(ev);
}
// A point outside the view becomes the nearest one inside and the system cursor is put there; true when it was outside.
bool keep_cursor_inside(WindowRecord* r, NSPoint& p) {
    const NSRect b = r->view.bounds;
    const NSPoint in = NSMakePoint(std::clamp(p.x, NSMinX(b), NSMaxX(b) - 1), std::clamp(p.y, NSMinY(b), NSMaxY(b) - 1));
    if ((in.x == p.x && in.y == p.y) || NSScreen.screens.count == 0) return false;
    p = in;
    const NSPoint screen = [win(r) convertPointToScreen:[r->view convertPoint:in toView:nil]];
    CGWarpMouseCursorPosition(CGPointMake(screen.x, NSMaxY(NSScreen.screens[0].frame) - screen.y));
    CGAssociateMouseAndMouseCursorPosition(YES);  // else the warp holds the mouse events back for a quarter second
    return true;
}
}  // namespace
}  // namespace jage::platform

@implementation JageView
- (BOOL)acceptsFirstResponder { return YES; }
// The menu bar shows the program's shortcuts and never runs them: a chord reaches the window as a key, once, and the focused field first.
- (BOOL)performKeyEquivalent:(NSEvent*)e {
    if (!jage::platform::macos_menu_bar_installed() || e.type != NSEventTypeKeyDown) return [super performKeyEquivalent:e];
    const char* key = e.charactersIgnoringModifiers.lowercaseString.UTF8String;
    if (jage::platform::menu_bar_keeps_key(key != nullptr ? key : "", (e.modifierFlags & NSEventModifierFlagCommand) != 0)) return [super performKeyEquivalent:e];
    [self keyDown:e];
    return YES;
}
- (BOOL)acceptsFirstMouse:(NSEvent*)e { (void)e; const auto* r = jage::platform::record(self.windowId); return r != nullptr && r->click_through; }
- (BOOL)wantsUpdateLayer { return YES; }
- (BOOL)isFlipped { return YES; }
- (CALayer*)makeBackingLayer { return [CAMetalLayer layer]; }
- (void)keyDown:(NSEvent*)e {
    using namespace jage::platform;
    Event ev; ev.type = EventType::KeyDown; ev.window = self.windowId; ev.key = translate_key(e.keyCode); ev.printed = printed_key(ev.key); ev.repeat = e.isARepeat; ev.mods = translate_mods(e.modifierFlags);
    push(ev);
    if (ev.mods.super || ev.mods.control) return;  // a shortcut types nothing
    NSString* chars = e.characters;
    const NSUInteger len = chars.length;
    if (len > 0) {
        static_assert(sizeof(unichar) == sizeof(std::uint16_t));
        std::uint16_t stack[64];
        std::vector<std::uint16_t> heap;
        std::uint16_t* dst = stack;
        if (len > 64) { heap.resize(len); dst = heap.data(); }
        [chars getCharacters:reinterpret_cast<unichar*>(dst) range:NSMakeRange(0, len)];
        backend::queue_utf16_text(self.windowId, std::span<const std::uint16_t>(dst, len), true);
    }
}
- (void)keyUp:(NSEvent*)e {
    using namespace jage::platform;
    Event ev; ev.type = EventType::KeyUp; ev.window = self.windowId; ev.key = translate_key(e.keyCode); ev.printed = printed_key(ev.key); ev.mods = translate_mods(e.modifierFlags);
    push(ev);
}
- (void)flagsChanged:(NSEvent*)e {
    using namespace jage::platform;
    const Key k = translate_key(e.keyCode);
    if (k == Key::Unknown) return;
    const NSEventModifierFlags flag = modifier_flag(k), flags = e.modifierFlags, own = device_flag(k);
    if (flag == 0) { backend::ask_keyboard(); return; }  // the system's own event carries code 0, which is the A key: it names no key
    // the pair's own flags say which key; without them the kind's flag off means up, and on, the key toggles from what is held
    const bool held = g_modifiers_held[static_cast<int>(k)];
    bool down = (own & flags) != 0;
    if (own == 0 || (flags & kDeviceFlags) == 0) {
        down = (flags & flag) != 0 && !held;
        if (!down && !held) return;
    }
    g_modifiers_held[static_cast<int>(k)] = down;
    Event ev; ev.type = down ? EventType::KeyDown : EventType::KeyUp; ev.window = self.windowId; ev.key = k; ev.mods = translate_mods(flags);
    push(ev);
    // a key released while Command was down may have sent its key-up to the system (a screenshot shortcut): ask the keyboard
    if (flag == NSEventModifierFlagCommand && !down) backend::ask_keyboard();
}
- (void)tabletProximity:(NSEvent*)e {
    using namespace jage::platform;
    WindowRecord* r = record(self.windowId);
    if (r == nullptr) return;
    macos::TabletProximitySample s;
    s.device_id = static_cast<std::uint32_t>(e.deviceID);
    s.pointing_device_type = static_cast<std::uint32_t>(e.pointingDeviceType);
    s.entering = e.isEnteringProximity;
    if (s.entering) {
        const std::string key = usb_key(static_cast<std::uint32_t>(e.vendorID), static_cast<std::uint32_t>(e.tabletID));
        g_tablets[e.deviceID] = pen_tablet(key, product_name(e.vendorID, e.tabletID));
    }
    s.tablet = tablet_of(e.deviceID);
    NSEvent.mouseCoalescingEnabled = !s.entering;  // a pen's every point arrives, not the last one of each frame
    s.mods = translate_mods(e.modifierFlags);
    if (e.window != nil) {
        const NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
        s.x = static_cast<float>(p.x);
        s.y = static_cast<float>(p.y);
        s.has_position = true;
    }
    r->tablet_scratch.clear();
    r->tablet.proximity(s, self.windowId, r->tablet_scratch);
    for (const Event& ev : r->tablet_scratch) push(ev);
}
- (void)tabletPoint:(NSEvent*)e {
    using namespace jage::platform;
    WindowRecord* r = record(self.windowId);
    if (r == nullptr) return;
    const NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    macos::TabletPointSample s;
    s.action = r->tablet.in_contact() ? macos::TabletAction::Drag : macos::TabletAction::Hover;
    s.device_id = static_cast<std::uint32_t>(e.deviceID);
    s.tablet = tablet_of(e.deviceID);
    s.x = static_cast<float>(p.x);
    s.y = static_cast<float>(p.y);
    s.pressure = static_cast<float>(e.pressure);
    s.tilt_x = static_cast<float>(e.tilt.x);
    s.tilt_y = static_cast<float>(e.tilt.y);
    s.button_mask = static_cast<std::uint32_t>(e.buttonMask);
    s.turn = e.rotation;
    s.mods = translate_mods(e.modifierFlags);
    r->tablet_scratch.clear();
    r->tablet.point(s, self.windowId, r->tablet_scratch);
    for (const Event& ev : r->tablet_scratch) push(ev);
}
- (void)mouseEvent:(NSEvent*)e type:(jage::platform::EventType)type button:(jage::platform::MouseButton)b {
    using namespace jage::platform;
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    WindowRecord* r = record(self.windowId);
    if (r != nullptr) {
        const NSEventSubtype sub = e.subtype;
        if (sub == NSEventSubtypeTabletProximity) {
            [self tabletProximity:e];
            if (type == EventType::MouseDown && b == MouseButton::Left && r->tablet.in_proximity()) {
                macos::TabletPointSample s;
                s.action = macos::TabletAction::Down;
                s.device_id = static_cast<std::uint32_t>(e.deviceID);
                s.tablet = tablet_of(e.deviceID);
                s.x = static_cast<float>(p.x);
                s.y = static_cast<float>(p.y);
                s.has_pressure = false;
                s.mods = translate_mods(e.modifierFlags);
                r->tablet_scratch.clear();
                r->tablet.point(s, self.windowId, r->tablet_scratch);
                for (const Event& ev : r->tablet_scratch) push(ev);
            }
            return;
        }
        if (sub == NSEventSubtypeTabletPoint) {
            macos::TabletPointSample s;
            s.x = static_cast<float>(p.x);
            s.y = static_cast<float>(p.y);
            s.mods = translate_mods(e.modifierFlags);
            s.device_id = static_cast<std::uint32_t>(e.deviceID);
            s.tablet = tablet_of(e.deviceID);
            const bool has_pressure = (e.type != NSEventTypeMouseMoved);
            s.has_pressure = has_pressure;
            s.pressure = has_pressure ? static_cast<float>(e.pressure) : 0.0f;
            s.tilt_x = static_cast<float>(e.tilt.x);
            s.tilt_y = static_cast<float>(e.tilt.y);
            s.button_mask = static_cast<std::uint32_t>(e.buttonMask);
            s.turn = e.rotation;
            if (b == MouseButton::Left) {
                if (type == EventType::MouseDown) s.action = macos::TabletAction::Down;
                else if (type == EventType::MouseUp) s.action = macos::TabletAction::Up;
                else s.action = (e.type == NSEventTypeLeftMouseDragged || r->tablet.in_contact()) ? macos::TabletAction::Drag : macos::TabletAction::Hover;
            } else if (type == EventType::MouseMove) {
                s.action = r->tablet.in_contact() ? macos::TabletAction::Drag : macos::TabletAction::Hover;
                (b == MouseButton::Right ? s.barrel_hint : s.upper_hint) = true;
            } else {
                s.action = macos::TabletAction::ButtonChange;
                (b == MouseButton::Right ? s.barrel_hint : s.upper_hint) = type == EventType::MouseDown;
            }
            r->tablet_scratch.clear();
            r->tablet.point(s, self.windowId, r->tablet_scratch);
            for (const Event& ev : r->tablet_scratch) push(ev);
            return;
        }
    }
    if (type == EventType::MouseMove && r != nullptr && r->confined && !r->captured && win(r).isKeyWindow) (void)keep_cursor_inside(r, p);
    Event ev; ev.type = type; ev.window = self.windowId; ev.button = b; ev.pointer_kind = PointerKind::Mouse;
    ev.pressure = (type == EventType::MouseDown || (type == EventType::MouseMove && ([NSEvent pressedMouseButtons] & 1u) != 0)) ? 1.0f : 0.0f;
    ev.x = static_cast<float>(p.x); ev.y = static_cast<float>(p.y); ev.mods = translate_mods(e.modifierFlags);
    if (type == EventType::MouseMove && r != nullptr && r->captured) {
        if (std::exchange(r->capture_began, false)) return;
        ev.x = static_cast<float>(e.deltaX);
        ev.y = static_cast<float>(e.deltaY);
    }
    push(ev);
}
- (void)mouseDown:(NSEvent*)e { self.leftPress = e; [self mouseEvent:e type:jage::platform::EventType::MouseDown button:jage::platform::MouseButton::Left]; }
- (void)mouseUp:(NSEvent*)e { self.leftPress = nil; [self mouseEvent:e type:jage::platform::EventType::MouseUp button:jage::platform::MouseButton::Left]; }
- (void)rightMouseDown:(NSEvent*)e { [self mouseEvent:e type:jage::platform::EventType::MouseDown button:jage::platform::MouseButton::Right]; }
- (void)rightMouseUp:(NSEvent*)e { [self mouseEvent:e type:jage::platform::EventType::MouseUp button:jage::platform::MouseButton::Right]; }
- (void)otherMouseDown:(NSEvent*)e { [self mouseEvent:e type:jage::platform::EventType::MouseDown button:(e.buttonNumber == 2 ? jage::platform::MouseButton::Middle : e.buttonNumber == 3 ? jage::platform::MouseButton::Button4 : jage::platform::MouseButton::Button5)]; }
- (void)otherMouseUp:(NSEvent*)e { [self mouseEvent:e type:jage::platform::EventType::MouseUp button:(e.buttonNumber == 2 ? jage::platform::MouseButton::Middle : e.buttonNumber == 3 ? jage::platform::MouseButton::Button4 : jage::platform::MouseButton::Button5)]; }
- (void)mouseMoved:(NSEvent*)e {
    jage::platform::WindowRecord* r = jage::platform::record(self.windowId);
    if (r != nullptr && r->captured && std::exchange(r->captured_move, e.timestamp) == e.timestamp) return;
    [self showCursor];
    [self mouseEvent:e type:jage::platform::EventType::MouseMove button:jage::platform::MouseButton::Left];
}
- (void)mouseDragged:(NSEvent*)e { self.leftPress = e; [self showCursor]; [self mouseEvent:e type:jage::platform::EventType::MouseMove button:jage::platform::MouseButton::Left]; }
- (void)rightMouseDragged:(NSEvent*)e { [self mouseEvent:e type:jage::platform::EventType::MouseMove button:jage::platform::MouseButton::Right]; }
- (void)otherMouseDragged:(NSEvent*)e { [self mouseEvent:e type:jage::platform::EventType::MouseMove button:(e.buttonNumber == 2 ? jage::platform::MouseButton::Middle : e.buttonNumber == 3 ? jage::platform::MouseButton::Button4 : jage::platform::MouseButton::Button5)]; }
- (void)mouseEntered:(NSEvent*)e { jage::platform::Event ev; ev.type = jage::platform::EventType::MouseEnter; ev.window = self.windowId; ev.pointer_kind = jage::platform::PointerKind::Mouse; ev.pressure = 0.0f; jage::platform::push(ev); }
- (void)mouseExited:(NSEvent*)e {
    using namespace jage::platform;
    // a confined cursor that got out is put back: the pointer did not leave
    if (WindowRecord* r = record(self.windowId); r != nullptr && r->confined && win(r).isKeyWindow) {
        NSPoint p = [self convertPoint:win(r).mouseLocationOutsideOfEventStream fromView:nil];
        if (keep_cursor_inside(r, p)) return;
    }
    Event ev; ev.type = EventType::MouseLeave; ev.window = self.windowId; ev.pointer_kind = PointerKind::Mouse; ev.pressure = 0.0f; push(ev);
}
- (void)scrollWheel:(NSEvent*)e {
    jage::platform::Event ev; ev.type = jage::platform::EventType::MouseScroll; ev.window = self.windowId;
    ev.pointer_kind = jage::platform::PointerKind::Mouse; ev.pressure = 0.0f;
    const float s = e.hasPreciseScrollingDeltas ? 0.1f : 1.0f;
    ev.x = static_cast<float>(e.scrollingDeltaX) * s; ev.y = static_cast<float>(e.scrollingDeltaY) * s; ev.mods = jage::platform::translate_mods(e.modifierFlags);
    jage::platform::push(ev);
}
// Trackpad fingers: the normalized position is mapped over the view; each finger keeps one id from touch to lift.
- (void)touchesEvent:(NSEvent*)e phase:(NSTouchPhase)phase type:(jage::platform::EventType)type {
    using namespace jage::platform;
    for (NSTouch* t in [e touchesMatchingPhase:phase inView:self]) {
        NSNumber* known = self.fingers[t.identity];
        if (known == nil) {
            if (type != EventType::TouchBegan) continue;
            known = @(self.nextFinger++);
            self.fingers[t.identity] = known;
        }
        Event ev; ev.type = type; ev.window = self.windowId; ev.touch = known.unsignedIntValue; ev.indirect = t.type == NSTouchTypeIndirect;
        ev.x = static_cast<float>(t.normalizedPosition.x * self.bounds.size.width); ev.y = static_cast<float>((1.0 - t.normalizedPosition.y) * self.bounds.size.height);
        if (type == EventType::TouchEnded || type == EventType::TouchCancelled) [self.fingers removeObjectForKey:t.identity];
        push(ev);
    }
}
- (void)touchesBeganWithEvent:(NSEvent*)e { [self touchesEvent:e phase:NSTouchPhaseBegan type:jage::platform::EventType::TouchBegan]; }
- (void)touchesMovedWithEvent:(NSEvent*)e { [self touchesEvent:e phase:NSTouchPhaseMoved type:jage::platform::EventType::TouchMoved]; }
- (void)touchesEndedWithEvent:(NSEvent*)e { [self touchesEvent:e phase:NSTouchPhaseEnded type:jage::platform::EventType::TouchEnded]; }
- (void)touchesCancelledWithEvent:(NSEvent*)e { [self touchesEvent:e phase:NSTouchPhaseCancelled type:jage::platform::EventType::TouchCancelled]; }
// Files dragged in from another program (desktop.hpp): the events follow the pointer, the last set_file_drops answers the other side.
- (NSDragOperation)fileDrag:(id<NSDraggingInfo>)info type:(jage::platform::EventType)type {
    using namespace jage::platform;
    const WindowRecord* r = record(self.windowId);
    if (r == nullptr || r->file_drops == FileDrops::Off || info.draggingSource != nil) return NSDragOperationNone;  // a drag of this program's own files out
    const NSPoint p = [self convertPoint:info.draggingLocation fromView:nil];
    Event ev; ev.type = type; ev.window = self.windowId; ev.x = static_cast<float>(p.x); ev.y = static_cast<float>(p.y); ev.mods = translate_mods(NSEvent.modifierFlags);
    push(ev);
    return r->file_drops == FileDrops::Accept ? NSDragOperationCopy : NSDragOperationNone;
}
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)info {
    if (info.draggingSource != nil) return NSDragOperationNone;
    std::vector<std::string> files;
    for (NSURL* url in [info.draggingPasteboard readObjectsForClasses:@[[NSURL class]] options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}]) if (url.path != nil) files.emplace_back(url.path.UTF8String);
    jage::platform::set_dragged_files(std::move(files));
    return [self fileDrag:info type:jage::platform::EventType::FileDragMove];
}
- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)info { return [self fileDrag:info type:jage::platform::EventType::FileDragMove]; }
- (BOOL)wantsPeriodicDraggingUpdates { return YES; }
- (void)draggingExited:(id<NSDraggingInfo>)info {
    if (info != nil && info.draggingSource != nil) return;
    jage::platform::Event ev; ev.type = jage::platform::EventType::FileDragLeave; ev.window = self.windowId; jage::platform::push(ev);
}
- (BOOL)prepareForDragOperation:(id<NSDraggingInfo>)info { (void)info; return YES; }
// Files dragged out (desktop.hpp): other programs may copy them and nothing else, this program's windows take none of it.
- (NSDragOperation)draggingSession:(NSDraggingSession*)session sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    (void)session;
    return context == NSDraggingContextOutsideApplication ? NSDragOperationCopy : NSDragOperationNone;
}
- (void)draggingSession:(NSDraggingSession*)session endedAtPoint:(NSPoint)screenPoint operation:(NSDragOperation)operation {
    (void)session; (void)operation;
    // the view gets no mouseUp for the press the drag began with
    self.leftPress = nil;
    const NSPoint p = [self convertPoint:[self.window convertPointFromScreen:screenPoint] fromView:nil];
    jage::platform::Event ev; ev.type = jage::platform::EventType::MouseUp; ev.window = self.windowId; ev.button = jage::platform::MouseButton::Left; ev.pointer_kind = jage::platform::PointerKind::Mouse;
    ev.pressure = 0.0f; ev.x = static_cast<float>(p.x); ev.y = static_cast<float>(p.y); ev.mods = jage::platform::translate_mods(NSEvent.modifierFlags);
    jage::platform::push(ev);
}
- (BOOL)performDragOperation:(id<NSDraggingInfo>)info { return [self fileDrag:info type:jage::platform::EventType::FileDrop] != NSDragOperationNone; }
- (void)cursorUpdate:(NSEvent*)event { (void)event; [self showCursor]; }
// The window's shape, unless the program hides or holds the pointer.
- (void)showCursor {
    jage::platform::WindowRecord* r = jage::platform::record(self.windowId);
    if (r == nullptr || r->captured || jage::platform::g_cursor_hide_count > 0) return;
    bool vis = true;
    if (jage::platform::cursor_mode(self.windowId, &vis) == jage::platform::CursorMode::Locked || !vis) return;
    NSCursor* const shape = jage::platform::macos_cursor(r->cursor_shape);
    if (NSCursor.currentCursor != shape && !jage::platform::on_resize_frame(r)) [shape set];
}
- (void)resetCursorRects {
    if (jage::platform::WindowRecord* r = jage::platform::record(self.windowId); r != nullptr) {
        [self addCursorRect:self.bounds cursor:jage::platform::macos_cursor(r->cursor_shape)];
    }
}
// A hosted view follows its host's size, scale and keeping (manual 04, "Hosted windows").
- (void)setFrameSize:(NSSize)size {
    [super setFrameSize:size];
    if (jage::platform::WindowRecord* r = jage::platform::record(self.windowId); r != nullptr && r->hosted) jage::platform::hosted_follow(r, self.windowId);
}
- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    if (jage::platform::WindowRecord* r = jage::platform::record(self.windowId); r != nullptr && r->hosted) jage::platform::hosted_follow(r, self.windowId);
}
- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    jage::platform::WindowRecord* r = jage::platform::record(self.windowId);
    if (r == nullptr || !r->hosted) return;
    if (self.window != nil) [self.window makeFirstResponder:self];
    jage::platform::hosted_follow(r, self.windowId);
}
- (void)viewDidMoveToSuperview {
    [super viewDidMoveToSuperview];
    if (jage::platform::WindowRecord* r = jage::platform::record(self.windowId); r != nullptr) jage::platform::hosted_check(r, self.windowId);
}
- (void)updateTrackingAreas {
    for (NSTrackingArea* a in self.trackingAreas) [self removeTrackingArea:a];
    const jage::platform::WindowRecord* hr = jage::platform::record(self.windowId);
    const NSTrackingAreaOptions active = hr != nullptr && hr->hosted ? NSTrackingActiveAlways : NSTrackingActiveInKeyWindow;
    [self addTrackingArea:[[NSTrackingArea alloc] initWithRect:self.bounds options:(NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingCursorUpdate | active | NSTrackingInVisibleRect) owner:self userInfo:nil]];
    [super updateTrackingAreas];
}
@end

@implementation JageWindowDelegate
- (BOOL)windowShouldClose:(NSWindow*)sender { jage::platform::Event ev; ev.type = jage::platform::EventType::WindowClose; ev.window = self.windowId; jage::platform::push(ev); return NO; }
- (void)windowDidResize:(NSNotification*)n {
    using namespace jage::platform;
    WindowRecord* r = record(self.windowId);
    if (r == nullptr) return;
    const CGFloat scale = r->high_dpi ? r->window.backingScaleFactor : 1.0;
    const NSSize s = r->view.bounds.size;
    r->scale = scale;
    r->layer.contentsScale = scale;
    r->layer.drawableSize = CGSizeMake(s.width * scale, s.height * scale);
    Event ev; ev.type = EventType::WindowResize; ev.window = self.windowId; ev.width = static_cast<std::uint32_t>(s.width * scale); ev.height = static_cast<std::uint32_t>(s.height * scale); ev.dpi_scale = static_cast<float>(scale);
    push(ev);
}
- (void)windowDidChangeBackingProperties:(NSNotification*)n { [self windowDidResize:n]; jage::platform::Event ev; ev.type = jage::platform::EventType::WindowDpiChanged; ev.window = self.windowId; ev.dpi_scale = jage::platform::dpi_scale(self.windowId); jage::platform::push(ev); }
- (void)windowDidBecomeKey:(NSNotification*)n {
    jage::platform::g_focus.became_key(self.windowId);
}
- (void)windowDidResignKey:(NSNotification*)n {
    jage::platform::g_focus.resigned(self.windowId);
    if (jage::platform::WindowRecord* r = jage::platform::record(self.windowId); r != nullptr) r->tablet.blur();
    std::fill(std::begin(jage::platform::g_modifiers_held), std::end(jage::platform::g_modifiers_held), false);  // their ups go to the window that takes the keys
    jage::platform::backend::window_deactivated(self.windowId);
    jage::platform::Event ev; ev.type = jage::platform::EventType::WindowBlur; ev.window = self.windowId; ev.pen_stays = true; jage::platform::push(ev);
}
- (void)windowDidMove:(NSNotification*)n {
    jage::platform::Event ev;
    ev.type = jage::platform::EventType::WindowMoved;
    ev.window = self.windowId;
    if (jage::platform::WindowRecord* r = jage::platform::record(self.windowId); r != nullptr) {
        const CGFloat primary_h = NSScreen.screens.count > 0 ? NSScreen.screens.firstObject.frame.size.height : 0.0;
        const NSRect f = r->window.frame;
        ev.x = static_cast<float>(f.origin.x);
        ev.y = static_cast<float>(primary_h - (f.origin.y + f.size.height));
    }
    jage::platform::push(ev);
}
- (void)windowDidMiniaturize:(NSNotification*)n { jage::platform::Event ev; ev.type = jage::platform::EventType::WindowMinimize; ev.window = self.windowId; jage::platform::push(ev); }
- (void)windowDidDeminiaturize:(NSNotification*)n { jage::platform::Event ev; ev.type = jage::platform::EventType::WindowRestore; ev.window = self.windowId; jage::platform::push(ev); }
@end

// A quit from the Dock, the app menu or AppleScript becomes a Quit event: the host tears down itself, never exit() under live game code.
// The quit Apple event is suspended, and its sender hears no answer until the host ends or refuses: a logout waits and is not cancelled.
@interface JageAppDelegate : NSObject <NSApplicationDelegate>
- (void)quitEvent:(NSAppleEventDescriptor*)event withReplyEvent:(NSAppleEventDescriptor*)reply;
- (void)openDocumentsEvent:(NSAppleEventDescriptor*)event withReplyEvent:(NSAppleEventDescriptor*)reply;
@end

namespace {
std::atomic<bool> g_terminate_pending{false};
std::vector<NSAppleEventManagerSuspensionID> g_quit_events;  // main thread: the suspended quit events
std::mutex g_opened_documents_mutex;
std::vector<std::string> g_opened_documents;

NSURL* file_url_from_descriptor(NSAppleEventDescriptor* desc) {
    if (desc == nil) return nil;
    NSAppleEventDescriptor* coerced = [desc coerceToDescriptorType:typeFileURL];
    if (coerced == nil) return nil;
    NSData* data = coerced.data;
    if (data == nil || data.length == 0) return nil;
    NSString* text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    if (text == nil || text.length == 0) return nil;
    return [NSURL URLWithString:text];
}

void record_opened_urls(NSArray<NSURL*>* urls, bool wake) {
    if (urls == nil || urls.count == 0) return;
    bool added = false;
    {
        const std::lock_guard lock(g_opened_documents_mutex);
        for (NSURL* url in urls) {
            if (url == nil || !url.isFileURL) continue;
            NSString* path = url.path;
            if (path == nil || path.length == 0) continue;
            const char* utf8 = path.UTF8String;
            if (utf8 == nullptr || utf8[0] == '\0') continue;
            g_opened_documents.emplace_back(utf8);
            added = true;
        }
    }
    if (added && wake) jage::platform::native_wake();
}

// The quit Apple event names why: a shutdown, a restart and a logout end the session, a quit of the user does not.
bool quit_event_ends_session(NSAppleEventDescriptor* event) {
    NSAppleEventDescriptor* reason = [event attributeDescriptorForKeyword:kAEQuitReason];
    if (reason == nil) reason = [event paramDescriptorForKeyword:kAEQuitReason];
    return reason != nil && jage::platform::quit_reason_ends_session(static_cast<std::uint32_t>([reason enumCodeValue]));
}

void answer_quit_events(bool refused) {
    NSAppleEventManager* manager = [NSAppleEventManager sharedAppleEventManager];
    for (const NSAppleEventManagerSuspensionID id : std::exchange(g_quit_events, {})) {
        NSAppleEventDescriptor* reply = [manager replyAppleEventForSuspensionID:id];
        if (refused && reply.descriptorType != typeNull) [reply setParamDescriptor:[NSAppleEventDescriptor descriptorWithInt32:userCanceledErr] forKeyword:keyErrorNumber];
        [manager resumeWithSuspensionID:id];
    }
}

void request_terminate(bool session_ends) {
    g_terminate_pending.store(true);
    if (NSWindow* modal = NSApp.modalWindow; modal != nil) {
        if ([modal.identifier isEqualToString:@(jage::platform::kQuitQuestionWindow)]) return;  // the person is being asked already
        [NSApp stopModalWithCode:NSModalResponseCancel];
    }
    if (session_ends) jage::platform::announce_session_end();
    else {
        jage::platform::Event ev;
        ev.type = jage::platform::EventType::Quit;
        jage::platform::push(ev);
    }
    jage::platform::native_wake();  // an Apple event alone ends no wait
}
}  // namespace

namespace jage::platform {
namespace {
void restore_a_minimised_window() {
    NSWindow* minimised = nil;
    for (const auto& [id, r] : g_windows) {
        (void)id;
        if (r->window.isVisible && !r->window.isMiniaturized) return;
        if (r->window.isMiniaturized && minimised == nil) minimised = r->window;
    }
    if (minimised != nil) [minimised deminiaturize:nil];
}
}  // namespace
namespace detail {
// Before another program runs in this process: its icon leaves the Dock, where nothing would answer for it.
void leave_dock() noexcept {
    if (NSApp != nil) (void)[NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
}
}  // namespace detail
}  // namespace jage::platform

@implementation JageAppDelegate
// terminate: of the menu. NSTerminateLater would hold AppKit in a loop of its own inside poll_events, where nobody reads the Quit event.
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
    (void)sender;
    request_terminate(false);
    return NSTerminateCancel;
}
- (void)quitEvent:(NSAppleEventDescriptor*)event withReplyEvent:(NSAppleEventDescriptor*)reply {
    (void)reply;
    const bool session_ends = quit_event_ends_session(event);
    if (const NSAppleEventManagerSuspensionID id = [[NSAppleEventManager sharedAppleEventManager] suspendCurrentAppleEvent]; id != nullptr) g_quit_events.push_back(id);
    request_terminate(session_ends);
}
- (void)application:(NSApplication*)sender openURLs:(NSArray<NSURL*>*)urls {
    (void)sender;
    record_opened_urls(urls, jage::platform::g_running);
}
- (void)openDocumentsEvent:(NSAppleEventDescriptor*)event withReplyEvent:(NSAppleEventDescriptor*)reply {
    (void)reply;
    NSAppleEventDescriptor* direct = [event paramDescriptorForKeyword:keyDirectObject];
    if (direct == nil) return;
    NSMutableArray<NSURL*>* urls = [NSMutableArray array];
    if (direct.descriptorType == typeAEList) {
        const NSInteger count = direct.numberOfItems;
        for (NSInteger i = 1; i <= count; ++i) {
            NSURL* url = file_url_from_descriptor([direct descriptorAtIndex:i]);
            if (url != nil) [urls addObject:url];
        }
    } else {
        NSURL* url = file_url_from_descriptor(direct);
        if (url != nil) [urls addObject:url];
    }
    record_opened_urls(urls, jage::platform::g_running);
}
- (void)applicationDidResignActive:(NSNotification*)n {
    (void)n;
    jage::platform::backend::application_deactivated();
}
// Activated by another program or Cmd+Tab with every window in the Dock: one of them comes back, as a Dock click brings it.
- (void)applicationDidBecomeActive:(NSNotification*)n {
    (void)n;
    jage::platform::restore_a_minimised_window();
    if (auto* r = jage::platform::record(jage::platform::g_focus.pending())) jage::platform::finish_first_show(r);
}
@end

namespace jage::platform {
bool refuse_quit() noexcept {
    if (!g_terminate_pending.exchange(false)) return false;
    @autoreleasepool { answer_quit_events(true); }
    return true;
}
std::vector<std::string> take_opened_documents() {
    const std::lock_guard lock(g_opened_documents_mutex);
    return std::exchange(g_opened_documents, {});
}
}  // namespace jage::platform

namespace jage::platform {

// Peeks without dequeuing, so the run loop serves its sources while it waits and poll_events sends the event.
void native_wait(double timeout_seconds) {
    @autoreleasepool {
        (void)[NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:timeout_seconds] inMode:NSDefaultRunLoopMode dequeue:NO];
    }
}
// postEvent:atStart: may be called from any thread; the application-defined event only ends the wait.
void native_wake() noexcept {
    @autoreleasepool {
        NSEvent* e = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0];
        if (e != nil) [NSApp postEvent:e atStart:NO];
    }
}

// Quit goes to the application delegate as terminate:.
NSMenu* build_app_menu(NSString* name) {
    NSMenu* bar = [[NSMenu alloc] initWithTitle:@""];
    NSMenu* app = [[NSMenu alloc] initWithTitle:name];
    [app addItemWithTitle:[@"Hide " stringByAppendingString:name] action:@selector(hide:) keyEquivalent:@"h"];
    NSMenuItem* others = [app addItemWithTitle:@"Hide Others" action:@selector(hideOtherApplications:) keyEquivalent:@"h"];
    others.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagOption;
    [app addItemWithTitle:@"Show All" action:@selector(unhideAllApplications:) keyEquivalent:@""];
    [app addItem:[NSMenuItem separatorItem]];
    [app addItemWithTitle:[@"Quit " stringByAppendingString:name] action:@selector(terminate:) keyEquivalent:@"q"];
    NSMenu* window = [[NSMenu alloc] initWithTitle:@"Window"];
    [window addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [window addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
    [bar addItemWithTitle:name action:nil keyEquivalent:@""].submenu = app;
    [bar addItemWithTitle:@"Window" action:nil keyEquivalent:@""].submenu = window;
    return bar;
}

std::vector<AppMenuItem> application_menu_items(std::string_view name) {
    std::vector<AppMenuItem> out;
    @autoreleasepool {
        NSString* text = [[NSString alloc] initWithBytes:name.data() length:name.size() encoding:NSUTF8StringEncoding];
        NSMenu* bar = build_app_menu(text != nil ? text : @"");
        for (NSMenuItem* item in bar.itemArray.firstObject.submenu.itemArray)
            if (!item.isSeparatorItem) out.push_back(AppMenuItem{item.title.UTF8String, item.keyEquivalent.UTF8String});
    }
    return out;
}

bool g_app_icon_applied = false;

AppIdentity app_identity() {
    AppIdentity out;
    @autoreleasepool {
        NSString* bid = NSBundle.mainBundle.bundleIdentifier;
        if (bid != nil && bid.UTF8String != nullptr) out.bundle_id = bid.UTF8String;
        if (NSApp != nil) {
            NSMenuItem* first = NSApp.mainMenu.itemArray.firstObject;
            NSString* title = first != nil ? (first.submenu != nil && first.submenu.title.length > 0 ? first.submenu.title : first.title) : nil;
            if (title != nil && title.UTF8String != nullptr) out.menu_title = title.UTF8String;
            const NSApplicationActivationPolicy pol = NSApp.activationPolicy;
            out.activation_policy = pol == NSApplicationActivationPolicyRegular ? "regular"
                                  : pol == NSApplicationActivationPolicyAccessory ? "accessory" : "prohibited";
            out.dock_icon_applied = g_app_icon_applied && NSApp.applicationIconImage != nil;
            for (const auto& [id, rec] : g_windows) {
                (void)id;
                if (rec != nullptr && rec->window != nil && rec->window.isRestorable) out.restorable_windows = true;
            }
            for (NSWindow* win in NSApp.windows) {
                if (!win.isVisible || [win.identifier isEqualToString:@(kStartWindow)]) continue;
                bool owned = false;
                for (const auto& [id, rec] : g_windows) {
                    (void)id;
                    if (rec != nullptr && rec->window == win) { owned = true; break; }
                }
                if (!owned) ++out.unexpected_windows;
            }
        }
    }
    return out;
}

// the engine runs in another application's process (a screensaver bundle): its application object, menu, icon and quit are the host's
bool guest_process() { return [NSBundle bundleForClass:[JageView class]] != NSBundle.mainBundle; }

bool init() {
    if (g_initialised) {
        g_running = g_has_display;
        if (g_running) { backend::set_native_wait(&native_wait, &native_wake); (void)backend::set_keyboard_probe(keyboard_probe()); }
        return g_has_display;
    }
    g_initialised = true;
    @autoreleasepool {
        [NSApplication sharedApplication];
        if (NSScreen.mainScreen == nil || NSApp == nil) { g_has_display = false; return false; }
        g_has_display = true;
        if (!guest_process()) {
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            // a game started from its application bundle has the menu bar under the bundle's name, and the bundle's own icon stays
            NSString* bundle_name = NSBundle.mainBundle.bundleIdentifier != nil ? [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleName"] : nil;
            if (!macos_menu_bar_installed()) {
                NSApp.mainMenu = build_app_menu(bundle_name.length != 0 ? bundle_name : @"JAGE");
                NSApp.windowsMenu = NSApp.mainMenu.itemArray.lastObject.submenu;
            }
            // the delegate before finishLaunching, so the documents of the launch reach application:openURLs:
            static JageAppDelegate* app_delegate = [[JageAppDelegate alloc] init];  // NSApp holds its delegate weakly
            NSApp.delegate = app_delegate;
            [NSApp finishLaunching];
            // the handlers after it, or AppKit puts its own in their place
            NSAppleEventManager* ae = [NSAppleEventManager sharedAppleEventManager];
            [ae setEventHandler:app_delegate andSelector:@selector(quitEvent:withReplyEvent:) forEventClass:kCoreEventClass andEventID:kAEQuitApplication];
            [ae setEventHandler:app_delegate andSelector:@selector(openDocumentsEvent:withReplyEvent:) forEventClass:kCoreEventClass andEventID:kAEOpenDocuments];
            if (bundle_name == nil) apply_app_icon();  // the dock shows the JAGE icon instead of the generic executable icon
        }
        backend::set_native_wait(&native_wait, &native_wake);
        apple_watch_gamepads();
        macos_watch_keyboard_layout();
    }
    g_running = g_has_display;
    if (g_running) (void)backend::set_keyboard_probe(keyboard_probe());
    return g_has_display;
}

void shutdown() noexcept {
    backend::release_all_secure_input();
    g_terminate_pending.store(false);
    {
        const std::lock_guard lock(g_opened_documents_mutex);
        g_opened_documents.clear();
    }
    @autoreleasepool { answer_quit_events(false); }
    for (auto& [id, r] : g_windows) { @autoreleasepool { if (r->hosted) [r->view removeFromSuperview]; [r->window close]; delete r; } }
    g_windows.clear();
    g_focus = {};
    g_app_icon_applied = false;
    if (!g_running) return;
    g_running = false;
    backend::set_native_wait(nullptr, nullptr);
    (void)backend::set_keyboard_probe({});
    apple_rest_gamepads();  // nothing polls the pads until the next init(): none stays held
}

bool apply_app_icon() {
    @autoreleasepool {
        if (!g_has_display) return false;  // before init() or headless: there is no application object to give an icon to
        NSImage* image = build_app_icon_image();
        if (image.representations.count == 0) return false;
        [NSApp setApplicationIconImage:image];
        g_app_icon_applied = true;
        return true;
    }
}

std::size_t app_icon_representations() noexcept {
    @autoreleasepool { return build_app_icon_image().representations.count; }
}

bool has_display() noexcept { return g_has_display; }

// A view that fills the host's view: the host's window, size and scale are the window's own (manual 04, "Hosted windows").
static WindowId create_hosted_window(const WindowDesc& desc) {
    NSView* host = (__bridge NSView*)desc.host;
    if (![host isKindOfClass:[NSView class]]) { core::emit(core::Severity::Error, "platform", "the host handle names no NSView"); return 0; }
    auto* r = new WindowRecord();
    r->hosted = true;
    r->host = host;
    r->high_dpi = desc.high_dpi;
    r->click_through = desc.click_through;
    r->view = [[JageView alloc] initWithFrame:host.bounds];
    r->view.fingers = [NSMutableDictionary new];
    r->view.allowedTouchTypes = NSTouchTypeMaskIndirect | NSTouchTypeMaskDirect;
    r->view.wantsLayer = YES;
    r->view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    r->view.hidden = !desc.visible;
    r->layer = static_cast<CAMetalLayer*>(r->view.layer);
    set_record_background(r, desc.background[0], desc.background[1], desc.background[2]);
    const WindowId id = g_next_id++;
    r->view.windowId = id;
    g_windows[id] = r;
    [host addSubview:r->view];
    r->scale = hosted_scale(r);
    hosted_follow(r, id);
    if (host.window != nil) [host.window makeFirstResponder:r->view];
    return id;
}

WindowId create_window(const WindowDesc& desc) {
    if (!g_running || batch_mode()) return 0;  // batch mode opens no windows
    if (desc.host != nullptr) @autoreleasepool { return create_hosted_window(desc); }
    @autoreleasepool {
        auto* r = new WindowRecord();
        NSUInteger style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable;
        if (desc.resizable) style |= NSWindowStyleMaskResizable;
        NSRect cover = NSZeroRect;
        for (NSScreen* screen in NSScreen.screens) cover = NSUnionRect(cover, screen.frame);
        const bool covering = desc.cover_displays && !NSIsEmptyRect(cover);
        if (covering) r->window = [[JageCoverWindow alloc] initWithContentRect:cover styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        else r->window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, desc.width, desc.height) styleMask:style backing:NSBackingStoreBuffered defer:NO];
        const NSSize content = covering ? cover.size : NSMakeSize(desc.width, desc.height);
        r->window.title = [NSString stringWithUTF8String:std::string(desc.title).c_str()];
        r->window.releasedWhenClosed = NO;
        r->window.restorable = NO;  // avoid AppKit crash-relaunch window restoration state on bundled executables
        r->window.animationBehavior = NSWindowAnimationBehaviorNone;  // the system's scale-in would map the first events' positions through its transform
        r->view = [[JageView alloc] initWithFrame:NSMakeRect(0, 0, content.width, content.height)];
        r->view.fingers = [NSMutableDictionary new];
        r->view.allowedTouchTypes = NSTouchTypeMaskIndirect | NSTouchTypeMaskDirect;
        r->view.wantsLayer = YES;
        r->layer = static_cast<CAMetalLayer*>(r->view.layer);
        r->high_dpi = desc.high_dpi;
        if (covering) {
            r->window.level = NSMainMenuWindowLevel + 1;
            r->window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
        }
        r->click_through = desc.click_through;
        r->scale = desc.high_dpi ? r->window.backingScaleFactor : 1.0;
        r->window.contentView = r->view;
        // after the view is in the window: AppKit gives a layer-backed view's layer the window's scale then
        r->layer.contentsScale = r->scale;
        r->layer.drawableSize = CGSizeMake(content.width * r->scale, content.height * r->scale);
        [r->window makeFirstResponder:r->view];  // the keys reach the view without a click into it first
        set_record_background(r, desc.background[0], desc.background[1], desc.background[2]);
        r->delegate = [JageWindowDelegate new];
        r->window.delegate = r->delegate;
        const WindowId id = g_next_id++;
        r->view.windowId = id;
        r->delegate.windowId = id;
        g_windows[id] = r;
        if (covering) {
            [r->window setFrame:cover display:NO];
        } else if (desc.positioned) {
            const CGFloat primary_h = NSScreen.screens.count > 0 ? NSScreen.screens.firstObject.frame.size.height : 0.0;
            [r->window setFrameTopLeftPoint:NSMakePoint(static_cast<CGFloat>(desc.x), primary_h - static_cast<CGFloat>(desc.y))];
        } else {
            [r->window center];
        }
        if (desc.visible) order_front(r);
        return id;
    }
}

void destroy_window(WindowId id) noexcept {
    WindowRecord* r = record(id);
    if (r == nullptr) return;
    g_focus.resigned(id);
    backend::release_window_cursor(id);
    backend::release_window_secure_input(id);
    @autoreleasepool {
        if (r->hosted) { r->host_gone = true; [r->view removeFromSuperview]; }
        r->window.delegate = nil;
        [r->window close];
    }
    delete r;
    g_windows.erase(id);
}

void set_window_title(WindowId id, std::string_view title) { if (auto* r = record(id)) @autoreleasepool { r->window.title = [NSString stringWithUTF8String:std::string(title).c_str()]; } }
void set_window_size(WindowId id, std::uint32_t w, std::uint32_t h) { if (auto* r = record(id)) @autoreleasepool { [r->window setContentSize:NSMakeSize(w, h)]; } }
void set_window_position(WindowId id, std::int32_t x, std::int32_t y) {
    if (auto* r = record(id)) @autoreleasepool {
        const CGFloat primary_h = NSScreen.screens.count > 0 ? NSScreen.screens.firstObject.frame.size.height : 0.0;
        [r->window setFrameTopLeftPoint:NSMakePoint(static_cast<CGFloat>(x), primary_h - static_cast<CGFloat>(y))];
    }
}
void framebuffer_size(WindowId id, std::uint32_t& w, std::uint32_t& h) noexcept {
    w = h = 0;
    if (auto* r = record(id)) { const CGSize s = r->layer.drawableSize; w = static_cast<std::uint32_t>(s.width); h = static_cast<std::uint32_t>(s.height); }
}
float dpi_scale(WindowId id) noexcept { auto* r = record(id); return r ? static_cast<float>(r->scale) : 1.0f; }
NativeSurface native_surface(WindowId id) noexcept { auto* r = record(id); return NativeSurface{r ? (__bridge void*)r->layer : nullptr, nullptr}; }
void set_file_drops(WindowId window, FileDrops mode) {
    WindowRecord* r = record(window);
    if (r == nullptr || r->file_drops == mode) return;
    @autoreleasepool {
        if (mode == FileDrops::Off) [r->view unregisterDraggedTypes];
        else if (r->file_drops == FileDrops::Off) [r->view registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
    }
    r->file_drops = mode;
}
namespace backend {
bool native_drag_files_out(WindowId window, const std::vector<std::string>& files, std::string& error) {
    WindowRecord* r = record(window);
    if (r == nullptr || !NSThread.isMainThread) { error = "no window on this thread"; return false; }
    @autoreleasepool {
        JageView* view = r->view;
        if (view.leftPress == nil || ([NSEvent pressedMouseButtons] & 1u) == 0) { error = "the left button is not held"; return false; }
        const NSPoint at = [view convertPoint:win(r).mouseLocationOutsideOfEventStream fromView:nil];
        NSMutableArray<NSDraggingItem*>* items = [NSMutableArray array];
        for (const std::string& f : files) {
            NSString* path = [NSString stringWithUTF8String:f.c_str()];
            if (path == nil) { error = "no " + f; return false; }
            NSDraggingItem* item = [[NSDraggingItem alloc] initWithPasteboardWriter:[NSURL fileURLWithPath:path]];
            const CGFloat step = static_cast<CGFloat>(std::min<std::size_t>(items.count, 8) * 4);
            [item setDraggingFrame:NSMakeRect(at.x - 16 + step, at.y - 16 + step, 32, 32) contents:[[NSWorkspace sharedWorkspace] iconForFile:path]];
            [items addObject:item];
        }
        NSDraggingSession* session = [view beginDraggingSessionWithItems:items event:view.leftPress source:view];
        if (session == nil) { error = "the system did not begin the drag"; return false; }
        session.animatesToStartingPositionsOnCancelOrFail = NO;
        return true;
    }
}
}  // namespace backend
bool window_to_screen(WindowId window, float& x, float& y) {
    const WindowRecord* r = record(window);
    if (r == nullptr) return false;
    const NSPoint p = [win(r) convertPointToScreen:[r->view convertPoint:NSMakePoint(static_cast<CGFloat>(x), static_cast<CGFloat>(y)) toView:nil]];
    x = static_cast<float>(p.x);
    y = static_cast<float>(p.y);
    return true;
}
bool screen_to_window(WindowId window, float& x, float& y) {
    const WindowRecord* r = record(window);
    if (r == nullptr) return false;
    const NSPoint p = [r->view convertPoint:[win(r) convertPointFromScreen:NSMakePoint(static_cast<CGFloat>(x), static_cast<CGFloat>(y))] fromView:nil];
    x = static_cast<float>(p.x);
    y = static_cast<float>(p.y);
    return true;
}
void show_window(WindowId id, bool show) {
    if (auto* r = record(id)) @autoreleasepool {
        if (r->hosted) r->view.hidden = !show;
        else if (show) order_front(r);
        else {
            g_focus.resigned(id);
            [r->window orderOut:nil];
        }
    }
}
bool window_hosted(WindowId id) noexcept { const WindowRecord* r = record(id); return r != nullptr && r->hosted; }
bool window_state(WindowId id, WindowState& out) {
    WindowRecord* r = record(id);
    if (r == nullptr) return false;
    @autoreleasepool {
        NSWindow* window = win(r);
        out.visible = window.isVisible && !r->view.isHiddenOrHasHiddenAncestor;
        out.key = window.isKeyWindow;
        out.app_active = NSApp.isActive;
        out.occluded = (window.occlusionState & NSWindowOcclusionStateVisible) == 0;
        const CGFloat primary_h = NSScreen.screens.count > 0 ? NSScreen.screens.firstObject.frame.size.height : 0.0;
        const NSRect frame = r->hosted ? [window convertRectToScreen:[r->view convertRect:r->view.bounds toView:nil]] : window.frame;
        out.x = core::saturate_cast<std::int32_t>(std::round(frame.origin.x));
        out.y = core::saturate_cast<std::int32_t>(std::round(primary_h - (frame.origin.y + frame.size.height)));
        const NSSize s = r->view.bounds.size;
        out.width = static_cast<std::uint32_t>(s.width);
        out.height = static_cast<std::uint32_t>(s.height);
        out.scale = static_cast<float>(r->layer.contentsScale);
        NSScreen* screen = window.screen != nil ? window.screen : NSScreen.mainScreen;
        out.display = screen != nil && screen.localizedName != nil ? std::string(screen.localizedName.UTF8String) : std::string();
    }
    return true;
}
bool window_place(WindowId id, WindowPlace& out) {
    const WindowRecord* r = record(id);
    if (r == nullptr || r->hosted) return false;
    @autoreleasepool {
        const NSRect frame = r->window.frame, content = [r->window contentRectForFrameRect:frame];
        const CGFloat primary_h = NSScreen.screens.count > 0 ? NSScreen.screens.firstObject.frame.size.height : 0.0;
        const auto whole = [](CGFloat v) { return core::saturate_cast<std::int32_t>(std::round(v)); };
        out = WindowPlace{};
        out.x = whole(frame.origin.x);
        out.y = whole(primary_h - NSMaxY(frame));
        out.width = static_cast<std::uint32_t>(content.size.width);
        out.height = static_cast<std::uint32_t>(content.size.height);
        out.left = whole(NSMinX(content) - NSMinX(frame));
        out.right = whole(NSMaxX(frame) - NSMaxX(content));
        out.top = whole(NSMaxY(frame) - NSMaxY(content));
        out.bottom = whole(NSMinY(content) - NSMinY(frame));
    }
    return true;
}
std::int64_t macos_display_period_ns(std::uint32_t window) noexcept {
    WindowRecord* r = record(window);
    if (r == nullptr) return 0;
    @autoreleasepool {
        // an occluded window gets no vsync from the window server: its frames are not paced by the display
        NSWindow* shown = win(r);
        if (!shown.isVisible || (shown.occlusionState & NSWindowOcclusionStateVisible) == 0) return 0;
        NSScreen* screen = shown.screen != nil ? shown.screen : NSScreen.mainScreen;
        if (screen == nil) return 0;
        if (screen.minimumRefreshInterval > 0) return core::saturate_cast<std::int64_t>(std::round(screen.minimumRefreshInterval * 1e9));
        return screen.maximumFramesPerSecond > 0 ? 1'000'000'000LL / static_cast<std::int64_t>(screen.maximumFramesPerSecond) : 0;
    }
}
void set_window_background(WindowId id, float r, float g, float b) { if (auto* w = record(id)) @autoreleasepool { set_record_background(w, r, g, b); } }
void focus_window(WindowId id) {
    if (auto* r = record(id)) @autoreleasepool {
        if (r->hosted) [r->view.window makeFirstResponder:r->view];
        else [r->window makeKeyAndOrderFront:nil];
    }
}
bool window_focused(WindowId id) noexcept { auto* r = record(id); return r != nullptr && win(r).isKeyWindow; }

WindowMode window_mode(WindowId id) noexcept {
    WindowRecord* r = record(id);
    if (r == nullptr) return WindowMode::Windowed;
    if ((r->window.styleMask & NSWindowStyleMaskFullScreen) != 0) return WindowMode::FullScreenWindow;
    return r->window.isZoomed ? WindowMode::Maximized : WindowMode::Windowed;
}

// macOS has no exclusive mode for an application window: an exclusive request is the full-screen space as well
void set_window_mode(WindowId id, WindowMode mode, std::uint32_t width, std::uint32_t height) {
    // AppKit changes windows on the main thread only; a script on a job worker gets it at the next turn of the run loop
    if (![NSThread isMainThread]) {
        dispatch_async(dispatch_get_main_queue(), ^{ set_window_mode(id, mode, width, height); });
        return;
    }
    WindowRecord* r = record(id);
    if (r == nullptr) return;
    @autoreleasepool {
        const bool full = (r->window.styleMask & NSWindowStyleMaskFullScreen) != 0;
        const bool want_full = mode == WindowMode::FullScreenWindow || mode == WindowMode::ExclusiveFullScreen;
        if (full != want_full) {
            r->window.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
            [r->window toggleFullScreen:nil];
        }
        if (want_full) return;
        if ((mode == WindowMode::Maximized) != static_cast<bool>(r->window.isZoomed)) [r->window zoom:nil];
        if (mode == WindowMode::Windowed && width != 0 && height != 0) {
            [r->window setContentSize:NSMakeSize(width / r->scale, height / r->scale)];
        }
    }
}

std::int64_t fixed_refresh_ns(WindowId id) noexcept {
    @autoreleasepool {
        auto* r = record(id);
        NSWindow* shown = r ? win(r) : nil;
        if (!shown.isVisible || (shown.occlusionState & NSWindowOcclusionStateVisible) == 0) return 0;
        NSScreen* screen = shown.screen;
        if (!screen || screen.minimumRefreshInterval <= 0 || screen.minimumRefreshInterval != screen.maximumRefreshInterval) return 0;
        return core::saturate_cast<std::int64_t>(std::round(screen.minimumRefreshInterval * 1e9));
    }
}

double display_refresh_hz(WindowId id) noexcept {
    @autoreleasepool {
        auto* r = record(id);
        NSScreen* screen = r && win(r).screen ? win(r).screen : NSScreen.mainScreen;
        if (!screen) return 0;
        if (screen.minimumRefreshInterval > 0) return 1.0 / screen.minimumRefreshInterval;
        return static_cast<double>(screen.maximumFramesPerSecond);
    }
}

std::vector<DisplayResolution> display_resolutions(WindowId id) {
    std::vector<DisplayResolution> out;
    WindowRecord* r = record(id);
    @autoreleasepool {
        NSScreen* screen = r != nullptr && win(r).screen != nil ? win(r).screen : NSScreen.mainScreen;
        if (screen == nil) return out;
        const auto display = static_cast<CGDirectDisplayID>([screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue]);
        CFArrayRef modes = CGDisplayCopyAllDisplayModes(display, nullptr);
        if (modes == nullptr) return out;
        for (CFIndex i = 0; i < CFArrayGetCount(modes); ++i) {
            auto* m = static_cast<CGDisplayModeRef>(const_cast<void*>(CFArrayGetValueAtIndex(modes, i)));
            DisplayResolution d{static_cast<std::uint32_t>(CGDisplayModeGetPixelWidth(m)), static_cast<std::uint32_t>(CGDisplayModeGetPixelHeight(m)), static_cast<float>(CGDisplayModeGetRefreshRate(m))};
            out.push_back(d);
        }
        CFRelease(modes);
    }
    std::sort(out.begin(), out.end(), [](const DisplayResolution& a, const DisplayResolution& b) {
        return a.width != b.width ? a.width < b.width : a.height != b.height ? a.height < b.height : a.refresh_hz < b.refresh_hz;
    });
    out.erase(std::unique(out.begin(), out.end(), [](const DisplayResolution& a, const DisplayResolution& b) {
        return a.width == b.width && a.height == b.height && a.refresh_hz == b.refresh_hz;
    }), out.end());
    return out;
}

std::vector<DisplayInfo> displays() {
    std::vector<DisplayInfo> out;
    @autoreleasepool {
        NSArray<NSScreen*>* screens = NSScreen.screens;
        if (screens.count == 0) return out;
        const CGFloat primary_h = screens.firstObject.frame.size.height;
        for (NSUInteger i = 0; i < screens.count; ++i) {
            NSScreen* sc = screens[i];
            const NSRect vf = sc.visibleFrame;
            DisplayInfo d;
            d.name = sc.localizedName != nil ? std::string(sc.localizedName.UTF8String) : ("Display " + std::to_string(i + 1));
            d.x = core::saturate_cast<std::int32_t>(std::round(vf.origin.x));
            d.y = core::saturate_cast<std::int32_t>(std::round(primary_h - (vf.origin.y + vf.size.height)));
            d.width = static_cast<std::uint32_t>(std::max<CGFloat>(0.0, std::round(vf.size.width)));
            d.height = static_cast<std::uint32_t>(std::max<CGFloat>(0.0, std::round(vf.size.height)));
            d.scale = static_cast<float>(sc.backingScaleFactor > 0.0 ? sc.backingScaleFactor : 1.0);
            d.primary = (i == 0);
            out.push_back(std::move(d));
        }
    }
    return out;
}

std::size_t poll_events(std::vector<Event>& out) {
    if (!g_running) return backend::drain_events(out);
    @autoreleasepool {
        for (;;) {
            NSEvent* e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:nil inMode:NSDefaultRunLoopMode dequeue:YES];
            if (e == nil) break;
            // the tracking area passes no move on once a system overlay lay over the view: a captured pointer never enters it again
            if (e.type == NSEventTypeMouseMoved)
                for (const auto& [id, r] : g_windows) if (r->captured) [r->view mouseMoved:e];
            // AppKit sends no key-up to the key window while Command is down: the key would stay held for ever
            if (e.type == NSEventTypeKeyUp && (e.modifierFlags & NSEventModifierFlagCommand) != 0 && NSApp.keyWindow != nil) [NSApp.keyWindow sendEvent:e];
            else [NSApp sendEvent:e];
        }
        for (const auto& [id, r] : g_windows) { hosted_check(r, id); tablet_check(r, id); }
        apple_poll_gamepads();
    }
    return backend::drain_events(out);
}

void mouse_position(WindowId id, float& x, float& y) noexcept {
    x = y = 0;
    if (backend::injected_mouse_position(id, x, y)) return;
    if (auto* r = record(id)) { const NSPoint p = [r->view convertPoint:win(r).mouseLocationOutsideOfEventStream fromView:nil]; x = static_cast<float>(p.x); y = static_cast<float>(p.y); }
}
Key macos_translate_key(unsigned short code) { return translate_key(code); }

void backend::macos_deliver_key_text(WindowId window, std::span<const std::uint16_t> utf16) {
    @autoreleasepool {
        NSString* chars = [[NSString alloc] initWithCharacters:reinterpret_cast<const unichar*>(utf16.data()) length:utf16.size()];
        NSEvent* e = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0
                                       context:nil characters:chars charactersIgnoringModifiers:chars isARepeat:NO keyCode:0];
        if (e == nil) return;
        JageView* view = [[JageView alloc] initWithFrame:NSZeroRect];
        view.windowId = window;
        [view keyDown:e];
    }
}

void backend::macos_deliver_key(WindowId window, std::uint16_t code, const Modifiers& mods, bool down) {
    @autoreleasepool {
        const NSEventModifierFlags flags = (mods.shift ? NSEventModifierFlagShift : 0) | (mods.control ? NSEventModifierFlagControl : 0) |
                                           (mods.alt ? NSEventModifierFlagOption : 0) | (mods.super ? NSEventModifierFlagCommand : 0);
        NSString* chars = [NSString stringWithUTF8String:macos_key_text(code, mods.shift, mods.alt).c_str()];
        NSEvent* e = [NSEvent keyEventWithType:(down ? NSEventTypeKeyDown : NSEventTypeKeyUp) location:NSZeroPoint modifierFlags:flags timestamp:0 windowNumber:0
                                       context:nil characters:(mods.control ? @"" : chars) charactersIgnoringModifiers:chars isARepeat:NO keyCode:code];
        if (e == nil) return;
        JageView* view = [[JageView alloc] initWithFrame:NSZeroRect];
        view.windowId = window;
        if (down) [view keyDown:e]; else [view keyUp:e];
    }
}

void backend::macos_deliver_flags(WindowId window, std::uint16_t code, const Modifiers& mods) {
    @autoreleasepool {
        const NSEventModifierFlags flags = (mods.shift ? NSEventModifierFlagShift : 0) | (mods.control ? NSEventModifierFlagControl : 0) |
                                           (mods.alt ? NSEventModifierFlagOption : 0) | (mods.super ? NSEventModifierFlagCommand : 0);
        NSEvent* e = [NSEvent keyEventWithType:NSEventTypeFlagsChanged location:NSZeroPoint modifierFlags:flags timestamp:0 windowNumber:0
                                       context:nil characters:@"" charactersIgnoringModifiers:@"" isARepeat:NO keyCode:code];
        if (e == nil) return;
        JageView* view = [[JageView alloc] initWithFrame:NSZeroRect];
        view.windowId = window;
        [view flagsChanged:e];
    }
}

void backend::macos_post_move(WindowId window, float dx, float dy, bool tracked) {
    WindowRecord* r = record(window);
    if (r == nullptr) return;
    @autoreleasepool {
        CGEventRef move = CGEventCreateMouseEvent(nullptr, kCGEventMouseMoved, CGPointZero, kCGMouseButtonLeft);
        if (move == nullptr) return;
        CGEventSetDoubleValueField(move, kCGMouseEventDeltaX, static_cast<double>(dx));
        CGEventSetDoubleValueField(move, kCGMouseEventDeltaY, static_cast<double>(dy));
        CGEventSetTimestamp(move, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        NSEvent* e = [NSEvent eventWithCGEvent:move];
        CFRelease(move);
        if (e == nil) return;
        if (tracked) [r->view mouseMoved:e];
        [NSApp postEvent:e atStart:NO];
    }
}

// An NSEvent through NSApp's queue: poll_events sends it to the window, which hit-tests it as the window server's own.
bool backend::native_post_pointer(WindowId id, EventType type, MouseButton button, float x, float y) {
    WindowRecord* r = record(id);
    if (r == nullptr) return false;
    const bool left = button == MouseButton::Left, right = button == MouseButton::Right;
    NSEventType kind = NSEventTypeMouseMoved;
    if (type == EventType::MouseDown) kind = left ? NSEventTypeLeftMouseDown : right ? NSEventTypeRightMouseDown : NSEventTypeOtherMouseDown;
    else if (type == EventType::MouseUp) kind = left ? NSEventTypeLeftMouseUp : right ? NSEventTypeRightMouseUp : NSEventTypeOtherMouseUp;
    else if (type != EventType::MouseMove) return false;
    @autoreleasepool {
        const NSPoint at = [r->view convertPoint:NSMakePoint(static_cast<CGFloat>(x), static_cast<CGFloat>(y)) toView:nil];
        NSEvent* e = [NSEvent mouseEventWithType:kind location:at modifierFlags:0 timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:win(r).windowNumber
                                         context:nil eventNumber:0 clickCount:(type == EventType::MouseMove ? 0 : 1) pressure:(type == EventType::MouseDown ? 1.0f : 0.0f)];
        if (e == nil) return false;
        [NSApp postEvent:e atStart:NO];
    }
    return true;
}

void set_cursor_visible(bool visible) {
    if (visible) {
        if (g_cursor_hide_count > 0) --g_cursor_hide_count;
        [NSCursor unhide];
    } else {
        ++g_cursor_hide_count;
        [NSCursor hide];
    }
}
void set_cursor_captured(WindowId id, bool captured) {
    backend::note_cursor_captured(id, captured);
    auto* r = record(id);
    if (r == nullptr || r->captured == captured) return;  // no window, no system cursor to take; hide and unhide are counted
    r->captured = r->capture_began = captured;
    r->window.acceptsMouseMovedEvents = captured;
    CGAssociateMouseAndMouseCursorPosition(captured ? NO : YES);
    set_cursor_visible(!captured);
}
void backend::native_confine_cursor(WindowId id, bool confined) { if (auto* r = record(id)) r->confined = confined; }
void backend::native_set_cursor_shape(WindowId id, CursorShape shape) {
    WindowRecord* r = record(id);
    if (r == nullptr) return;
    r->cursor_shape = shape;
    bool vis = true;
    const CursorMode mode = cursor_mode(id, &vis);
    if (r->captured || mode == CursorMode::Locked || !vis || g_cursor_hide_count > 0) return;
    @autoreleasepool {
        if (!on_resize_frame(r)) [macos_cursor(shape) set];
        [win(r) invalidateCursorRectsForView:r->view];
    }
}
bool backend::native_cursor_hidden() noexcept { return g_cursor_hide_count > 0; }
bool backend::native_cursor_matches_shape(WindowId id) noexcept {
    const WindowRecord* r = record(id);
    if (r == nullptr) return true;
    @autoreleasepool {
        return [NSCursor currentCursor] == macos_cursor(r->cursor_shape);
    }
}
void set_gamepad_rumble(std::uint32_t index, float low, float high) {
    backend::filter_gamepad_rumble(index, low, high);
    macos_set_rumble(index, low, high);
}

bool clipboard_text(std::string& out) {
    @autoreleasepool {
        NSString* s = [NSPasteboard.generalPasteboard stringForType:NSPasteboardTypeString];
        if (s == nil) return false;
        out = s.UTF8String;
        return true;
    }
}
void set_clipboard_text(std::string_view text) {
    @autoreleasepool {
        [NSPasteboard.generalPasteboard clearContents];
        [NSPasteboard.generalPasteboard setString:[NSString stringWithUTF8String:std::string(text).c_str()] forType:NSPasteboardTypeString];
    }
}
bool set_clipboard_picture(const ClipboardPicture& picture, std::string& error) {
    @autoreleasepool {
        [NSPasteboard.generalPasteboard clearContents];
        if ([NSPasteboard.generalPasteboard setData:[NSData dataWithBytes:picture.png.data() length:picture.png.size()] forType:NSPasteboardTypePNG]) return true;
        error = "the clipboard did not take the picture";
        return false;
    }
}

}  // namespace jage::platform
