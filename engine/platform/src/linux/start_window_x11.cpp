// The start window over Xlib on a connection of its own: its picture is the window's background, so the server draws it whenever it comes into sight (manual 04, "Start window").
#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

#include "../common/start_window.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/process.hpp"
#include "x11_api.hpp"

namespace jage::platform::start_window {
namespace {

using namespace x11;

class X11Surface final : public Surface {
public:
    X11Surface(const Api& x, const StartWindowDesc& desc) : x_(x), title_(desc.title), on_screen_of_(desc.on_screen_of), at_x_(desc.x), at_y_(desc.y) {}

    bool place(std::uint32_t& width, std::uint32_t& height, float& scale) override {
        display_ = x_.XOpenDisplay(nullptr);
        if (display_ == nullptr) return false;
        screen_ = x_.XDefaultScreen(display_);
        const XVisual* const visual = x_.XDefaultVisual(display_, screen_);
        // the one layout of pixels every desktop has
        if (x_.XDefaultDepth(display_, screen_) != 24 || visual->red_mask != 0xff0000 || visual->green_mask != 0xff00 || visual->blue_mask != 0xff) return false;
        const char* const resources = x_.XResourceManagerString(display_);
        scale = resources != nullptr ? scale_of(resources) : 1.0f;
        width_ = core::saturate_cast<int>(std::round(static_cast<float>(width) * scale));
        height_ = core::saturate_cast<int>(std::round(static_cast<float>(height) * scale));
        width = static_cast<std::uint32_t>(width_);
        height = static_cast<std::uint32_t>(height_);
        return true;
    }

    bool show(const std::vector<std::uint8_t>& rgba) override {
        const XWindow root = x_.XDefaultRootWindow(display_);
        int left = 0, top = 0;
        centre(root, left, top);
        XSetWindowAttributes a{};
        window_ = x_.XCreateWindow(display_, root, left, top, static_cast<unsigned>(width_), static_cast<unsigned>(height_), 0, 0, kInputOutput, nullptr, kCWBorderPixel, &a);
        picture_ = x_.XCreatePixmap(display_, window_, static_cast<unsigned>(width_), static_cast<unsigned>(height_), 24);
        graphics_ = x_.XCreateGC(display_, picture_, 0, nullptr);
        put(rgba, 0, static_cast<std::uint32_t>(height_));
        (void)x_.XSetWindowBackgroundPixmap(display_, window_, picture_);
        describe(left, top);
        (void)x_.XMapRaised(display_, window_);
        (void)x_.XSync(display_, kFalse);
        return true;
    }

    void rows(const std::vector<std::uint8_t>& rgba, std::uint32_t first, std::uint32_t count) override {
        put(rgba, first, count);
        (void)x_.XClearWindow(display_, window_);
        (void)x_.XFlush(display_);
    }

    void raise(const NativeSurface&) override {
        raises_ = true;  // for `wait`: the connection is the thread's
    }

    void wait(std::unique_lock<std::mutex>& lock, std::condition_variable& woken) override {
        if (!raises_) woken.wait(lock);
        if (!std::exchange(raises_, false)) return;
        (void)x_.XRaiseWindow(display_, window_);
        (void)x_.XFlush(display_);
    }

    void take_down() override {
        if (display_ == nullptr) return;
        if (window_ != 0) {
            (void)x_.XDestroyWindow(display_, window_);
            (void)x_.XFreeGC(display_, graphics_);
            (void)x_.XFreePixmap(display_, picture_);
            (void)x_.XSync(display_, kFalse);
        }
        (void)x_.XCloseDisplay(display_);
        display_ = nullptr;
    }

private:
    // on the monitor of the point, else on the pointer's, where a window manager opens the next window
    void centre(XWindow root, int& left, int& top) {
        int px = at_x_, py = at_y_, wx = 0, wy = 0, major = 0, error = 0, n = 0;
        XWindow on = 0, child = 0;
        unsigned keys = 0;
        if (!on_screen_of_ && x_.XQueryPointer(display_, root, &on, &child, &px, &py, &wx, &wy, &keys) == 0) px = py = 0;
        int x = 0, y = 0, w = x_.XDisplayWidth(display_, screen_), h = x_.XDisplayHeight(display_, screen_);
        XrrMonitor* const all = x_.has_randr && x_.XRRQueryExtension(display_, &major, &error) != 0 && x_.XRRQueryVersion(display_, &major, &error) != 0 && (major > 1 || error >= 5)
                                    ? x_.XRRGetMonitors(display_, root, kTrue, &n) : nullptr;
        for (int i = 0; all != nullptr && i < n; ++i) {
            const XrrMonitor& m = all[i];
            const bool here = px >= m.x && py >= m.y && px < m.x + m.width && py < m.y + m.height;
            if (!here && i != 0) continue;
            x = m.x; y = m.y; w = m.width; h = m.height;
            if (here) break;
        }
        if (all != nullptr) x_.XRRFreeMonitors(all);
        left = x + (w - width_) / 2;
        top = y + (h - height_) / 2;
    }

    void set(const char* name, XAtom type, const unsigned long* values, int count) {
        (void)x_.XChangeProperty(display_, window_, x_.XInternAtom(display_, name, kFalse), type, 32, kPropModeReplace, reinterpret_cast<const unsigned char*>(values), count);
    }

    // a splash window to the window manager: no frame, no keyboard, no place in the task bar
    void describe(int left, int top) {
        XWMHints wm{};
        wm.flags = kInputHint | kStateHint;
        wm.input = kFalse;
        wm.initial_state = kNormalState;
        XSizeHints size{};
        size.flags = kUSPosition | kPPosition | kPMinSize | kPMaxSize;
        size.x = left;
        size.y = top;
        size.min_width = size.max_width = width_;
        size.min_height = size.max_height = height_;
        std::string program = "jage";
        XClassHint name{program.data(), program.data()};
        x_.Xutf8SetWMProperties(display_, window_, title_.c_str(), title_.c_str(), nullptr, 0, &size, &wm, &name);
        const unsigned long kind = x_.XInternAtom(display_, "_NET_WM_WINDOW_TYPE_SPLASH", kFalse);
        set("_NET_WM_WINDOW_TYPE", kAtomAtom, &kind, 1);
        const unsigned long states[] = {x_.XInternAtom(display_, "_NET_WM_STATE_SKIP_TASKBAR", kFalse), x_.XInternAtom(display_, "_NET_WM_STATE_SKIP_PAGER", kFalse)};
        set("_NET_WM_STATE", kAtomAtom, states, 2);
        const unsigned long frame[] = {2, 0, 0, 0, 0};  // the decorations alone are named, and there are none
        set("_MOTIF_WM_HINTS", x_.XInternAtom(display_, "_MOTIF_WM_HINTS", kFalse), frame, 5);
        const unsigned long never = 0;  // no person asked for it: the focus stays where it is
        set("_NET_WM_USER_TIME", kAtomCardinal, &never, 1);
        const unsigned long pid = current_process_id();
        set("_NET_WM_PID", kAtomCardinal, &pid, 1);
    }

    void put(const std::vector<std::uint8_t>& rgba, std::uint32_t first, std::uint32_t count) {
        const std::size_t stride = static_cast<std::size_t>(width_) * 4;
        bytes_.assign(rgba.begin() + static_cast<std::ptrdiff_t>(stride * first), rgba.begin() + static_cast<std::ptrdiff_t>(stride * (std::size_t{first} + count)));
        for (std::size_t i = 0; i + 3 < bytes_.size(); i += 4) std::swap(bytes_[i], bytes_[i + 2]);  // blue first
        XImage image{};
        image.width = width_;
        image.height = static_cast<int>(count);
        image.format = kZPixmap;
        image.data = reinterpret_cast<char*>(bytes_.data());
        image.byte_order = image.bitmap_bit_order = kLsbFirst;
        image.bitmap_unit = image.bitmap_pad = 32;
        image.depth = 24;
        image.bytes_per_line = static_cast<int>(stride);
        image.bits_per_pixel = 32;
        image.red_mask = 0xff0000;
        image.green_mask = 0xff00;
        image.blue_mask = 0xff;
        if (x_.XInitImage(&image) == 0) return;
        (void)x_.XPutImage(display_, picture_, graphics_, &image, 0, 0, 0, static_cast<int>(first), static_cast<unsigned>(width_), count);
    }

    const Api& x_;
    XDisplay* display_ = nullptr;  // the thread's own connection
    std::string title_;
    bool on_screen_of_;
    int at_x_, at_y_;
    int screen_ = 0, width_ = 0, height_ = 0;
    XWindow window_ = 0;
    XId picture_ = 0;
    XGraphics graphics_ = nullptr;
    std::vector<std::uint8_t> bytes_;
    bool raises_ = false;
};

}  // namespace

std::unique_ptr<Surface> make_surface(const StartWindowDesc& desc) {
    const Api& x = api();
    std::string name;
    if (!x.error.empty() || !get_env("DISPLAY", name) || name.empty()) return nullptr;
    return std::make_unique<X11Surface>(x, desc);
}

}  // namespace jage::platform::start_window
