// Linux backend of foreground.hpp: the window manager's _NET_ACTIVE_WINDOW (EWMH) over libX11 loaded at run time; Wayland refuses.
#include <unistd.h>

#include <string>
#include <vector>

#include "jage/platform/foreground.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "x11_api.hpp"

namespace jage::platform {
namespace {

constexpr std::int64_t kShowWaitNs = 1'500'000'000;

using namespace x11;
constexpr long kSourcePager = 2;

int ignore_x_error(XDisplay*, XErrorEvent*) { return 0; }

// A connection to the X server with errors of vanished windows ignored while it is open.
class Connection {
public:
    explicit Connection(const Api& x) : x_(x) {
        display_ = x_.XOpenDisplay(nullptr);
        if (display_ != nullptr) {
            previous_ = x_.XSetErrorHandler(&ignore_x_error);
            root_ = x_.XDefaultRootWindow(display_);
        }
    }
    ~Connection() {
        if (display_ == nullptr) return;
        (void)x_.XSync(display_, 0);
        (void)x_.XSetErrorHandler(previous_);
        (void)x_.XCloseDisplay(display_);
    }
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    [[nodiscard]] bool open() const noexcept { return display_ != nullptr; }
    [[nodiscard]] XAtom atom(const char* name) const { return x_.XInternAtom(display_, name, 0); }
    // The 32-bit items of a property of the given type; Xlib hands them out as C longs.
    [[nodiscard]] std::vector<unsigned long> items(XWindow w, const char* property, XAtom type) const {
        std::vector<unsigned long> out;
        XAtom actual = 0;
        int format = 0;
        unsigned long count = 0, after = 0;
        unsigned char* data = nullptr;
        if (x_.XGetWindowProperty(display_, w, atom(property), 0, 4096, 0, type, &actual, &format, &count, &after, &data) == 0 && data != nullptr) {
            if (actual == type && format == 32) {
                const auto* longs = reinterpret_cast<const long*>(data);
                for (unsigned long i = 0; i < count; ++i) out.push_back(static_cast<unsigned long>(longs[i]));
            }
            (void)x_.XFree(data);
        }
        return out;
    }
    // An 8-bit text property; empty when the window has none.
    [[nodiscard]] std::string text(XWindow w, const char* property, XAtom type) const {
        std::string out;
        XAtom actual = 0;
        int format = 0;
        unsigned long count = 0, after = 0;
        unsigned char* data = nullptr;
        if (x_.XGetWindowProperty(display_, w, atom(property), 0, 1024, 0, type, &actual, &format, &count, &after, &data) == 0 && data != nullptr) {
            if (actual == type && format == 8) out.assign(reinterpret_cast<const char*>(data), count);
            (void)x_.XFree(data);
        }
        return out;
    }
    // _NET_WM_PID of a window of this machine; 0 for none, or a client on another host whose pid means something else there.
    [[nodiscard]] std::uint32_t pid_of(XWindow w) const {
        const std::vector<unsigned long> pid = items(w, "_NET_WM_PID", kAtomCardinal);
        if (pid.empty()) return 0;
        const std::string machine = text(w, "WM_CLIENT_MACHINE", kAtomString);
        if (!machine.empty()) {
            char host[256] = {};
            if (::gethostname(host, sizeof host - 1) == 0 && machine != host) return 0;
        }
        return static_cast<std::uint32_t>(pid[0]);
    }
    [[nodiscard]] XWindow active() const {
        const std::vector<unsigned long> a = items(root_, "_NET_ACTIVE_WINDOW", kAtomWindow);
        return a.empty() ? 0 : static_cast<XWindow>(a[0]);
    }
    [[nodiscard]] std::vector<unsigned long> clients() const { return items(root_, "_NET_CLIENT_LIST", kAtomWindow); }
    [[nodiscard]] bool activate(XWindow w) const {
        XEvent e{};
        e.xclient.type = kClientMessage;
        e.xclient.send_event = 1;
        e.xclient.display = display_;
        e.xclient.window = w;
        e.xclient.message_type = atom("_NET_ACTIVE_WINDOW");
        e.xclient.format = 32;
        e.xclient.data.l[0] = kSourcePager;
        const bool sent = x_.XSendEvent(display_, root_, 0, kSubstructureNotifyMask | kSubstructureRedirectMask, &e) != 0;
        (void)x_.XFlush(display_);
        return sent;
    }

private:
    const Api& x_;
    XDisplay* display_ = nullptr;
    XWindow root_ = 0;
    XErrorHandler previous_ = nullptr;
};

bool env_is(std::string_view name, std::string_view value) {
    std::string v;
    return get_env(name, v) && v == value;
}
bool env_set(std::string_view name) {
    std::string v;
    return get_env(name, v) && !v.empty();
}
bool wayland_session() { return env_is("XDG_SESSION_TYPE", "wayland") || (env_set("WAYLAND_DISPLAY") && !env_set("DISPLAY")); }

}  // namespace

bool raise_process_window(std::uint32_t pid, std::string& why) {
    const std::string who = "process " + std::to_string(pid);
    if (wayland_session()) {
        why = "Wayland grants activation only to the target with an xdg-activation token: no program can bring the window of " + who + " forward";
        return false;
    }
    if (!env_set("DISPLAY")) {
        why = "no X display (DISPLAY is not set): the window of " + who + " cannot be brought forward";
        return false;
    }
    const Api& x = api();
    if (!x.error.empty()) {
        why = x.error + ": the window of " + who + " cannot be brought forward";
        return false;
    }
    const Connection c(x);
    if (!c.open()) {
        why = "the X display cannot be opened: the window of " + who + " cannot be brought forward";
        return false;
    }
    const std::vector<unsigned long> clients = c.clients();
    if (clients.empty()) {
        why = "the window manager lists no windows (_NET_CLIENT_LIST): the window of " + who + " cannot be found";
        return false;
    }
    XWindow target = 0;
    for (const unsigned long w : clients) {
        if (pid != 0 && c.pid_of(static_cast<XWindow>(w)) == pid) {
            target = static_cast<XWindow>(w);
            break;
        }
    }
    if (target == 0) {
        why = who + " has no window the window manager lists";
        return false;
    }
    if (!c.activate(target)) {
        why = "the X server refused the activation request for the window of " + who;
        return false;
    }
    const std::int64_t start = monotonic_ns();
    while (c.active() != target && monotonic_ns() - start < kShowWaitNs) sleep_ns(20'000'000);
    if (c.active() == target) return true;
    const std::uint32_t front = c.active() != 0 ? c.pid_of(c.active()) : 0;
    why = "the window manager kept " + (front != 0 ? "the window of process " + std::to_string(front) : std::string("another window")) + " in front of " + who;
    return false;
}

std::uint32_t foreground_process_id() {
    if (wayland_session() || !env_set("DISPLAY")) return 0;
    const Api& x = api();
    if (!x.error.empty()) return 0;
    const Connection c(x);
    if (!c.open()) return 0;
    const XWindow a = c.active();
    return a != 0 ? c.pid_of(a) : 0;
}

}  // namespace jage::platform
