// Host views of the hosted-window cases (test_hosted.cpp): an NSView in no window, as a screensaver host hands one over.
#import <Cocoa/Cocoa.h>

void* jage_test_host_new(double width, double height) {
    @autoreleasepool { return (__bridge_retained void*)[[NSView alloc] initWithFrame:NSMakeRect(0, 0, width, height)]; }
}
void jage_test_host_resize(void* host, double width, double height) {
    @autoreleasepool { [(__bridge NSView*)host setFrameSize:NSMakeSize(width, height)]; }
}
bool jage_test_host_holds(void* host, void* surface) {
    @autoreleasepool {
        for (NSView* child in ((__bridge NSView*)host).subviews)
            if ((__bridge void*)child.layer == surface && NSEqualRects(child.frame, ((__bridge NSView*)host).bounds)) return true;
        return false;
    }
}
void jage_test_host_release(void* host) {
    @autoreleasepool {
        NSView* view = (__bridge_transfer NSView*)host;
        for (NSView* child in [view.subviews copy]) [child removeFromSuperview];
        view = nil;
    }
}
