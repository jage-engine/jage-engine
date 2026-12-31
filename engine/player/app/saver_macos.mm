// The macOS screensaver program (manual 26, "Screensavers"): the bundle <Name>.saver whose view the system's screensaver host shows.
#import <ScreenSaver/ScreenSaver.h>

#include <algorithm>
#include <cstdlib>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/player/player.hpp"
#include "jage/player/screensaver.hpp"
#include "jage/platform/file.hpp"

namespace saver = jage::player::screensaver;

@interface JageSaverView : ScreenSaverView
@end

namespace {
bool g_started = false;  // one game per process: further views of the host stay black
std::string bundle_program() {
    NSString* path = [NSBundle bundleForClass:[JageSaverView class]].executablePath;
    return path != nil ? std::string(path.UTF8String) : std::string();
}
NSButton* checkbox(NSString* title, NSRect frame, bool on) {
    NSButton* b = [NSButton checkboxWithTitle:title target:nil action:nil];
    b.frame = frame;
    b.state = on ? NSControlStateValueOn : NSControlStateValueOff;
    return b;
}
}  // namespace

@implementation JageSaverView {
    BOOL _runs;
    NSWindow* _sheet;
    NSPopUpButton* _quality;
    NSButton* _sound;
}

- (instancetype)initWithFrame:(NSRect)frame isPreview:(BOOL)preview {
    self = [super initWithFrame:frame isPreview:preview];
    if (self == nil) return nil;
    self.animationTimeInterval = 1.0;  // the game paces its own frames
    // newer hosts do not always call stopAnimation: the end of the screensaver is announced to every process
    [NSDistributedNotificationCenter.defaultCenter addObserver:self selector:@selector(screensaverWillStop:) name:@"com.apple.screensaver.willstop" object:nil];
    return self;
}

- (void)dealloc {
    [NSDistributedNotificationCenter.defaultCenter removeObserver:self];
}

- (void)drawRect:(NSRect)rect {
    [NSColor.blackColor setFill];
    NSRectFill(rect);
}

- (void)startAnimation {
    [super startAnimation];
    if (g_started) return;
    g_started = true;
    _runs = YES;
    // the game's loop runs from a run loop timer, where the host's messages still reach this view
    [self performSelector:@selector(runGame) withObject:nil afterDelay:0];
}

- (void)runGame {
    const std::string program = bundle_program();
    jage::platform::set_executable_path(program);
    saver::host_request({self.isPreview ? saver::Mode::Preview : saver::Mode::Full, (__bridge void*)self});
    std::string arg0 = program;
    char* argv[] = {arg0.data(), nullptr};
    const int code = jage::player::main_entry(1, argv);
    // the host keeps its process for the next start, where a game's state from this run would be stale
    std::exit(code);
}

- (void)endGame {
    if (!_runs) return;
    _runs = NO;
    // the game's view leaves its host: the window closes and the run ends
    for (NSView* v in [self.subviews copy]) [v removeFromSuperview];
}

- (void)stopAnimation {
    [self endGame];
    [super stopAnimation];
}

- (void)screensaverWillStop:(NSNotification*)note {
    (void)note;
    [self endGame];
}

- (void)animateOneFrame {
}

- (BOOL)hasConfigureSheet {
    return YES;
}

- (NSWindow*)configureSheet {
    const saver::Settings s = saver::read_settings(saver::settings_file(saver::saver_name(bundle_program())));
    _sheet = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 380, 190) styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:YES];
    NSView* root = _sheet.contentView;
    NSTextField* label = [NSTextField labelWithString:@"Quality"];
    label.frame = NSMakeRect(20, 146, 80, 20);
    [root addSubview:label];
    _quality = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(110, 141, 150, 26) pullsDown:NO];
    for (const std::string_view q : saver::kQualities) {
        NSString* title = [[NSString alloc] initWithBytes:q.data() length:q.size() encoding:NSUTF8StringEncoding];
        [_quality addItemWithTitle:title.capitalizedString];
        if (q == s.quality) [_quality selectItemWithTitle:title.capitalizedString];
    }
    [root addSubview:_quality];
    _sound = checkbox(@"Play sound", NSMakeRect(18, 110, 300, 22), s.sound);
    [root addSubview:_sound];
    NSTextField* note = [NSTextField wrappingLabelWithString:@"macOS ends a screensaver on any input, so it runs on its own here. Open the app to play with it."];
    note.frame = NSMakeRect(20, 52, 340, 48);
    note.textColor = NSColor.secondaryLabelColor;
    [root addSubview:note];
    NSButton* ok = [NSButton buttonWithTitle:@"OK" target:self action:@selector(closeSheet:)];
    ok.frame = NSMakeRect(276, 12, 90, 30);
    ok.keyEquivalent = @"\r";
    ok.tag = 1;
    [root addSubview:ok];
    NSButton* cancel = [NSButton buttonWithTitle:@"Cancel" target:self action:@selector(closeSheet:)];
    cancel.frame = NSMakeRect(180, 12, 90, 30);
    cancel.keyEquivalent = @"\033";
    [root addSubview:cancel];
    return _sheet;
}

- (void)closeSheet:(NSButton*)sender {
    if (sender.tag == 1) {
        const std::string file = saver::settings_file(saver::saver_name(bundle_program()));
        saver::Settings s = saver::read_settings(file);
        s.quality = std::string(saver::kQualities[static_cast<std::size_t>(std::max<NSInteger>(0, _quality.indexOfSelectedItem))]);
        s.sound = _sound.state == NSControlStateValueOn;
        if (std::string error; !saver::write_settings(file, s, error)) jage::core::emit(jage::core::Severity::Error, "player", "the screensaver's settings were not saved: " + error);
    }
    if (_sheet.sheetParent != nil) [_sheet.sheetParent endSheet:_sheet];
    else [NSApp endSheet:_sheet];
    [_sheet orderOut:nil];
}

@end
