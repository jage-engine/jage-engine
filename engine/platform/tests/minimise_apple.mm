// The raise test's child sends its own windows to the Dock (main.cpp, raise-child).
#import <Cocoa/Cocoa.h>

void jage_test_minimise_windows() {
    @autoreleasepool {
        for (NSWindow* w in NSApp.windows)
            if (w.isVisible) [w miniaturize:nil];
    }
}
