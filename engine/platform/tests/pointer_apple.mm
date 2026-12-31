#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>

#include <cstdio>
#include <vector>

#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
NSCursor* shown() { return [NSCursor currentSystemCursor]; }
#pragma clang diagnostic pop
bool same(NSCursor* a, NSCursor* b) {
    return a != nil && (a == b || (NSEqualPoints(a.hotSpot, b.hotSpot) && [a.image.TIFFRepresentation isEqualToData:b.image.TIFFRepresentation]));
}
const char* name_of(NSCursor* c) { return same(c, NSCursor.arrowCursor) ? "arrow" : same(c, NSCursor.columnResizeCursor) ? "column resize" : "another"; }

// A window with a splitter at x 198 to 202, whose owner sends a shape on a change only, as the UI host does.
struct Split {
    p::WindowId id = 0;
    NSWindow* window = nil;
    p::CursorShape sent = p::CursorShape::Arrow;
    bool down = false;

    void frames(int n) {
        std::vector<p::Event> events;
        for (int i = 0; i < n; ++i) {
            events.clear();
            (void)p::poll_events(events);
            for (const p::Event& e : events) {
                if (e.window != id) continue;
                if (e.type == p::EventType::MouseDown || e.type == p::EventType::MouseUp) down = e.type == p::EventType::MouseDown;
                if (e.type != p::EventType::MouseMove && e.type != p::EventType::MouseUp) continue;
                const p::CursorShape want = down || (e.x >= 198 && e.x < 202) ? p::CursorShape::ResizeHorizontal : p::CursorShape::Arrow;
                if (want != sent) { sent = want; p::set_cursor_shape(id, want); }
            }
            [NSThread sleepForTimeInterval:0.016];
        }
    }
    // The pointer stands there and the event goes to this window, from the content's top left.
    void mouse(NSEventType type, double x, double y) {
        const NSRect c = [window contentRectForFrameRect:window.frame];
        CGWarpMouseCursorPosition(CGPointMake(c.origin.x + x, NSMaxY(NSScreen.screens[0].frame) - (NSMaxY(c) - y)));
        CGAssociateMouseAndMouseCursorPosition(YES);
        [NSApp postEvent:[NSEvent mouseEventWithType:type location:NSMakePoint(x, c.size.height - y) modifierFlags:0 timestamp:NSProcessInfo.processInfo.systemUptime
                                        windowNumber:window.windowNumber context:nil eventNumber:0 clickCount:1 pressure:type == NSEventTypeMouseMoved ? 0 : 1] atStart:NO];
        frames(12);
    }
    bool shows(const char* where, NSCursor* wanted) {
        const bool ok = same(shown(), wanted);
        std::printf("    %-46s %s%s\n", where, name_of(shown()), ok ? "" : "  <- wrong");
        return ok;
    }
};
}  // namespace

// What the system shows, read back: a splitter keeps its pointer, and the window's own edges keep the system's.
JAGE_TEST(window, the_pointer_on_a_splitter_and_on_the_windows_edges_is_the_one_the_system_shows) {
    if (!jage::test::windows_allowed()) { std::printf("    runs without a window: the system shows no pointer of this process\n"); return; }
    JAGE_CHECK(p::init());
    CGEventRef now = CGEventCreate(nullptr);
    const CGPoint before = CGEventGetLocation(now);
    CFRelease(now);
    p::WindowDesc d;
    d.title = "jage pointer";
    d.width = 400;
    d.height = 300;
    d.positioned = true;
    d.x = d.y = 200;
    Split s;
    s.id = p::create_window(d);
    p::show_window(s.id, true);
    p::focus_window(s.id);
    s.frames(40);
    s.window = NSApp.keyWindow;
    if (s.window == nil) std::printf("    no key window: application active %d, in front %s\n", NSApp.active ? 1 : 0, NSWorkspace.sharedWorkspace.frontmostApplication.localizedName.UTF8String);
    JAGE_CHECK(s.window != nil);
    if (s.window != nil) {
        NSCursor* const arrow = NSCursor.arrowCursor;
        NSCursor* const column = NSCursor.columnResizeCursor;
        s.mouse(NSEventTypeMouseMoved, 100, 150);
        JAGE_CHECK(s.shows("inside", arrow));
        s.mouse(NSEventTypeMouseMoved, 200, 150);
        JAGE_CHECK(s.shows("on the splitter", column));
        // a menu, a dialog or another application sets its own
        [arrow set];
        s.mouse(NSEventTypeMouseMoved, 200, 160);
        JAGE_CHECK(s.shows("after another part set the arrow, along it", column));
        s.mouse(NSEventTypeLeftMouseDown, 200, 160);
        [arrow set];
        s.mouse(NSEventTypeLeftMouseDragged, 260, 170);
        JAGE_CHECK(s.shows("dragged off the line", column));
        s.mouse(NSEventTypeLeftMouseUp, 260, 170);
        JAGE_CHECK(s.shows("let go off the line", arrow));
        s.mouse(NSEventTypeMouseMoved, 200, 150);
        s.mouse(NSEventTypeMouseMoved, 399, 150);
        NSCursor* const edge = shown();
        JAGE_CHECK(!same(edge, arrow) && !same(edge, column));
        std::printf("    %-46s %s\n", "from the splitter to the window's right edge", name_of(edge));
        // a frame that sends a shape while the pointer rests there takes nothing from the system
        p::set_cursor_shape(s.id, p::CursorShape::Hand);
        p::set_cursor_shape(s.id, p::CursorShape::Arrow);
        s.frames(6);
        JAGE_CHECK(s.shows("a shape sent while it rests on the edge", edge));
        s.mouse(NSEventTypeMouseMoved, 100, 150);
        JAGE_CHECK(s.shows("inside again", arrow));
    }
    CGWarpMouseCursorPosition(before);
    CGAssociateMouseAndMouseCursorPosition(YES);
    p::destroy_window(s.id);
    p::shutdown();
}
