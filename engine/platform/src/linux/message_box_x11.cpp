// dialog.hpp's message box on X11, drawn with the server's own "fixed" font, which every X server carries.
#include <poll.h>

#include <algorithm>
#include <span>
#include <string>
#include <vector>

#include "jage/platform/process.hpp"
#include "jage/platform/termination.hpp"
#include "window_system.hpp"
#include "x11_api.hpp"

namespace jage::platform::linux_desktop {
namespace {

using namespace x11;

constexpr int kGlyph = 6, kLine = 16, kMargin = 20, kButtonHeight = 28, kButtonGap = 10;  // "fixed" is 6x13
constexpr std::size_t kColumns = 90;

struct Button {
    std::string_view label;
    MessageResult result;
    int x = 0, width = 0;
};

std::vector<Button> buttons_of(MessageButtons b) {
    using R = MessageResult;
    switch (b) {
        case MessageButtons::Ok: return {{"OK", R::Ok}};
        case MessageButtons::OkCancel: return {{"OK", R::Ok}, {"Cancel", R::Cancel}};
        case MessageButtons::YesNo: return {{"Yes", R::Yes}, {"No", R::No}};
        case MessageButtons::YesNoCancel: return {{"Yes", R::Yes}, {"No", R::No}, {"Cancel", R::Cancel}};
        case MessageButtons::RetryCancel: return {{"Retry", R::Retry}, {"Cancel", R::Cancel}};
        case MessageButtons::SaveChanges: return {{"Save", R::Yes}, {"Don't Save", R::No}, {"Cancel", R::Cancel}};
        case MessageButtons::Recover: return {{"Recover", R::Yes}, {"Discard", R::No}, {"Later", R::Cancel}};
        case MessageButtons::Reload: return {{"Reload", R::Yes}, {"Keep Mine", R::No}, {"Cancel", R::Cancel}};
        case MessageButtons::ProjectPin: return {{"Update", R::Yes}, {"Open with its engine", R::No}, {"Cancel", R::Cancel}};
    }
    return {{"OK", R::Ok}};
}

// The font holds Latin-1: every other character is a question mark.
std::string latin1(std::string_view utf8) {
    std::string out;
    for (std::size_t i = 0; i < utf8.size(); ++i) {
        const auto c = static_cast<unsigned char>(utf8[i]);
        if (c < 0x80) out += static_cast<char>(c);
        else if ((c == 0xC2 || c == 0xC3) && i + 1 < utf8.size()) out += static_cast<char>((c & 0x03) << 6 | (static_cast<unsigned char>(utf8[++i]) & 0x3F));
        else if (c >= 0xC0) out += '?';
    }
    return out;
}

std::vector<std::string> wrapped(const std::string& text) {
    std::vector<std::string> lines;
    for (std::size_t at = 0; at <= text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        std::string line = text.substr(at, end - at);
        while (line.size() > kColumns) {
            std::size_t cut = line.rfind(' ', kColumns);
            if (cut == std::string::npos || cut == 0) cut = kColumns;
            lines.push_back(line.substr(0, cut));
            line.erase(0, line[cut] == ' ' ? cut + 1 : cut);
        }
        lines.push_back(std::move(line));
        at = end + 1;
    }
    return lines;
}

}  // namespace

bool x11_message_box(const MessageBoxDesc& desc, unsigned long parent, MessageResult& out) {
    const Api& x = api();
    std::string name;
    if (!x.error.empty() || !get_env("DISPLAY", name) || name.empty()) return false;
    XDisplay* const d = x.XOpenDisplay(nullptr);
    if (d == nullptr) return false;
    const XErrorHandler previous = x.XSetErrorHandler([](XDisplay*, XErrorEvent*) { return 0; });  // Xlib's own ends the process
    const int screen = x.XDefaultScreen(d);
    const std::vector<std::string> lines = wrapped(latin1(desc.text));
    std::vector<Button> buttons = buttons_of(desc.buttons);
    std::size_t longest = 0;
    for (const std::string& l : lines) longest = std::max(longest, l.size());
    int row = -kButtonGap;
    for (Button& b : buttons) {
        b.width = std::max(80, static_cast<int>(b.label.size()) * kGlyph + 24);
        row += b.width + kButtonGap;
    }
    const int width = 2 * kMargin + std::max({static_cast<int>(longest) * kGlyph, row, 240});
    const int buttons_y = kMargin + static_cast<int>(lines.size()) * kLine + kMargin, height = buttons_y + kButtonHeight + kMargin;
    for (int at = width - kMargin - row; Button& b : buttons) {
        b.x = at;
        at += b.width + kButtonGap;
    }
    const auto color = [&](unsigned short grey) {
        XColor c{};
        c.red = c.green = c.blue = grey;
        return x.XAllocColor(d, x.XDefaultColormap(d, screen), &c) != 0 ? c.pixel : 0ul;
    };
    const unsigned long back = color(0x2A00), text = color(0xF000), button = color(0x4A00);
    XSetWindowAttributes a{};
    a.background_pixel = back;
    a.event_mask = kKeyPressMask | kButtonPressMask | kExposureMask;
    const XWindow w = x.XCreateWindow(d, x.XDefaultRootWindow(d), std::max(0, (x.XDisplayWidth(d, screen) - width) / 2), std::max(0, (x.XDisplayHeight(d, screen) - height) / 2),
                                      static_cast<unsigned>(width), static_cast<unsigned>(height), 0, 0, kInputOutput, nullptr, kCWBackPixel | kCWEventMask, &a);
    const std::string title(desc.title);
    XSizeHints size{};
    size.flags = kPMinSize | kPMaxSize;
    size.min_width = size.max_width = width;
    size.min_height = size.max_height = height;
    x.Xutf8SetWMProperties(d, w, title.c_str(), title.c_str(), nullptr, 0, &size, nullptr, nullptr);
    const XAtom protocols = x.XInternAtom(d, "WM_PROTOCOLS", kFalse);
    XAtom close = x.XInternAtom(d, "WM_DELETE_WINDOW", kFalse);
    (void)x.XSetWMProtocols(d, w, &close, 1);
    const unsigned long dialog = x.XInternAtom(d, "_NET_WM_WINDOW_TYPE_DIALOG", kFalse);
    (void)x.XChangeProperty(d, w, x.XInternAtom(d, "_NET_WM_WINDOW_TYPE", kFalse), kAtomAtom, 32, kPropModeReplace, reinterpret_cast<const unsigned char*>(&dialog), 1);
    if (parent != 0) (void)x.XSetTransientForHint(d, w, parent);
    const XGraphics gc = x.XCreateGC(d, w, 0, nullptr);
    (void)x.XSetFont(d, gc, x.XLoadFont(d, "fixed"));
    (void)x.XMapRaised(d, w);

    const MessageResult safe = safe_answer(desc.buttons), by_return = default_answer(desc);
    const std::uint32_t terminations = termination_count();
    for (bool open = true; open;) {
        if (x.XPending(d) == 0) {
            // a SIGTERM counts as a request to end, which nobody else reads while the box is open
            if (termination_count() != terminations) { out = safe; break; }
            pollfd fd{x.XConnectionNumber(d), POLLIN, 0};
            (void)::poll(&fd, 1, 200);
            continue;
        }
        XEvent e;
        (void)x.XNextEvent(d, &e);
        if (e.type == kExpose) {
            (void)x.XSetForeground(d, gc, text);
            for (std::size_t i = 0; i < lines.size(); ++i) (void)x.XDrawString(d, w, gc, kMargin, kMargin + static_cast<int>(i) * kLine + 12, lines[i].data(), static_cast<int>(lines[i].size()));
            for (const Button& b : buttons) {
                (void)x.XSetForeground(d, gc, button);
                (void)x.XFillRectangle(d, w, gc, b.x, buttons_y, static_cast<unsigned>(b.width), kButtonHeight);
                (void)x.XSetForeground(d, gc, text);
                if (b.result == by_return) (void)x.XDrawRectangle(d, w, gc, b.x, buttons_y, static_cast<unsigned>(b.width - 1), kButtonHeight - 1);
                const int label = static_cast<int>(b.label.size());
                (void)x.XDrawString(d, w, gc, b.x + (b.width - label * kGlyph) / 2, buttons_y + kButtonHeight / 2 + 4, b.label.data(), label);
            }
        } else if (e.type == kKeyPress) {
            constexpr XKeySym kReturn = 0xff0d, kKeypadEnter = 0xff8d, kSpace = 0x20, kEscape = 0xff1b;
            const XKeySym key = x.XkbKeycodeToKeysym(d, static_cast<XKeyCode>(e.xkey.keycode), 0, 0);
            if (key == kReturn || key == kKeypadEnter || key == kSpace) { out = by_return; open = false; }
            else if (key == kEscape) { out = safe; open = false; }
        } else if (e.type == kButtonPress) {
            for (const Button& b : buttons)
                if (e.xbutton.x >= b.x && e.xbutton.x < b.x + b.width && e.xbutton.y >= buttons_y && e.xbutton.y < buttons_y + kButtonHeight) { out = b.result; open = false; }
        } else if (e.type == kClientMessage && e.xclient.message_type == protocols && static_cast<XAtom>(e.xclient.data.l[0]) == close) {
            out = safe;
            open = false;
        }
    }
    (void)x.XFreeGC(d, gc);
    (void)x.XCloseDisplay(d);
    (void)x.XSetErrorHandler(previous);
    return true;
}

}  // namespace jage::platform::linux_desktop
