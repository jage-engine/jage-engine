// The menu bar of a program with menus of its own: NSMenus filled from the program's rows each time one opens (manual 04, "Menu bar").
#import <AppKit/AppKit.h>

#include <algorithm>
#include <cstdlib>
#include <utility>

#include "macos_internal.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/window.hpp"

@interface JageMenuChoice : NSObject {
@public
    std::function<void()> run;
}
- (void)choose:(id)sender;
@end

@interface JageMenuSource : NSObject <NSMenuDelegate> {
@public
    jage::platform::MenuBarMenu menu;
}
@property(nonatomic, strong) NSTimer* timer;
- (void)fill:(NSMenu*)m;
@end

namespace jage::platform {
namespace {
constexpr NSInteger kOwnItem = 0x5146;  // the tag of the rows this file makes: the Window menu also holds the system's
std::vector<std::function<void()>> g_choices;
NSMenu* g_menu_bar = nil;
NSArray* g_sources = nil;  // a menu holds its delegate weakly

NSString* ns_text(std::string_view s) {
    NSString* t = [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding];
    return t != nil ? t : @"";
}
std::string std_text(NSString* s) { return s != nil && s.UTF8String != nullptr ? std::string(s.UTF8String) : std::string(); }

struct NamedKey { std::string_view name; unichar code; };
constexpr NamedKey kNamedKeys[] = {{"Delete", NSDeleteFunctionKey}, {"Backspace", NSBackspaceCharacter}, {"Escape", 0x1B}, {"Space", ' '}, {"Enter", NSCarriageReturnCharacter}, {"Tab", NSTabCharacter}};

// "Cmd+Shift+S" as a key equivalent
void set_shortcut(NSMenuItem* item, std::string_view shortcut) {
    NSEventModifierFlags mods = 0;
    std::string key;
    std::size_t start = 0;
    while (start < shortcut.size()) {
        std::size_t plus = shortcut.find('+', start);
        if (plus == start) plus = std::string_view::npos;  // "Cmd++"
        const std::string_view part = shortcut.substr(start, plus == std::string_view::npos ? plus : plus - start);
        if (part == "Cmd") mods |= NSEventModifierFlagCommand;
        else if (part == "Shift") mods |= NSEventModifierFlagShift;
        else if (part == "Option" || part == "Alt") mods |= NSEventModifierFlagOption;
        else if (part == "Ctrl") mods |= NSEventModifierFlagControl;
        else key = std::string(part);
        if (plus == std::string_view::npos) break;
        start = plus + 1;
    }
    if (key.empty()) return;
    unichar special = 0;
    for (const NamedKey& k : kNamedKeys) if (k.name == key) special = k.code;
    if (special == 0 && key.size() > 1 && key[0] == 'F') special = static_cast<unichar>(NSF1FunctionKey + std::atoi(key.c_str() + 1) - 1);
    item.keyEquivalent = special != 0 ? [NSString stringWithCharacters:&special length:1] : ns_text(key).lowercaseString;
    item.keyEquivalentModifierMask = mods;
    item.allowsAutomaticKeyEquivalentLocalization = NO;  // the text names the key of the layout in use already
}
std::string shortcut_of(NSMenuItem* item) {
    if (item.keyEquivalent.length == 0) return {};
    const NSEventModifierFlags m = item.keyEquivalentModifierMask;
    std::string out;
    if ((m & NSEventModifierFlagCommand) != 0) out += "Cmd+";
    if ((m & NSEventModifierFlagShift) != 0) out += "Shift+";
    if ((m & NSEventModifierFlagOption) != 0) out += "Option+";
    const unichar c = [item.keyEquivalent characterAtIndex:0];
    for (const NamedKey& k : kNamedKeys) if (k.code == c) return out + std::string(k.name);
    if (c >= NSF1FunctionKey && c <= NSF12FunctionKey) return out + "F" + std::to_string(c - NSF1FunctionKey + 1);
    return out + std_text(item.keyEquivalent.uppercaseString);
}

void add_items(NSMenu* menu, const std::vector<MenuBarItem>& items, NSInteger at) {
    for (const MenuBarItem& m : items) {
        NSMenuItem* item = m.separator ? [NSMenuItem separatorItem] : [[NSMenuItem alloc] initWithTitle:ns_text(m.title) action:nil keyEquivalent:@""];
        item.tag = kOwnItem;
        if (!m.separator) {
            if (!m.tooltip.empty()) item.toolTip = ns_text(m.tooltip);
            item.state = m.checked ? NSControlStateValueOn : NSControlStateValueOff;
            item.enabled = m.enabled;
            if (!m.items.empty()) {
                NSMenu* below = [[NSMenu alloc] initWithTitle:item.title];
                below.autoenablesItems = NO;
                add_items(below, m.items, 0);
                item.submenu = below;
            } else {
                JageMenuChoice* choice = [JageMenuChoice new];
                choice->run = m.run;
                item.representedObject = choice;  // holds it: the target is weak
                item.target = choice;
                item.action = @selector(choose:);
                set_shortcut(item, m.shortcut);
            }
        }
        [menu insertItem:item atIndex:at++];
    }
}

NSMenu* application_menu(const MenuBarDesc& desc, NSMenu* services) {
    NSString* name = ns_text(desc.application);
    NSMenu* app = [[NSMenu alloc] initWithTitle:name];
    NSMenuItem* about = [app addItemWithTitle:[@"About " stringByAppendingString:name] action:@selector(choose:) keyEquivalent:@""];
    JageMenuChoice* show = [JageMenuChoice new];
    show->run = [application = desc.application, version = desc.version] {
        [NSApp orderFrontStandardAboutPanelWithOptions:@{NSAboutPanelOptionApplicationName: ns_text(application), NSAboutPanelOptionApplicationVersion: ns_text(version), NSAboutPanelOptionVersion: @""}];
    };
    about.representedObject = show;
    about.target = show;
    [app addItem:[NSMenuItem separatorItem]];
    if (!desc.settings.title.empty()) {
        add_items(app, {desc.settings}, app.numberOfItems);
        [app addItem:[NSMenuItem separatorItem]];
    }
    [app addItemWithTitle:@"Services" action:nil keyEquivalent:@""].submenu = services;
    [app addItem:[NSMenuItem separatorItem]];
    [app addItemWithTitle:[@"Hide " stringByAppendingString:name] action:@selector(hide:) keyEquivalent:@"h"];
    NSMenuItem* others = [app addItemWithTitle:@"Hide Others" action:@selector(hideOtherApplications:) keyEquivalent:@"h"];
    others.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagOption;
    [app addItemWithTitle:@"Show All" action:@selector(unhideAllApplications:) keyEquivalent:@""];
    [app addItem:[NSMenuItem separatorItem]];
    [app addItemWithTitle:[@"Quit " stringByAppendingString:name] action:@selector(terminate:) keyEquivalent:@"q"];
    return app;
}

NSMenu* build_menu_bar(const MenuBarDesc& desc, NSMenu* services, NSMutableArray* sources) {
    NSMenu* bar = [[NSMenu alloc] initWithTitle:@""];
    [bar addItemWithTitle:ns_text(desc.application) action:nil keyEquivalent:@""].submenu = application_menu(desc, services);
    for (const MenuBarMenu& m : desc.menus) {
        NSMenu* menu = [[NSMenu alloc] initWithTitle:ns_text(m.title)];
        menu.autoenablesItems = NO;
        if (m.title == "Window") {
            [menu addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
            [menu addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
            [menu addItem:[NSMenuItem separatorItem]];
        }
        JageMenuSource* source = [JageMenuSource new];
        source->menu = m;
        [source fill:menu];
        menu.delegate = source;
        [sources addObject:source];
        [bar addItemWithTitle:menu.title action:nil keyEquivalent:@""].submenu = menu;
    }
    return bar;
}

void read_items(NSMenu* menu, std::vector<MenuBarItem>& out) {
    for (NSMenuItem* item in menu.itemArray) {
        MenuBarItem m;
        m.separator = item.isSeparatorItem;
        if (!m.separator) {
            m.title = std_text(item.title);
            m.tooltip = std_text(item.toolTip);
            m.shortcut = shortcut_of(item);
            m.enabled = item.enabled;
            m.checked = item.state == NSControlStateValueOn;
            if (item.submenu != nil) read_items(item.submenu, m.items);
            if ([item.representedObject isKindOfClass:[JageMenuChoice class]]) {
                JageMenuChoice* choice = item.representedObject;
                m.run = [choice] { [choice choose:nil]; };
            }
        }
        out.push_back(std::move(m));
    }
}
}  // namespace

bool macos_menu_bar_installed() noexcept { return g_menu_bar != nil; }

bool menu_bar_keeps_key(std::string_view key, bool command) noexcept { return command && (key == "h" || key == "m" || key == "`"); }

bool install_menu_bar(MenuBarDesc desc) {
    if (!has_display() || NSApp == nil) return false;
    @autoreleasepool {
        // a program without a bundle has its executable's name in the menu bar until it names itself
        if (NSBundle.mainBundle.bundleIdentifier == nil) NSProcessInfo.processInfo.processName = ns_text(desc.application);
        // the rows the system would add to Edit need a text input client
        [NSUserDefaults.standardUserDefaults registerDefaults:@{@"NSDisabledDictationMenuItem": @YES, @"NSDisabledCharacterPaletteMenuItem": @YES}];
        NSMenu* services = [[NSMenu alloc] initWithTitle:@"Services"];
        NSMutableArray* sources = [NSMutableArray new];
        NSMenu* bar = build_menu_bar(desc, services, sources);
        g_sources = sources;
        g_menu_bar = bar;
        NSApp.mainMenu = bar;
        NSApp.servicesMenu = services;
        for (NSMenuItem* item in bar.itemArray) {
            if ([item.title isEqualToString:@"Window"]) NSApp.windowsMenu = item.submenu;
            if ([item.title isEqualToString:@"Help"]) NSApp.helpMenu = item.submenu;
        }
    }
    return true;
}

void remove_menu_bar() noexcept {
    g_choices.clear();
    if (g_menu_bar == nil) return;
    @autoreleasepool {
        for (JageMenuSource* s in g_sources) { [s.timer invalidate]; s.timer = nil; s->menu = MenuBarMenu{}; }
        if (NSApp.mainMenu == g_menu_bar) { NSApp.mainMenu = nil; NSApp.windowsMenu = nil; NSApp.helpMenu = nil; NSApp.servicesMenu = nil; }
        g_menu_bar = nil;
        g_sources = nil;
    }
}

std::vector<std::function<void()>> take_menu_bar_choices() { return std::exchange(g_choices, {}); }

std::vector<MenuBarItem> menu_bar_tree(const MenuBarDesc& desc) {
    std::vector<MenuBarItem> out;
    @autoreleasepool { read_items(build_menu_bar(desc, [[NSMenu alloc] initWithTitle:@"Services"], [NSMutableArray new]), out); }
    return out;
}
}  // namespace jage::platform

@implementation JageMenuChoice
// Queued: the program runs it in its frame, outside the menu's event.
- (void)choose:(id)sender {
    (void)sender;
    if (run) jage::platform::g_choices.push_back(run);
}
@end

@implementation JageMenuSource
- (void)fill:(NSMenu*)m {
    NSInteger at = -1;
    for (NSInteger i = m.numberOfItems; i-- > 0;)
        if ([m itemAtIndex:i].tag == jage::platform::kOwnItem) { [m removeItemAtIndex:i]; at = i; }
    if (at < 0) at = m.numberOfItems;
    if (menu.items) jage::platform::add_items(m, menu.items(), at);
}
- (void)menuNeedsUpdate:(NSMenu*)m { [self fill:m]; }
- (void)menuWillOpen:(NSMenu*)m {
    if (menu.opened) menu.opened();
    if (!menu.changed) return;
    __weak JageMenuSource* weak_self = self;
    __weak NSMenu* weak_menu = m;
    self.timer = [NSTimer timerWithTimeInterval:0.25 repeats:YES block:^(NSTimer* timer) {
        (void)timer;
        JageMenuSource* source = weak_self;
        NSMenu* open = weak_menu;
        if (source != nil && open != nil && source->menu.changed && source->menu.changed()) [source fill:open];
    }];
    [NSRunLoop.currentRunLoop addTimer:self.timer forMode:NSEventTrackingRunLoopMode];
}
- (void)menuDidClose:(NSMenu*)m {
    (void)m;
    [self.timer invalidate];
    self.timer = nil;
}
// The shortcuts are the window's (JageView performKeyEquivalent): no menu is filled to look for one.
- (BOOL)menuHasKeyEquivalent:(NSMenu*)m forEvent:(NSEvent*)e target:(id __autoreleasing*)target action:(SEL*)action {
    (void)m; (void)e; (void)target; (void)action;
    return NO;
}
@end
