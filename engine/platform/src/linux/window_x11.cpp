// The X11 window system: windows with EWMH states, keys by their XKB position, text through the input method, XInput 2 raw motion.
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cfloat>
#include <clocale>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>

#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/integration.hpp"
#include "jage/platform/pen.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/time.hpp"
#include "cursor_x11.hpp"
#include "file_chooser.hpp"
#include "window_system.hpp"
#include "x11_api.hpp"
#include "x11_keys.hpp"
#include "x11_pen_translate.hpp"

namespace jage::platform::linux_desktop {
namespace {

using namespace x11;

constexpr std::int64_t kSelectionWaitNs = 1'000'000'000;
constexpr std::size_t kLargestDrop = std::size_t{64} << 20;  // of names, more than any selection of files holds
constexpr std::size_t kPieceBytes = 256 * 1024;  // of a picture for another program; every server takes a request of this size
constexpr std::uint32_t kLargestIcon = 256;
constexpr long kWindowEvents = kKeyPressMask | kKeyReleaseMask | kButtonPressMask | kButtonReleaseMask | kEnterWindowMask | kLeaveWindowMask | kPointerMotionMask |
                               kExposureMask | kStructureNotifyMask | kFocusChangeMask | kPropertyChangeMask;
constexpr unsigned kGrabEvents = static_cast<unsigned>(kButtonPressMask | kButtonReleaseMask | kPointerMotionMask | kEnterWindowMask | kLeaveWindowMask);

struct Rect {
    int x = 0, y = 0, width = 0, height = 0;
};
struct Monitor {
    std::string name;
    Rect area;
    bool primary = false;
    XId output = 0;
};
struct Atoms {
    XAtom wm_protocols, wm_delete_window, wm_state, net_wm_ping, net_wm_pid, net_wm_name, net_wm_icon_name, net_wm_icon, net_wm_user_time, net_wm_state,
        net_wm_state_fullscreen, net_wm_state_maximized_vert, net_wm_state_maximized_horz, net_wm_state_hidden, net_supported, net_supporting_wm_check,
        net_active_window, net_startup_id, utf8_string, clipboard, targets, multiple, timestamp, incr, text_plain_utf8, text_plain, jage_selection,
        clipboard_manager, save_targets, image_png, net_workarea, net_current_desktop, net_frame_extents;
};

struct DropAtoms {
    XAtom aware, enter, position, status, leave, drop, finished, selection, type_list, action_copy, uri_list, files, client_list;
};
// A drag of another program over a window of this one (XDND 5): its files are read at the first position, each position is answered once the program saw it.
struct Drag {
    XWindow source = 0;  // 0: none
    WindowId window = 0;
    bool files = false;      // it offers text/uri-list, and nothing yet says that it holds no file
    bool asked = false, pieces = false, read = false;  // the list: asked for, comes in pieces, is here
    std::string list;
    std::int64_t until = 0;  // the list's next piece is due
    int x = 0, y = 0;        // the last position on the root
    bool owed = false;       // a position without its XdndStatus
    bool told = false;       // the program got a FileDragMove since that position
    bool entered = false;    // the program knows of the drag
    bool dropped = false;    // the button went up
};

struct Window {
    WindowId id = 0;
    XWindow handle = 0;
    XIC ic = nullptr;
    int width = 0, height = 0;  // pixels, as the last ConfigureNotify said
    int x = 0, y = 0;           // on the root, valid while `placed`
    bool placed = false, resized = false, moved = false, exposed = false;  // the three last: events due at the end of the poll
    int seen_x = 0, seen_y = 0;
    float scale = 1.0f;
    bool high_dpi = true, resizable = true, positioned = false;  // the last: the window manager keeps the asked place
    int asked_x = 0, asked_y = 0;
    bool mapped = false, shown = false, minimized = false, focused = false, secure = false;
    bool captured = false, confined = false, grabbed = false;
    bool recentre = false;  // without XInput 2: the centre moves are read against is new
    CursorShape shape = CursorShape::Arrow, shown_shape = CursorShape::Arrow;  // asked for, and on the window while visible
    int free_x = 0, free_y = 0;  // on the root: where the capture took the cursor from
    bool fullscreen = false, exclusive = false, maximized = false;
    FileDrops drops = FileDrops::Off;
    Rect framed{};  // without a window manager: what a full-screen or maximised window goes back to
};

int to_pixels(std::uint32_t points, float scale) { return std::max(1, core::saturate_cast<int>(std::round(static_cast<float>(points) * scale))); }
std::uint32_t to_points(int pixels, float scale) { return core::saturate_cast<std::uint32_t>(std::round(static_cast<float>(pixels) / scale)); }

// A CARDINAL of a property as a length on the root.
int length_of(unsigned long v) { return static_cast<int>(std::min(v, 1ul << 24)); }

class X11System;
X11System* g_open = nullptr;

void utf8_append(std::string& out, std::uint32_t c) {
    if (c < 0x80) out += static_cast<char>(c);
    else if (c < 0x800) { out += static_cast<char>(0xC0 | (c >> 6)); out += static_cast<char>(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) { out += static_cast<char>(0xE0 | (c >> 12)); out += static_cast<char>(0x80 | ((c >> 6) & 0x3F)); out += static_cast<char>(0x80 | (c & 0x3F)); }
    else { out += static_cast<char>(0xF0 | (c >> 18)); out += static_cast<char>(0x80 | ((c >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((c >> 6) & 0x3F)); out += static_cast<char>(0x80 | (c & 0x3F)); }
}

// The next code point of well-formed UTF-8, 0xFFFD for a byte that starts none.
std::uint32_t utf8_next(std::string_view s, std::size_t& at) {
    const auto byte = [&](std::size_t i) { return static_cast<std::uint32_t>(static_cast<unsigned char>(s[i])); };
    const std::uint32_t first = byte(at++);
    if (first < 0x80) return first;
    const std::size_t more = first >= 0xF0 ? 3 : first >= 0xE0 ? 2 : first >= 0xC0 ? 1 : 0;
    if (more == 0 || at + more > s.size()) return 0xFFFD;
    std::uint32_t c = first & (0x3Fu >> more);
    for (std::size_t i = 0; i < more; ++i) c = (c << 6) | (byte(at++) & 0x3F);
    return c;
}

class X11System final : public WindowSystem {
public:
    explicit X11System(const Api& api) : x_(api) {}
    ~X11System() override;
    [[nodiscard]] bool open(std::string& why);

    bool alive() const noexcept override { return !dead_; }
    void poll() override;
    void wait(double timeout_seconds) override;
    void wake() noexcept override;

    bool create(WindowId id, const WindowDesc& desc) override;
    void destroy(WindowId id) noexcept override;
    void set_title(WindowId id, std::string_view title) override;
    void set_size(WindowId id, std::uint32_t width, std::uint32_t height) override;
    void set_position(WindowId id, std::int32_t x, std::int32_t y) override;
    void framebuffer_size(WindowId id, std::uint32_t& width, std::uint32_t& height) const noexcept override;
    float scale(WindowId id) const noexcept override { const Window* w = find(id); return w != nullptr ? w->scale : 1.0f; }
    NativeSurface surface(WindowId id) const noexcept override;
    void show(WindowId id, bool show) override;
    bool state(WindowId id, WindowState& out) override;
    bool stands(WindowId id, WindowPlace& out) override;
    void set_background(WindowId id, float r, float g, float b) override;
    void focus(WindowId id) override;
    bool focused(WindowId id) const noexcept override { const Window* w = find(id); return w != nullptr && w->focused; }
    void set_mode(WindowId id, WindowMode mode, std::uint32_t width, std::uint32_t height) override;
    WindowMode mode(WindowId id) const noexcept override;
    std::vector<DisplayResolution> resolutions(WindowId id) override;
    std::vector<DisplayInfo> displays() override;

    void mouse_position(WindowId id, float& x, float& y) noexcept override;
    bool post_pointer(WindowId id, EventType type, MouseButton button, float x, float y) override;
    void set_cursor_visible(bool visible) override;
    void set_shape(WindowId id, CursorShape shape) override;
    bool cursor_hidden() const noexcept override { return !cursor_visible_; }
    bool shape_shown(WindowId id, CursorShape shape) const noexcept override { const Window* w = find(id); return w != nullptr && w->shown_shape == shape; }
    void set_captured(WindowId id, bool captured) override;
    void set_confined(WindowId id, bool confined) override;
    void set_secure(WindowId id, bool secure) override;
    std::string key_label(Key key) override;
    std::string layout() override { return layout_; }
    bool clipboard(std::string& out) override;
    void set_clipboard(std::string_view text) override;
    [[nodiscard]] bool set_clipboard_png(std::span<const std::uint8_t> png) override;
    std::size_t icon_images() const noexcept override { return icon_images_; }
    void set_file_drops(WindowId id, FileDrops mode) override;
    WindowId focused_window() const noexcept override {
        for (const auto& [id, w] : windows_) if (w.focused) return id;
        return 0;
    }
    void lock_input(bool locked, std::uint32_t chooser) override;
    bool take_escape() noexcept override { return std::exchange(escape_, false); }

private:
    static int on_error(XDisplay* display, XErrorEvent* e);
    static int on_io_error(XDisplay* display);
    static void on_io_exit(XDisplay* display, void* self);
    static void on_im_destroyed(void* im, char* self, char*);

    [[nodiscard]] Window* find(WindowId id) noexcept { const auto it = windows_.find(id); return it == windows_.end() ? nullptr : &it->second; }
    [[nodiscard]] const Window* find(WindowId id) const noexcept { const auto it = windows_.find(id); return it == windows_.end() ? nullptr : &it->second; }
    [[nodiscard]] Window* by_handle(XWindow handle) noexcept {
        for (auto& [id, w] : windows_) if (w.handle == handle) return &w;
        return nullptr;
    }

    void intern_atoms();
    void open_input_method();
    void make_input_context(Window& w);
    void read_keymap();
    void read_layout();
    void read_scale(std::string_view resources);
    void read_icon();
    [[nodiscard]] const std::vector<Monitor>& monitors();
    [[nodiscard]] Rect work_area(const Rect& monitor) const;
    [[nodiscard]] Monitor monitor_of(Window& w);
    void place(Window& w);

    void dispatch(XEvent& e);
    void key_press(Window& w, XKeyEvent& e, bool filtered);
    void key_release(Window& w, const XKeyEvent& e);
    void button(Window& w, const XButtonEvent& e);
    void configure(Window& w, const XConfigureEvent& e);
    void property(Window& w, const XPropertyEvent& e);
    void client_message(Window& w, XClientMessageEvent& e);
    void raw_motion(const XiRawEvent& e);
    void flush_motion();
    void end_poll();
    void serve_selection(const XSelectionRequestEvent& e);
    [[nodiscard]] bool write_selection(XWindow requestor, XAtom target, XAtom property);
    [[nodiscard]] bool wait_selection(XAtom selection, XAtom target, XEvent& out);
    void hand_over_clipboard();
    [[nodiscard]] bool own_clipboard();
    void next_piece(const XPropertyEvent& e);
    void serve_transfers();

    void open_drops();
    [[nodiscard]] bool locked_out(const XEvent& e);
    void raise_chooser(XTime at);
    [[nodiscard]] bool drag_message(Window& w, const XClientMessageEvent& e);
    void drag_enter(const Window& w, const XClientMessageEvent& e);
    void drag_list(const XSelectionEvent& e);
    void drag_piece(const XPropertyEvent& e);
    void drag_read();
    void drag_move(EventType type);
    void drag_leave();
    void drag_status(bool accept);
    void drag_finished(bool accept);
    void drag_over();
    void settle_drag();
    void tell_source(XAtom message, long second, long fourth, long fifth) const;

    [[nodiscard]] bool window_manager() const;
    [[nodiscard]] std::vector<unsigned long> longs(XWindow w, XAtom property, XAtom type) const;
    [[nodiscard]] std::string bytes(XWindow w, XAtom property, bool remove) const;
    void ask_root(XWindow w, XAtom message, std::initializer_list<long> data) const;
    void change_state(Window& w, bool on, XAtom first, XAtom second = 0);
    void size_hints(const Window& w, int width, int height) const;
    void apply_cursor(Window& w);
    void apply_grab(Window& w);
    void select_raw_motion(bool on);
    void push(EventType type, const Window& w) const { Event e; e.type = type; e.window = w.id; backend::queue_event(e); }
    [[nodiscard]] Modifiers modifiers(unsigned state) const noexcept {
        return Modifiers{(state & kShiftMask) != 0, (state & kControlMask) != 0, (state & kMod1Mask) != 0, (state & kMod4Mask) != 0};
    }
    void push_pointer(EventType type, const Window& w, int x, int y, unsigned state, MouseButton b = MouseButton::Left) const;
    void set_longs(XWindow w, XAtom property, XAtom type, std::span<const unsigned long> values) const {
        (void)x_.XChangeProperty(display_, w, property, type, 32, kPropModeReplace, reinterpret_cast<const unsigned char*>(values.data()), static_cast<int>(values.size()));
    }
    void set_text(XWindow w, XAtom property, XAtom type, std::string_view text) const {
        (void)x_.XChangeProperty(display_, w, property, type, 8, kPropModeReplace, reinterpret_cast<const unsigned char*>(text.data()), static_cast<int>(text.size()));
    }

    const Api& x_;
    XDisplay* display_ = nullptr;
    int screen_ = 0, wake_ = -1;
    XWindow root_ = 0, helper_ = 0;  // helper_: an unmapped window that owns the selections and the labels' input context
    Atoms atom_{};
    bool dead_ = false;
    std::map<WindowId, Window> windows_;

    XIM im_ = nullptr;
    XIC label_ic_ = nullptr;
    bool im_external_ = false, im_lost_ = false;
    std::array<Key, 256> keys_{};
    std::array<XTime, 256> key_time_{};  // of a key code's last press: an input method hands a press back with the time it had
    std::array<bool, 256> key_down_{};
    int xkb_event_ = -1;
    unsigned group_ = 0;
    std::string layout_;

    int xi_opcode_ = -1;
    [[nodiscard]] std::uint32_t tablet_of(int device, std::string_view name) const;
    void read_pens();                      // the pens that are there, asked for again when a device comes or goes
    void select_pens(XWindow window) const;
    void pen_event(const XiDeviceEvent& e);
    void push_pen();
    PenTranslator pens_;
    std::vector<int> pen_devices_;
    std::vector<Event> pen_out_;
    XTime pen_time_ = 0;                   // of the last pen events, and the kinds of the pointer's own events for them, one bit each
    unsigned pen_kinds_ = 0;
    bool raw_selected_ = false;
    std::map<int, std::array<bool, 2>> absolute_;  // by device: whether its x and y valuators are positions
    std::map<int, std::array<double, 2>> absolute_last_;
    double motion_x_ = 0, motion_y_ = 0;  // of the captured window since the last event, in pixels

    int randr_event_ = -1;
    bool monitors_known_ = false;
    std::vector<Monitor> monitors_;
    float scale_ = 1.0f;
    XId blank_cursor_ = 0, arrow_cursor_ = 0;
    bool cursor_visible_ = true;
    std::vector<unsigned long> icon_;
    std::size_t icon_images_ = 0;
    std::string clipboard_;
    bool owns_clipboard_ = false;
    std::shared_ptr<const std::string> clipboard_png_;  // a copied picture; the text is empty then
    struct Transfer { XWindow to = 0; XAtom property = 0; std::shared_ptr<const std::string> data; std::size_t at = 0; std::int64_t until = 0; };
    std::vector<Transfer> transfers_;  // pictures on their way in pieces
    XTime last_time_ = kCurrentTime;
    XWindow drop_helper_ = 0;  // an unmapped window that gets a drag's files: a clipboard read takes the events of helper_ away
    DropAtoms drop_atom_{};
    Drag drag_;
    bool drag_queued_ = false;              // its last step queued an event
    bool locked_ = false, escape_ = false;  // a file chooser is open; Escape was pressed since
    std::uint32_t chooser_ = 0;             // the program that shows it, 0 unknown
    std::uint32_t dropped_presses_ = 0;     // by button: its release is dropped too
};

// ---- the connection ----

int X11System::on_error(XDisplay* display, XErrorEvent* e) {
    static int reported = 0;
    // a window that went between a request and its arrival is the usual one
    if (g_open != nullptr && display == g_open->display_ && reported < 8) {
        ++reported;
        core::emit(core::Severity::Info, "platform", "X11 error " + std::to_string(e->error_code) + " on request " + std::to_string(e->request_code) + "." + std::to_string(e->minor_code));
    }
    return 0;
}

// The server closed the connection: the session ends or the display went. Xlib calls this once, from whichever call met it.
int X11System::on_io_error(XDisplay* display) {
    if (g_open != nullptr && display == g_open->display_ && !g_open->dead_) {
        g_open->dead_ = true;
        core::emit(core::Severity::Warning, "platform", "the X server closed the connection: the game saves and quits");
        announce_session_end();
    }
    return 0;
}
void X11System::on_io_exit(XDisplay*, void*) {}

void X11System::on_im_destroyed(void*, char* self, char*) {
    auto* s = reinterpret_cast<X11System*>(self);
    s->im_ = nullptr;
    s->label_ic_ = nullptr;
    for (auto& [id, w] : s->windows_) w.ic = nullptr;
    s->im_lost_ = true;
}

void X11System::intern_atoms() {
    const auto a = [this](const char* name) { return x_.XInternAtom(display_, name, kFalse); };
    atom_ = Atoms{a("WM_PROTOCOLS"), a("WM_DELETE_WINDOW"), a("WM_STATE"), a("_NET_WM_PING"), a("_NET_WM_PID"), a("_NET_WM_NAME"), a("_NET_WM_ICON_NAME"),
                  a("_NET_WM_ICON"), a("_NET_WM_USER_TIME"), a("_NET_WM_STATE"), a("_NET_WM_STATE_FULLSCREEN"), a("_NET_WM_STATE_MAXIMIZED_VERT"),
                  a("_NET_WM_STATE_MAXIMIZED_HORZ"), a("_NET_WM_STATE_HIDDEN"), a("_NET_SUPPORTED"), a("_NET_SUPPORTING_WM_CHECK"), a("_NET_ACTIVE_WINDOW"),
                  a("_NET_STARTUP_ID"), a("UTF8_STRING"), a("CLIPBOARD"), a("TARGETS"), a("MULTIPLE"), a("TIMESTAMP"), a("INCR"), a("text/plain;charset=utf-8"),
                  a("text/plain"), a("JAGE_SELECTION"), a("CLIPBOARD_MANAGER"), a("SAVE_TARGETS"), a("image/png"),
                  a("_NET_WORKAREA"), a("_NET_CURRENT_DESKTOP"), a("_NET_FRAME_EXTENTS")};
}

bool X11System::open(std::string& why) {
    std::string name;
    if (!get_env("DISPLAY", name) || name.empty()) { why = "no X display (DISPLAY is not set)"; return false; }
    display_ = x_.XOpenDisplay(nullptr);
    if (display_ == nullptr) { why = "the X display " + name + " cannot be opened"; return false; }
    g_open = this;
    (void)x_.XSetErrorHandler(&on_error);
    (void)x_.XSetIOErrorHandler(&on_io_error);
    if (x_.XSetIOErrorExitHandler != nullptr) x_.XSetIOErrorExitHandler(display_, &on_io_exit, this);
    wake_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    screen_ = x_.XDefaultScreen(display_);
    root_ = x_.XDefaultRootWindow(display_);
    intern_atoms();
    helper_ = x_.XCreateWindow(display_, root_, -1, -1, 1, 1, 0, 0, kInputOnly, nullptr, 0, nullptr);
    (void)x_.XSelectInput(display_, helper_, kPropertyChangeMask);
    open_drops();
    (void)x_.XSelectInput(display_, root_, kPropertyChangeMask);  // the desktop's scale changes there

    const char nothing[1] = {0};
    const XId pixmap = x_.XCreateBitmapFromData(display_, root_, nothing, 1, 1);
    XColor black{};
    blank_cursor_ = x_.XCreatePixmapCursor(display_, pixmap, pixmap, &black, &black, 0, 0);
    (void)x_.XFreePixmap(display_, pixmap);
    constexpr unsigned kLeftPointer = 68;
    arrow_cursor_ = x_.XCreateFontCursor(display_, kLeftPointer);

    int opcode = 0, event = 0, error = 0, major = 1, minor = 0;
    if (x_.XkbQueryExtension(display_, &opcode, &event, &error, &major, &minor) != 0) {
        xkb_event_ = event;
        int supported = 0;
        (void)x_.XkbSetDetectableAutoRepeat(display_, kTrue, &supported);
        constexpr unsigned kMaps = (1u << kXkbNewKeyboardNotify) | (1u << kXkbMapNotify);
        (void)x_.XkbSelectEvents(display_, kXkbUseCoreKbd, kMaps, kMaps);
        (void)x_.XkbSelectEventDetails(display_, kXkbUseCoreKbd, static_cast<unsigned>(kXkbStateNotify), kXkbGroupStateMask, kXkbGroupStateMask);
    }
    read_keymap();
    read_layout();
    if (x_.has_input && x_.XQueryExtension(display_, "XInputExtension", &opcode, &event, &error) != 0) {
        major = 2;
        minor = 2;  // from 2.1 on raw motion also arrives while the pointer is grabbed
        if (x_.XIQueryVersion(display_, &major, &minor) == kSuccess && (major > 2 || minor >= 1)) xi_opcode_ = opcode;
        if (xi_opcode_ >= 0) {
            unsigned char bits[(kXiHierarchyChanged >> 3) + 1] = {};
            bits[kXiHierarchyChanged >> 3] = static_cast<unsigned char>(1u << (kXiHierarchyChanged & 7));
            XiEventMask mask{kXiAllDevices, sizeof bits, bits};
            (void)x_.XISelectEvents(display_, root_, &mask, 1);
            read_pens();
        }
    }
    if (x_.has_randr && x_.XRRQueryExtension(display_, &event, &error) != 0 && x_.XRRQueryVersion(display_, &major, &minor) != 0 && (major > 1 || minor >= 5)) {
        randr_event_ = event;
        x_.XRRSelectInput(display_, root_, kXrrScreenChangeMask | kXrrCrtcChangeMask | kXrrOutputChangeMask);
    }
    if (const char* resources = x_.XResourceManagerString(display_); resources != nullptr) read_scale(resources);
    read_icon();
    open_input_method();
    return true;
}

X11System::~X11System() {
    if (display_ != nullptr && !dead_) {
        for (auto& [id, w] : windows_) {
            if (w.ic != nullptr) x_.XDestroyIC(w.ic);
            (void)x_.XDestroyWindow(display_, w.handle);
        }
        hand_over_clipboard();
        if (label_ic_ != nullptr) x_.XDestroyIC(label_ic_);
        if (im_ != nullptr) (void)x_.XCloseIM(im_);
        x11::forget_display_cursors(display_);
        (void)x_.XCloseDisplay(display_);
    }
    g_open = nullptr;
    if (wake_ >= 0) (void)::close(wake_);
}

void X11System::wait(double timeout_seconds) {
    drag_queued_ = false;
    if (!dead_) settle_drag();
    if (drag_queued_) return;  // what it queued waits for no X event
    const std::int64_t end = monotonic_ns() + static_cast<std::int64_t>(timeout_seconds * 1e9);
    while (!dead_ && x_.XPending(display_) == 0) {
        const std::int64_t left = end - monotonic_ns();
        if (left <= 0) return;
        // a driver on the render thread may read the connection and leave an event in Xlib's queue: never sleep long on the socket alone
        const int ms = static_cast<int>(std::min<std::int64_t>((left + 999'999) / 1'000'000, 100));
        pollfd fds[2] = {{x_.XConnectionNumber(display_), POLLIN, 0}, {wake_, POLLIN, 0}};
        if (::poll(fds, 2, ms) > 0 && (fds[1].revents & POLLIN) != 0) {
            std::uint64_t count = 0;
            (void)!::read(wake_, &count, sizeof count);
            return;
        }
    }
}

void X11System::wake() noexcept {
    const std::uint64_t one = 1;
    (void)!::write(wake_, &one, sizeof one);
}

// ---- the keyboard ----

// Opened in the user's locale, which is put back: only the input method reads it.
void X11System::open_input_method() {
    im_lost_ = false;
    const char* current = std::setlocale(LC_CTYPE, nullptr);
    const std::string before = current != nullptr ? current : "C";
    // the composing keys of a process without a UTF-8 locale come from C.UTF-8
    if (std::setlocale(LC_CTYPE, "") == nullptr || std::strcmp(std::setlocale(LC_CTYPE, nullptr), "C") == 0 || x_.XSupportsLocale() == 0) (void)std::setlocale(LC_CTYPE, "C.UTF-8");
    std::string wanted;
    const std::size_t at = get_env("XMODIFIERS", wanted) ? wanted.find("@im=") : std::string::npos;
    const std::string method = at == std::string::npos ? std::string() : wanted.substr(at + 4);
    im_external_ = false;
    if (!method.empty() && method.rfind("none", 0) != 0 && method.rfind("local", 0) != 0 && x_.XSetLocaleModifiers("") != nullptr) {
        im_ = x_.XOpenIM(display_, nullptr, nullptr, nullptr);
        im_external_ = im_ != nullptr;
    }
    if (im_ == nullptr && x_.XSetLocaleModifiers("@im=none") != nullptr) im_ = x_.XOpenIM(display_, nullptr, nullptr, nullptr);
    (void)std::setlocale(LC_CTYPE, before.c_str());
    if (im_ == nullptr) {
        core::emit(core::Severity::Warning, "platform", "X11 opened no input method: keys type Latin letters without dead keys");
        return;
    }
    XImCallback gone{reinterpret_cast<char*>(this), &on_im_destroyed};
    (void)x_.XSetIMValues(im_, "destroyCallback", &gone, nullptr);
    label_ic_ = x_.XCreateIC(im_, "inputStyle", kXimPreeditNothing | kXimStatusNothing, "clientWindow", helper_, "focusWindow", helper_, nullptr);
    for (auto& [id, w] : windows_) make_input_context(w);
}

void X11System::make_input_context(Window& w) {
    if (im_ == nullptr || w.ic != nullptr) return;
    w.ic = x_.XCreateIC(im_, "inputStyle", kXimPreeditNothing | kXimStatusNothing, "clientWindow", w.handle, "focusWindow", w.handle, nullptr);
    if (w.ic == nullptr) return;
    unsigned long filter = 0;
    if (x_.XGetICValues(w.ic, "filterEvents", &filter, nullptr) == nullptr) (void)x_.XSelectInput(display_, w.handle, kWindowEvents | static_cast<long>(filter));
    if (w.focused && !w.secure) x_.XSetICFocus(w.ic);
}

void X11System::read_keymap() {
    keys_.fill(Key::Unknown);
    XkbDesc* desc = x_.XkbGetMap(display_, 0, kXkbUseCoreKbd);
    if (desc == nullptr) return;
    (void)x_.XkbGetNames(display_, kXkbKeyNamesMask | kXkbKeyAliasesMask, desc);
    const auto text = [](const char (&name)[4]) { return std::string_view(name, ::strnlen(name, 4)); };
    if (const XkbNames* names = desc->names; names != nullptr && names->keys != nullptr) {
        for (unsigned code = desc->min_key_code; code <= desc->max_key_code; ++code) {
            Key key = key_from_xkb_name(text(names->keys[code].name));
            for (unsigned i = 0; key == Key::Unknown && names->key_aliases != nullptr && i < names->num_key_aliases; ++i)
                if (std::memcmp(names->key_aliases[i].real, names->keys[code].name, 4) == 0) key = key_from_xkb_name(text(names->key_aliases[i].alias));
            keys_[code] = key;
        }
    }
    x_.XkbFreeKeyboard(desc, 0, kTrue);
}

// The active group and its name ("German"), the layout's id.
void X11System::read_layout() {
    layout_.clear();
    XkbState state{};
    if (x_.XkbGetState(display_, kXkbUseCoreKbd, &state) != kSuccess) return;
    group_ = state.group & 3u;
    XkbDesc* desc = x_.XkbGetMap(display_, 0, kXkbUseCoreKbd);
    if (desc == nullptr) return;
    (void)x_.XkbGetNames(display_, kXkbGroupNamesMask, desc);
    if (desc->names != nullptr && desc->names->groups[group_] != 0) {
        if (char* name = x_.XGetAtomName(display_, desc->names->groups[group_]); name != nullptr) {
            layout_ = name;
            (void)x_.XFree(name);
        }
    }
    x_.XkbFreeKeyboard(desc, 0, kTrue);
}

std::string X11System::key_label(Key key) {
    const auto at = std::find(keys_.begin() + 8, keys_.end(), key);
    if (dead_ || at == keys_.end()) return {};
    const auto code = static_cast<XKeyCode>(at - keys_.begin());
    const XKeySym base = x_.XkbKeycodeToKeysym(display_, code, static_cast<int>(group_), 0);
    if (const std::string_view dead = dead_key_label(base); !dead.empty()) return std::string(dead);
    XKeySym lower = base, upper = base;
    x_.XConvertCase(base, &lower, &upper);
    XKeyEvent e{};
    e.type = kKeyPress;
    e.display = display_;
    e.window = helper_;
    e.root = root_;
    e.keycode = code;
    e.state = group_ << 13 | (upper != lower ? kShiftMask : 0u);  // bits 13 and 14 are XKB's group
    char text[32];
    XKeySym symbol = 0;
    int status = 0;
    std::string label;
    if (label_ic_ != nullptr) {
        const int n = x_.Xutf8LookupString(label_ic_, &e, text, sizeof text, &symbol, &status);
        if (n > 0 && (status == kXLookupChars || status == kXLookupBoth)) label.assign(text, static_cast<std::size_t>(n));
    } else {
        const int n = x_.XLookupString(&e, text, sizeof text, &symbol, nullptr);
        for (int i = 0; i < n; ++i) utf8_append(label, static_cast<unsigned char>(text[i]));
    }
    return label.empty() || static_cast<unsigned char>(label[0]) <= ' ' || label[0] == 0x7F ? std::string() : label;
}

void X11System::key_press(Window& w, XKeyEvent& e, bool filtered) {
    const unsigned code = e.keycode < 256 ? e.keycode : 0;
    Modifiers mods = modifiers(e.state);
    if (code != 0) {
        const Key key = keys_[code];
        // an input method filters a press and hands it back: it counts once, and an editing key only when the method did not take it
        const bool again = key_time_[code] != 0 && static_cast<std::int32_t>(static_cast<std::uint32_t>(e.time - key_time_[code])) <= 0;
        const bool held = filtered && im_external_ && !w.secure && editing_key(key);
        if (!again && !held) {
            key_time_[code] = e.time;
            Event k;
            k.type = EventType::KeyDown;
            k.window = w.id;
            k.key = key;
            k.printed = printed_key(key);
            k.native_key = code;
            k.repeat = std::exchange(key_down_[code], true);
            if (key == Key::LeftShift || key == Key::RightShift) mods.shift = true;
            if (key == Key::LeftControl || key == Key::RightControl) mods.control = true;
            if (key == Key::LeftAlt) mods.alt = true;
            if (key == Key::LeftSuper || key == Key::RightSuper) mods.super = true;
            k.mods = mods;
            backend::queue_event(k);
        }
    }
    if (filtered) return;
    // a shortcut types nothing; what an input method commits has no key code
    if (code != 0 && (e.state & (kControlMask | kMod1Mask | kMod4Mask)) != 0) return;
    std::array<char, 64> small{};
    std::string text;
    XKeySym symbol = 0;
    if (w.ic != nullptr) {
        int status = 0;
        int n = x_.Xutf8LookupString(w.ic, &e, small.data(), static_cast<int>(small.size()), &symbol, &status);
        if (status == kXBufferOverflow) {
            text.resize(static_cast<std::size_t>(n));
            n = x_.Xutf8LookupString(w.ic, &e, text.data(), n, &symbol, &status);
            text.resize(static_cast<std::size_t>(std::max(n, 0)));
        } else if (n > 0) {
            text.assign(small.data(), static_cast<std::size_t>(n));
        }
        if (status != kXLookupChars && status != kXLookupBoth) return;
    } else {
        const int n = x_.XLookupString(&e, small.data(), static_cast<int>(small.size()), &symbol, nullptr);
        for (int i = 0; i < n; ++i) utf8_append(text, static_cast<unsigned char>(small[static_cast<std::size_t>(i)]));
    }
    for (std::size_t at = 0; at < text.size();) {
        Event t;
        t.type = EventType::Text;
        t.window = w.id;
        t.codepoint = utf8_next(text, at);
        if (t.codepoint >= 0x20 && (t.codepoint < 0x7F || t.codepoint > 0x9F)) backend::queue_event(t);
    }
}

void X11System::key_release(Window& w, const XKeyEvent& e) {
    const unsigned code = e.keycode < 256 ? e.keycode : 0;
    if (code == 0 || !std::exchange(key_down_[code], false)) return;
    Event k;
    k.type = EventType::KeyUp;
    k.window = w.id;
    k.key = keys_[code];
    k.printed = printed_key(k.key);
    k.native_key = code;
    k.mods = modifiers(e.state);
    if (k.key == Key::LeftShift || k.key == Key::RightShift) k.mods.shift = false;
    if (k.key == Key::LeftControl || k.key == Key::RightControl) k.mods.control = false;
    if (k.key == Key::LeftAlt) k.mods.alt = false;
    if (k.key == Key::LeftSuper || k.key == Key::RightSuper) k.mods.super = false;
    backend::queue_event(k);
}

// ---- the pointer ----

void X11System::push_pointer(EventType type, const Window& w, int x, int y, unsigned state, MouseButton b) const {
    Event e;
    e.type = type;
    e.window = w.id;
    e.button = b;
    e.pointer_kind = PointerKind::Mouse;
    e.pressure = type == EventType::MouseDown || (type == EventType::MouseMove && (state & kButton1Mask) != 0) ? 1.0f : 0.0f;
    e.x = static_cast<float>(x) / w.scale;
    e.y = static_cast<float>(y) / w.scale;
    e.mods = modifiers(state);
    backend::queue_event(e);
}

void X11System::button(Window& w, const XButtonEvent& e) {
    const bool down = e.type == kButtonPress;
    if (e.button >= 4 && e.button <= 7) {
        if (!down) return;
        Event s;
        s.type = EventType::MouseScroll;
        s.window = w.id;
        s.pointer_kind = PointerKind::Mouse;
        s.pressure = 0.0f;
        s.x = e.button == 7 ? 1.0f : e.button == 6 ? -1.0f : 0.0f;
        s.y = e.button == 4 ? 1.0f : e.button == 5 ? -1.0f : 0.0f;
        s.mods = modifiers(e.state);
        backend::queue_event(s);
        return;
    }
    MouseButton b = MouseButton::Left;
    switch (e.button) {
        case 1: break;
        case 2: b = MouseButton::Middle; break;
        case 3: b = MouseButton::Right; break;
        case 8: b = MouseButton::Button4; break;
        case 9: b = MouseButton::Button5; break;
        default: return;
    }
    push_pointer(down ? EventType::MouseDown : EventType::MouseUp, w, e.x, e.y, e.state, b);
}

void X11System::read_pens() {
    pen_devices_.clear();
    int n = 0;
    if (XiDeviceInfo* info = x_.XIQueryDevice(display_, kXiAllDevices, &n); info != nullptr) {
        std::vector<PenAxis> axes;
        for (int i = 0; i < n; ++i) {
            const XiDeviceInfo& d = info[i];
            if (d.use != kXiSlavePointer || d.enabled == 0) continue;
            axes.clear();
            for (int k = 0; k < d.num_classes; ++k) {
                const XiValuatorClass* c = d.classes[k];
                if (c->type != kXiValuatorClass) continue;
                PenAxis& a = axes.emplace_back(PenAxis{c->number, {}, c->min, c->max, c->value, c->mode == kXiModeAbsolute});
                if (c->label == 0) continue;
                if (char* label = x_.XGetAtomName(display_, c->label); label != nullptr) { a.label = label; (void)x_.XFree(label); }
            }
            const std::string_view name = d.name != nullptr ? d.name : "";
            if (pens_.add(d.deviceid, name, axes, tablet_of(d.deviceid, name))) pen_devices_.push_back(d.deviceid);
        }
        x_.XIFreeDeviceInfo(info);
    }
    pens_.keep(pen_devices_, pen_out_);
    push_pen();
    for (const auto& [id, w] : windows_) select_pens(w.handle);
}

// Maker and model of the device's USB side; a server under a compositor knows neither, so its tablets share their device's name.
std::uint32_t X11System::tablet_of(int device, std::string_view name) const {
    XAtom type = 0;
    int format = 0;
    unsigned long count = 0, after = 0;
    unsigned char* data = nullptr;
    std::string key;
    const XAtom product = x_.XInternAtom(display_, "Device Product ID", kTrue);
    if (product != 0 && x_.XIGetProperty(display_, device, product, 0, 2, kFalse, 0, &type, &format, &count, &after, &data) == kSuccess && data != nullptr) {
        // unlike a window's property these items are 32 bits wide in memory
        std::uint32_t id[2] = {0, 0};
        if (format == 32 && count == 2) { std::memcpy(id, data, sizeof id); key = usb_key(id[0], id[1]); }
        (void)x_.XFree(data);
    }
    const std::string own = tablet_name(name);
    return pen_tablet(key.empty() ? own : key, own);
}

// The pens' own events, beside the pointer's: a machine without a pen has the pointer's alone.
void X11System::select_pens(XWindow window) const {
    for (const int device : pen_devices_) {
        unsigned char bits[1] = {static_cast<unsigned char>((1u << kXiButtonPress) | (1u << kXiButtonRelease) | (1u << kXiMotion))};
        XiEventMask mask{device, sizeof bits, bits};
        (void)x_.XISelectEvents(display_, window, &mask, 1);
    }
}

void X11System::push_pen() {
    for (const Event& e : pen_out_) backend::queue_event(e);
    pen_out_.clear();
}

void X11System::pen_event(const XiDeviceEvent& e) {
    const Window* w = by_handle(e.event);
    if (w == nullptr || !pens_.knows(e.deviceid)) return;
    if (std::exchange(pen_time_, e.time) != e.time) pen_kinds_ = 0;
    last_time_ = e.time;
    pen_kinds_ |= 1u << (e.evtype == kXiButtonPress ? kButtonPress : e.evtype == kXiButtonRelease ? kButtonRelease : kMotionNotify);
    const bool tip = e.buttons.mask_len == 0 || (e.buttons.mask[0] & (1u << 1)) != 0;
    std::array<PenValue, 16> values;
    std::size_t count = 0;
    const double* value = e.valuators.values;
    for (int axis = 0; axis < e.valuators.mask_len * 8; ++axis) {
        if ((e.valuators.mask[axis >> 3] & (1u << (axis & 7))) == 0) continue;
        if (count < values.size()) values[count++] = {axis, *value};
        ++value;
    }
    const PenPacket packet{e.deviceid, e.detail, static_cast<float>(e.event_x) / w->scale, static_cast<float>(e.event_y) / w->scale, {values.data(), count}, modifiers(static_cast<unsigned>(e.mods.effective)), tip};
    pens_.take(e.evtype == kXiButtonPress ? PenMessage::Press : e.evtype == kXiButtonRelease ? PenMessage::Release : PenMessage::Motion, packet, w->id, pen_out_);
    push_pen();
}

void X11System::raw_motion(const XiRawEvent& e) {
    if (pens_.knows(e.sourceid)) return;  // a pen brings its places itself
    auto it = absolute_.find(e.sourceid);
    if (it == absolute_.end()) {
        std::array<bool, 2> absolute{};
        int n = 0;
        if (XiDeviceInfo* info = x_.XIQueryDevice(display_, e.sourceid, &n); info != nullptr) {
            for (int i = 0; n > 0 && i < info->num_classes; ++i) {
                const XiValuatorClass* c = info->classes[i];
                if (c->type == kXiValuatorClass && (c->number == 0 || c->number == 1)) absolute[static_cast<std::size_t>(c->number)] = c->mode == kXiModeAbsolute;
            }
            x_.XIFreeDeviceInfo(info);
        }
        it = absolute_.emplace(e.sourceid, absolute).first;
    }
    double delta[2] = {0, 0};
    const double* value = e.valuators.values;
    for (std::size_t axis = 0; axis < 2; ++axis) {
        if (e.valuators.mask_len == 0 || (e.valuators.mask[0] & (1u << axis)) == 0) continue;
        const double v = *value++;
        if (!it->second[axis]) { delta[axis] = v; continue; }
        // a tablet or a remote desktop sends positions: the motion is what lies between two of them
        auto [last, first] = absolute_last_.try_emplace(e.sourceid, std::array<double, 2>{DBL_MAX, DBL_MAX});
        if (last->second[axis] != DBL_MAX) delta[axis] = v - last->second[axis];
        last->second[axis] = v;
    }
    motion_x_ += delta[0];
    motion_y_ += delta[1];
}

// The captured window's motion since the last event of another kind, as one move.
void X11System::flush_motion() {
    if (motion_x_ == 0 && motion_y_ == 0) return;
    const double dx = std::exchange(motion_x_, 0), dy = std::exchange(motion_y_, 0);
    for (auto& [id, w] : windows_) {
        if (!w.captured || !w.focused) continue;
        Event e;
        e.type = EventType::MouseMove;
        e.window = id;
        e.pointer_kind = PointerKind::Mouse;
        e.pressure = 0.0f;
        e.x = static_cast<float>(dx) / w.scale;
        e.y = static_cast<float>(dy) / w.scale;
        backend::queue_event(e);
        return;
    }
}

void X11System::select_raw_motion(bool on) {
    if (xi_opcode_ < 0 || raw_selected_ == on) return;
    raw_selected_ = on;
    unsigned char bits[(kXiRawMotion >> 3) + 1] = {};
    if (on) bits[kXiRawMotion >> 3] = static_cast<unsigned char>(1u << (kXiRawMotion & 7));
    XiEventMask mask{kXiAllMasterDevices, sizeof bits, bits};
    (void)x_.XISelectEvents(display_, root_, &mask, 1);
    absolute_.clear();
    absolute_last_.clear();
    motion_x_ = motion_y_ = 0;
}

// a hidden or captured cursor is blank; else the shape the core asked for, the arrow without a cursor library
void X11System::apply_cursor(Window& w) {
    if (w.captured || !cursor_visible_) { (void)x_.XDefineCursor(display_, w.handle, blank_cursor_); return; }
    if (x11::apply_cursor_shape(display_, static_cast<std::uintptr_t>(w.handle), w.shape)) { w.shown_shape = w.shape; return; }
    (void)x_.XDefineCursor(display_, w.handle, arrow_cursor_);
    w.shown_shape = CursorShape::Arrow;
}

void X11System::set_shape(WindowId id, CursorShape shape) {
    Window* w = find(id);
    if (w == nullptr) return;
    w->shape = shape;
    apply_cursor(*w);
    (void)x_.XFlush(display_);
}

// The server keeps the pointer in the window while the grab holds; a hidden cursor in a grab is also what makes Xwayland lock it.
void X11System::apply_grab(Window& w) {
    const bool wanted = w.captured || w.confined;
    if (!wanted) {
        if (std::exchange(w.grabbed, false)) (void)x_.XUngrabPointer(display_, kCurrentTime);
        return;
    }
    if (w.grabbed || !w.mapped) return;
    constexpr int kGrabAsync = 1;
    // owner_events off: with it the server sends this client each raw motion twice, for the grab and for the root
    w.grabbed = x_.XGrabPointer(display_, w.handle, kFalse, kGrabEvents, kGrabAsync, kGrabAsync, w.handle, w.captured ? blank_cursor_ : 0, kCurrentTime) == 0;
    w.recentre = w.captured;
    if (w.grabbed && w.captured) (void)x_.XWarpPointer(display_, 0, w.handle, 0, 0, 0, 0, w.width / 2, w.height / 2);
}

void X11System::set_cursor_visible(bool visible) {
    cursor_visible_ = visible;
    for (auto& [id, w] : windows_) apply_cursor(w);
    (void)x_.XFlush(display_);
}

void X11System::set_captured(WindowId id, bool captured) {
    Window* w = find(id);
    if (w == nullptr || w->captured == captured) return;
    w->captured = captured;
    if (captured) {
        XWindow at_root = 0, child = 0;
        int x = 0, y = 0;
        unsigned buttons = 0;
        (void)x_.XQueryPointer(display_, root_, &at_root, &child, &w->free_x, &w->free_y, &x, &y, &buttons);
    }
    w->grabbed = false;  // taken anew: the cursor and the centre belong to the capture
    apply_cursor(*w);
    select_raw_motion(captured);
    apply_grab(*w);
    if (!captured) {
        if (!w->confined) (void)x_.XUngrabPointer(display_, kCurrentTime);
        (void)x_.XWarpPointer(display_, 0, root_, 0, 0, 0, 0, w->free_x, w->free_y);
    }
    (void)x_.XFlush(display_);
}

void X11System::set_confined(WindowId id, bool confined) {
    Window* w = find(id);
    if (w == nullptr || w->confined == confined) return;
    w->confined = confined;
    apply_grab(*w);
    (void)x_.XFlush(display_);
}

void X11System::set_secure(WindowId id, bool secure) {
    Window* w = find(id);
    if (w == nullptr || w->secure == secure) return;
    w->secure = secure;
    if (w->ic == nullptr || !w->focused) return;
    if (secure) x_.XUnsetICFocus(w->ic); else x_.XSetICFocus(w->ic);
}

void X11System::mouse_position(WindowId id, float& x, float& y) noexcept {
    const Window* w = find(id);
    if (w == nullptr) return;
    XWindow at_root = 0, child = 0;
    int root_x = 0, root_y = 0, wx = 0, wy = 0;
    unsigned buttons = 0;
    (void)x_.XQueryPointer(display_, w->handle, &at_root, &child, &root_x, &root_y, &wx, &wy, &buttons);
    x = static_cast<float>(wx) / w->scale;
    y = static_cast<float>(wy) / w->scale;
}

bool X11System::post_pointer(WindowId id, EventType type, MouseButton button, float x, float y) {
    const Window* w = find(id);
    if (w == nullptr) return false;
    XEvent e{};
    long mask = kPointerMotionMask;
    if (type == EventType::MouseMove) {
        e.xmotion.window = w->handle;
        e.xmotion.root = root_;
        e.xmotion.x = static_cast<int>(x * w->scale);
        e.xmotion.y = static_cast<int>(y * w->scale);
        e.xmotion.same_screen = kTrue;
        e.xmotion.type = kMotionNotify;
    } else if ((type == EventType::MouseDown || type == EventType::MouseUp) && button <= MouseButton::Middle) {
        e.xbutton.window = w->handle;
        e.xbutton.root = root_;
        e.xbutton.x = static_cast<int>(x * w->scale);
        e.xbutton.y = static_cast<int>(y * w->scale);
        e.xbutton.same_screen = kTrue;
        e.xbutton.button = button == MouseButton::Left ? 1 : button == MouseButton::Middle ? 2 : 3;
        e.xbutton.type = type == EventType::MouseDown ? kButtonPress : kButtonRelease;
        mask = type == EventType::MouseDown ? kButtonPressMask : kButtonReleaseMask;
    } else {
        return false;
    }
    const bool sent = x_.XSendEvent(display_, w->handle, kFalse, mask, &e) != 0;
    (void)x_.XSync(display_, kFalse);
    return sent;
}

// ---- events ----

void X11System::dispatch(XEvent& e) {
    if (locked_out(e)) return;
    const bool key = e.type == kKeyPress || e.type == kKeyRelease;
    const unsigned pressed = key ? e.xkey.keycode : 0;
    const bool filtered = x_.XFilterEvent(&e, 0) != 0;
    if (filtered && key) e.xkey.keycode = pressed;  // the filter cleared it where a composition ended
    if (filtered && !key) return;
    if (xkb_event_ >= 0 && e.type == xkb_event_) {
        if (e.xkb.xkb_type == kXkbStateNotify) {
            if ((static_cast<unsigned>(e.xkb.group) & 3u) == group_) return;
        } else {
            read_keymap();
        }
        read_layout();
        backend::note_keyboard_layout_changed();
        return;
    }
    if (randr_event_ >= 0 && (e.type == randr_event_ || e.type == randr_event_ + 1)) {
        (void)x_.XRRUpdateConfiguration(&e);
        monitors_known_ = false;
        return;
    }
    switch (e.type) {
        case kGenericEvent:
            if (e.xcookie.extension == xi_opcode_ && x_.XGetEventData(display_, &e.xcookie) != 0) {
                switch (e.xcookie.evtype) {
                    case kXiRawMotion: raw_motion(*static_cast<const XiRawEvent*>(e.xcookie.data)); break;
                    case kXiHierarchyChanged: read_pens(); break;
                    case kXiButtonPress: case kXiButtonRelease: case kXiMotion: pen_event(*static_cast<const XiDeviceEvent*>(e.xcookie.data)); break;
                    default: break;
                }
                x_.XFreeEventData(display_, &e.xcookie);
            }
            return;
        case kMappingNotify:
            (void)x_.XRefreshKeyboardMapping(&e.xmapping);
            return;
        case kSelectionRequest: serve_selection(e.xselectionrequest); return;
        case kSelectionNotify: if (e.xselection.requestor == drop_helper_) drag_list(e.xselection); return;
        case kDestroyNotify: if (drag_.source != 0 && e.xany.window == drag_.source) { drag_over(); return; } break;
        case kSelectionClear:
            if (e.xselectionclear.selection == atom_.clipboard) { owns_clipboard_ = false; clipboard_.clear(); clipboard_png_.reset(); }
            return;
        case kPropertyNotify:
            last_time_ = e.xproperty.time;
            if (e.xproperty.window == drop_helper_) { drag_piece(e.xproperty); return; }
            next_piece(e.xproperty);
            if (e.xproperty.window == root_ && e.xproperty.atom == kAtomResourceManager) { read_scale(bytes(root_, kAtomResourceManager, false)); return; }
            break;
        default: break;
    }
    Window* w = by_handle(e.xany.window);
    if (w == nullptr) return;
    if (e.type != kMotionNotify) flush_motion();
    if (pens_.any() && (e.type == kButtonPress || e.type == kButtonRelease || e.type == kMotionNotify)) {
        const XTime time = e.type == kMotionNotify ? e.xmotion.time : e.xbutton.time;
        // XI2proto, "Event processing for attached slave devices": the device's own event goes first, then one of the pointer, of the same time.
        // tablet-v2 gives Xwayland a pen apart from wl_pointer, and a point once in each frame: none comes twice.
        if (time == pen_time_ && (pen_kinds_ & (1u << e.type)) != 0) { last_time_ = time; return; }
        pens_.leave(pen_out_);
        push_pen();
    }
    switch (e.type) {
        case kKeyPress: last_time_ = e.xkey.time; key_press(*w, e.xkey, filtered); break;
        case kKeyRelease: last_time_ = e.xkey.time; key_release(*w, e.xkey); break;
        case kButtonPress: case kButtonRelease: last_time_ = e.xbutton.time; button(*w, e.xbutton); break;
        case kMotionNotify:
            last_time_ = e.xmotion.time;
            if (!w->captured) { push_pointer(EventType::MouseMove, *w, e.xmotion.x, e.xmotion.y, e.xmotion.state); break; }
            if (raw_selected_) break;
            // without XInput 2 the pointer goes back to the centre after each move
            if (const int dx = e.xmotion.x - w->width / 2, dy = e.xmotion.y - w->height / 2; dx != 0 || dy != 0) {
                if (!std::exchange(w->recentre, false)) {
                    motion_x_ += dx;
                    motion_y_ += dy;
                }
                (void)x_.XWarpPointer(display_, 0, w->handle, 0, 0, 0, 0, w->width / 2, w->height / 2);
            }
            break;
        case kEnterNotify: case kLeaveNotify:
            if (e.xcrossing.mode != kNotifyNormal || e.xcrossing.detail == kNotifyInferior) break;
            push_pointer(e.type == kEnterNotify ? EventType::MouseEnter : EventType::MouseLeave, *w, e.xcrossing.x, e.xcrossing.y, 0);
            break;
        case kFocusIn: case kFocusOut: {
            // a grab of the window manager or a panel takes the keys for a moment and not the focus
            if (e.xfocus.mode == kNotifyGrab || e.xfocus.mode == kNotifyUngrab || e.xfocus.detail == kNotifyPointer) break;
            const bool in = e.type == kFocusIn;
            if (w->focused == in) break;
            w->focused = in;
            if (w->ic != nullptr && !w->secure) { if (in) x_.XSetICFocus(w->ic); else x_.XUnsetICFocus(w->ic); }
            if (!in) { key_down_.fill(false); backend::window_deactivated(w->id); }
            Event focus;
            focus.type = in ? EventType::WindowFocus : EventType::WindowBlur;
            focus.window = w->id;
            focus.pen_stays = true;  // the press grabbed the pen for this window until its lift
            backend::queue_event(focus);
            break;
        }
        case kExpose: w->exposed = true; break;
        case kMapNotify: w->mapped = true; w->placed = false; break;
        case kUnmapNotify: w->mapped = w->grabbed = false; pens_.unmapped(w->id, pen_out_); push_pen(); break;
        case kDestroyNotify: w->mapped = w->focused = false; push(EventType::WindowClose, *w); break;  // another program destroyed it
        case kConfigureNotify: configure(*w, e.xconfigure); break;
        case kPropertyNotify: property(*w, e.xproperty); break;
        case kClientMessage: client_message(*w, e.xclient); break;
        default: break;
    }
}

void X11System::configure(Window& w, const XConfigureEvent& e) {
    if (e.width != w.width || e.height != w.height) {
        w.width = e.width;
        w.height = e.height;
        w.resized = w.recentre = true;
    }
    w.placed = false;
    if (e.x != w.seen_x || e.y != w.seen_y) {
        w.seen_x = e.x;
        w.seen_y = e.y;
        w.moved = true;
    }
}

void X11System::property(Window& w, const XPropertyEvent& e) {
    if (e.atom == atom_.net_wm_state) {
        bool full = false, vertical = false, horizontal = false, hidden = false;
        for (const unsigned long a : longs(w.handle, atom_.net_wm_state, kAtomAtom)) {
            full = full || a == atom_.net_wm_state_fullscreen;
            vertical = vertical || a == atom_.net_wm_state_maximized_vert;
            horizontal = horizontal || a == atom_.net_wm_state_maximized_horz;
            hidden = hidden || a == atom_.net_wm_state_hidden;
        }
        w.fullscreen = full;
        w.exclusive = w.exclusive && full;
        w.maximized = vertical && horizontal;
        if (w.mapped || w.minimized) {
            if (hidden != w.minimized) push(hidden ? EventType::WindowMinimize : EventType::WindowRestore, w);
            w.minimized = hidden;
        }
    } else if (e.atom == atom_.wm_state) {
        const std::vector<unsigned long> state = longs(w.handle, atom_.wm_state, atom_.wm_state);
        const bool iconic = !state.empty() && state[0] == static_cast<unsigned long>(kIconicState);
        if (state.empty() || iconic == w.minimized) return;
        w.minimized = iconic;
        push(iconic ? EventType::WindowMinimize : EventType::WindowRestore, w);
    }
}

void X11System::client_message(Window& w, XClientMessageEvent& e) {
    if (e.format == 32 && drag_message(w, e)) return;
    if (e.message_type != atom_.wm_protocols || e.format != 32) return;
    const auto protocol = static_cast<XAtom>(e.data.l[0]);
    if (protocol == atom_.wm_delete_window) {
        push(EventType::WindowClose, w);
    } else if (protocol == atom_.net_wm_ping) {
        XEvent reply{};
        reply.xclient = e;
        reply.xclient.window = root_;
        (void)x_.XSendEvent(display_, root_, kFalse, kSubstructureNotifyMask | kSubstructureRedirectMask, &reply);
    }
}

void X11System::end_poll() {
    flush_motion();
    for (auto& [id, w] : windows_) {
        if (std::exchange(w.resized, false)) {
            Event e;
            e.type = EventType::WindowResize;
            e.window = id;
            e.width = static_cast<std::uint32_t>(w.width);
            e.height = static_cast<std::uint32_t>(w.height);
            e.dpi_scale = w.scale;
            backend::queue_event(e);
        }
        if (std::exchange(w.moved, false)) push(EventType::WindowMoved, w);
        if (std::exchange(w.exposed, false)) push(EventType::WindowExposed, w);
        // another client's grab, or a window not on screen yet, refuses the grab for a while
        if ((w.captured || w.confined) && !w.grabbed && w.focused) apply_grab(w);
    }
    if (im_lost_) open_input_method();
}

void X11System::poll() {
    if (!dead_) settle_drag();
    while (!dead_ && x_.XPending(display_) > 0) {
        XEvent e;
        (void)x_.XNextEvent(display_, &e);
        if (!dead_) dispatch(e);
    }
    if (dead_) return;
    end_poll();
    (void)x_.XFlush(display_);
}

// ---- windows ----

std::vector<unsigned long> X11System::longs(XWindow w, XAtom property, XAtom type) const {
    std::vector<unsigned long> out;
    XAtom actual = 0;
    int format = 0;
    unsigned long count = 0, after = 0;
    unsigned char* data = nullptr;
    if (x_.XGetWindowProperty(display_, w, property, 0, 1024, kFalse, type, &actual, &format, &count, &after, &data) == kSuccess && data != nullptr) {
        // Xlib hands 32-bit items out as C longs
        if (actual == type && format == 32) {
            out.resize(count);
            std::memcpy(out.data(), data, count * sizeof(unsigned long));
        }
        (void)x_.XFree(data);
    }
    return out;
}

std::string X11System::bytes(XWindow w, XAtom property, bool remove) const {
    std::string out;
    XAtom actual = 0;
    int format = 0;
    unsigned long count = 0, after = 0;
    unsigned char* data = nullptr;
    constexpr long kWords = 1L << 26;
    if (x_.XGetWindowProperty(display_, w, property, 0, kWords, remove ? kTrue : kFalse, kAnyPropertyType, &actual, &format, &count, &after, &data) == kSuccess && data != nullptr) {
        if (format == 8) out.assign(reinterpret_cast<const char*>(data), count);
        (void)x_.XFree(data);
    }
    return out;
}

void X11System::ask_root(XWindow w, XAtom message, std::initializer_list<long> data) const {
    XEvent e{};
    e.xclient.type = kClientMessage;
    e.xclient.send_event = kTrue;
    e.xclient.display = display_;
    e.xclient.window = w;
    e.xclient.message_type = message;
    e.xclient.format = 32;
    std::copy(data.begin(), data.end(), e.xclient.data.l);
    (void)x_.XSendEvent(display_, root_, kFalse, kSubstructureNotifyMask | kSubstructureRedirectMask, &e);
}

// A window manager with the extended hints runs; without one the window places and focuses itself.
bool X11System::window_manager() const { return !longs(root_, atom_.net_supporting_wm_check, kAtomWindow).empty(); }

void X11System::read_icon() {
    for (const std::vector<std::uint8_t>& png : window_icon_pngs(executable_directory(), kLargestIcon)) {
        std::uint32_t width = 0, height = 0;
        std::vector<std::uint8_t> rgba;
        if (!decode_icon_png(png, width, height, rgba)) continue;
        icon_.push_back(width);
        icon_.push_back(height);
        for (std::size_t i = 0; i + 3 < rgba.size(); i += 4)
            icon_.push_back(static_cast<unsigned long>(rgba[i + 3]) << 24 | static_cast<unsigned long>(rgba[i]) << 16 | static_cast<unsigned long>(rgba[i + 1]) << 8 | rgba[i + 2]);
        ++icon_images_;
    }
}

void X11System::read_scale(std::string_view resources) {
    const float scale = scale_of(resources);
    if (scale == scale_) return;
    const float before = std::exchange(scale_, scale);
    for (auto& [id, w] : windows_) {
        if (!w.high_dpi) continue;
        w.scale = scale;
        Event e;
        e.type = EventType::WindowDpiChanged;
        e.window = id;
        e.dpi_scale = scale;
        backend::queue_event(e);
        if (w.fullscreen || w.maximized) { w.resized = true; continue; }
        set_size(id, to_points(w.width, before), to_points(w.height, before));
    }
}

const std::vector<Monitor>& X11System::monitors() {
    if (std::exchange(monitors_known_, true)) return monitors_;
    monitors_.clear();
    int n = 0;
    if (XrrMonitor* found = randr_event_ >= 0 ? x_.XRRGetMonitors(display_, root_, kTrue, &n) : nullptr; found != nullptr) {
        for (int i = 0; i < n; ++i) {
            const XrrMonitor& f = found[i];
            Monitor m{std::string(), Rect{f.x, f.y, f.width, f.height}, f.primary != 0, f.noutput > 0 ? f.outputs[0] : 0};
            if (char* name = x_.XGetAtomName(display_, f.name); name != nullptr) {
                m.name = name;
                (void)x_.XFree(name);
            }
            monitors_.push_back(std::move(m));
        }
        x_.XRRFreeMonitors(found);
    }
    if (monitors_.empty()) monitors_.push_back(Monitor{"screen", Rect{0, 0, x_.XDisplayWidth(display_, screen_), x_.XDisplayHeight(display_, screen_)}, true, 0});
    return monitors_;
}

void X11System::place(Window& w) {
    if (w.placed) return;
    XWindow child = 0;
    w.placed = x_.XTranslateCoordinates(display_, w.handle, root_, 0, 0, &w.x, &w.y, &child) != 0;
}

// The monitor that shows most of the window.
Monitor X11System::monitor_of(Window& w) {
    place(w);
    const std::vector<Monitor>& all = monitors();
    const Monitor* best = &all.front();
    long most = -1;
    for (const Monitor& m : all) {
        const long across = std::min(w.x + w.width, m.area.x + m.area.width) - std::max(w.x, m.area.x);
        const long down = std::min(w.y + w.height, m.area.y + m.area.height) - std::max(w.y, m.area.y);
        const long shown = across > 0 && down > 0 ? across * down : 0;
        if (shown > most || (shown == most && m.primary)) { most = shown; best = &m; }
    }
    return *best;
}

void X11System::size_hints(const Window& w, int width, int height) const {
    XSizeHints hints{};
    if (w.positioned) {
        hints.flags |= kUSPosition | kPPosition;
        hints.x = w.asked_x;
        hints.y = w.asked_y;
    }
    if (!w.resizable) {
        hints.flags |= kPMinSize | kPMaxSize;
        hints.min_width = hints.max_width = width;
        hints.min_height = hints.max_height = height;
    }
    x_.XSetWMNormalHints(display_, w.handle, &hints);
}

bool X11System::create(WindowId id, const WindowDesc& desc) {
    Window w;
    w.id = id;
    w.high_dpi = desc.high_dpi;
    w.resizable = desc.resizable;
    w.scale = desc.high_dpi ? scale_ : 1.0f;
    w.width = to_pixels(desc.width, w.scale);
    w.height = to_pixels(desc.height, w.scale);
    XSetWindowAttributes a{};
    a.bit_gravity = kNorthWestGravity;
    a.event_mask = kWindowEvents;
    const int at_x = desc.positioned ? static_cast<int>(desc.x) : 0, at_y = desc.positioned ? static_cast<int>(desc.y) : 0;
    w.handle = x_.XCreateWindow(display_, root_, at_x, at_y, static_cast<unsigned>(w.width), static_cast<unsigned>(w.height), 0, 0, kInputOutput, nullptr,
                                kCWBorderPixel | kCWBitGravity | kCWEventMask, &a);
    if (w.handle == 0) return false;
    select_pens(w.handle);

    std::string program = window_class_name(file_name(executable_path()));
    XWMHints wm{};
    wm.flags = kInputHint | kStateHint;
    wm.input = kTrue;
    wm.initial_state = kNormalState;
    XClassHint name{program.data(), program.data()};
    const std::string title(desc.title);
    x_.Xutf8SetWMProperties(display_, w.handle, title.c_str(), title.c_str(), nullptr, 0, nullptr, &wm, &name);  // also WM_CLIENT_MACHINE
    w.positioned = desc.positioned;
    w.asked_x = at_x;
    w.asked_y = at_y;
    size_hints(w, w.width, w.height);
    XAtom protocols[] = {atom_.wm_delete_window, atom_.net_wm_ping};
    (void)x_.XSetWMProtocols(display_, w.handle, protocols, 2);
    const unsigned long pid[] = {static_cast<unsigned long>(::getpid())};
    set_longs(w.handle, atom_.net_wm_pid, kAtomCardinal, pid);
    if (!icon_.empty()) set_longs(w.handle, atom_.net_wm_icon, kAtomCardinal, icon_);
    if (std::string startup; get_env("DESKTOP_STARTUP_ID", startup) && !startup.empty()) set_text(w.handle, atom_.net_startup_id, atom_.utf8_string, startup);
    Window& made = windows_.emplace(id, w).first->second;
    set_title(id, desc.title);
    set_background(id, desc.background[0], desc.background[1], desc.background[2]);
    apply_cursor(made);
    make_input_context(made);
    if (desc.visible) show(id, true);
    (void)x_.XFlush(display_);
    return true;
}

void X11System::destroy(WindowId id) noexcept {
    Window* w = find(id);
    if (w == nullptr) return;
    if (drag_.window == id) drag_over();
    if (w->captured) set_captured(id, false);
    if (w->grabbed) (void)x_.XUngrabPointer(display_, kCurrentTime);
    if (w->ic != nullptr) x_.XDestroyIC(w->ic);
    (void)x_.XDestroyWindow(display_, w->handle);
    (void)x_.XSync(display_, kFalse);
    windows_.erase(id);
}

void X11System::set_title(WindowId id, std::string_view title) {
    const Window* w = find(id);
    if (w == nullptr) return;
    set_text(w->handle, atom_.net_wm_name, atom_.utf8_string, title);
    set_text(w->handle, atom_.net_wm_icon_name, atom_.utf8_string, title);
    (void)x_.XFlush(display_);
}

void X11System::set_size(WindowId id, std::uint32_t width, std::uint32_t height) {
    const Window* w = find(id);
    if (w == nullptr || width == 0 || height == 0) return;
    const int px = to_pixels(width, w->scale), py = to_pixels(height, w->scale);
    size_hints(*w, px, py);
    (void)x_.XResizeWindow(display_, w->handle, static_cast<unsigned>(px), static_cast<unsigned>(py));
    (void)x_.XFlush(display_);
}

void X11System::set_position(WindowId id, std::int32_t x, std::int32_t y) {
    Window* w = find(id);
    if (w == nullptr) return;
    w->positioned = true;
    w->asked_x = static_cast<int>(x);
    w->asked_y = static_cast<int>(y);
    size_hints(*w, w->width, w->height);
    (void)x_.XMoveWindow(display_, w->handle, w->asked_x, w->asked_y);
    w->placed = false;
    (void)x_.XFlush(display_);
}

void X11System::framebuffer_size(WindowId id, std::uint32_t& width, std::uint32_t& height) const noexcept {
    const Window* w = find(id);
    width = w != nullptr ? static_cast<std::uint32_t>(w->width) : 0;
    height = w != nullptr ? static_cast<std::uint32_t>(w->height) : 0;
}

NativeSurface X11System::surface(WindowId id) const noexcept {
    const Window* w = find(id);
    return w != nullptr ? NativeSurface{reinterpret_cast<void*>(w->handle), display_} : NativeSurface{};
}

void X11System::set_background(WindowId id, float r, float g, float b) {
    const Window* w = find(id);
    if (w == nullptr) return;
    const auto part = [](float v) { return core::saturate_cast<unsigned short>(std::round(std::clamp(v, 0.0f, 1.0f) * 65535.0f)); };
    XColor color{};
    color.red = part(r);
    color.green = part(g);
    color.blue = part(b);
    if (x_.XAllocColor(display_, x_.XDefaultColormap(display_, screen_), &color) == 0) return;
    (void)x_.XSetWindowBackground(display_, w->handle, color.pixel);
    (void)x_.XClearWindow(display_, w->handle);
    (void)x_.XFlush(display_);
}

void X11System::show(WindowId id, bool show) {
    Window* w = find(id);
    if (w == nullptr) return;
    if (!show) {
        (void)x_.XWithdrawWindow(display_, w->handle, screen_);
        (void)x_.XSync(display_, kFalse);
        return;
    }
    const bool managed = window_manager(), first = !std::exchange(w->shown, true);
    if (managed) {
        // a window mapped with a user time of 0 comes up without taking the focus
        const unsigned long none[] = {0};
        if (first) (void)x_.XDeleteProperty(display_, w->handle, atom_.net_wm_user_time);
        else set_longs(w->handle, atom_.net_wm_user_time, kAtomCardinal, none);
    }
    (void)x_.XMapRaised(display_, w->handle);
    (void)x_.XSync(display_, kFalse);
    if (managed) return;
    if (first) focus(id);
}

void X11System::focus(WindowId id) {
    const Window* w = find(id);
    if (w == nullptr) return;
    constexpr long kSourceApplication = 1;
    if (window_manager()) {
        ask_root(w->handle, atom_.net_active_window, {kSourceApplication, static_cast<long>(last_time_), 0});
        (void)x_.XFlush(display_);
        return;
    }
    constexpr int kRevertToPointerRoot = 1;
    (void)x_.XRaiseWindow(display_, w->handle);
    (void)x_.XSetInputFocus(display_, w->handle, kRevertToPointerRoot, kCurrentTime);
    (void)x_.XSync(display_, kFalse);
}

bool X11System::state(WindowId id, WindowState& out) {
    Window* w = find(id);
    if (w == nullptr) return false;
    out.visible = w->mapped && !w->minimized;
    out.key = w->focused;
    out.app_active = std::any_of(windows_.begin(), windows_.end(), [](const auto& other) { return other.second.focused; });
    out.occluded = w->minimized;
    out.scale = w->scale;
    place(*w);
    out.x = static_cast<std::int32_t>(w->x);
    out.y = static_cast<std::int32_t>(w->y);
    out.width = to_points(w->width, w->scale);
    out.height = to_points(w->height, w->scale);
    out.display = monitor_of(*w).name;
    return true;
}

bool X11System::stands(WindowId id, WindowPlace& out) {
    Window* w = find(id);
    if (w == nullptr) return false;
    place(*w);
    out = WindowPlace{};
    const std::vector<unsigned long> frame = longs(w->handle, atom_.net_frame_extents, kAtomCardinal);
    if (frame.size() >= 4) {
        out.left = length_of(frame[0]);
        out.right = length_of(frame[1]);
        out.top = length_of(frame[2]);
        out.bottom = length_of(frame[3]);
    } else if (window_manager()) {
        const std::vector<unsigned long> tells = longs(root_, atom_.net_supported, kAtomAtom);
        out.framed = std::find(tells.begin(), tells.end(), atom_.net_frame_extents) == tells.end();
    }
    out.x = static_cast<std::int32_t>(w->x) - out.left;
    out.y = static_cast<std::int32_t>(w->y) - out.top;
    out.width = to_points(w->width, w->scale);
    out.height = to_points(w->height, w->scale);
    out.units = w->scale;
    return true;
}

WindowMode X11System::mode(WindowId id) const noexcept {
    const Window* w = find(id);
    if (w == nullptr) return WindowMode::Windowed;
    return w->fullscreen ? (w->exclusive ? WindowMode::ExclusiveFullScreen : WindowMode::FullScreenWindow) : w->maximized ? WindowMode::Maximized : WindowMode::Windowed;
}

// _NET_WM_STATE: a message for a window on screen, the property itself before it is mapped.
void X11System::change_state(Window& w, bool on, XAtom first, XAtom second) {
    constexpr long kSourceApplication = 1;
    if (w.mapped || w.minimized) {
        ask_root(w.handle, atom_.net_wm_state, {on ? 1L : 0L, static_cast<long>(first), static_cast<long>(second), kSourceApplication});
        return;
    }
    std::vector<unsigned long> states = longs(w.handle, atom_.net_wm_state, kAtomAtom);
    std::erase_if(states, [&](unsigned long a) { return a == first || a == second; });
    if (on) {
        states.push_back(first);
        if (second != 0) states.push_back(second);
    }
    set_longs(w.handle, atom_.net_wm_state, kAtomAtom, states);
}

void X11System::set_mode(WindowId id, WindowMode mode, std::uint32_t width, std::uint32_t height) {
    Window* w = find(id);
    if (w == nullptr) return;
    const bool full = mode == WindowMode::FullScreenWindow || mode == WindowMode::ExclusiveFullScreen, maximize = mode == WindowMode::Maximized;
    const bool covered = w->fullscreen || w->maximized;
    place(*w);
    if ((full || maximize) && !covered) w->framed = Rect{w->x, w->y, w->width, w->height};
    if (window_manager()) {
        // a window of one size is not let full screen by every window manager
        if (!w->resizable && (full || maximize)) { XSizeHints any{}; x_.XSetWMNormalHints(display_, w->handle, &any); }
        if (full != w->fullscreen) change_state(*w, full, atom_.net_wm_state_fullscreen);
        if (!full && maximize != w->maximized) change_state(*w, maximize, atom_.net_wm_state_maximized_vert, atom_.net_wm_state_maximized_horz);
    } else if (full || maximize) {
        const Rect m = monitor_of(*w).area;
        (void)x_.XMoveResizeWindow(display_, w->handle, m.x, m.y, static_cast<unsigned>(m.width), static_cast<unsigned>(m.height));
    } else if (covered && w->framed.width > 0) {
        (void)x_.XMoveResizeWindow(display_, w->handle, w->framed.x, w->framed.y, static_cast<unsigned>(w->framed.width), static_cast<unsigned>(w->framed.height));
    }
    w->fullscreen = full;
    w->exclusive = mode == WindowMode::ExclusiveFullScreen;
    w->maximized = maximize || (full && w->maximized);
    if (!full && !maximize) {
        if (width != 0 && height != 0) {
            size_hints(*w, static_cast<int>(width), static_cast<int>(height));
            (void)x_.XResizeWindow(display_, w->handle, width, height);
        } else if (!w->resizable && w->framed.width > 0) {
            size_hints(*w, w->framed.width, w->framed.height);
        }
    }
    (void)x_.XSync(display_, kFalse);
}

std::vector<DisplayResolution> X11System::resolutions(WindowId id) {
    std::vector<DisplayResolution> out;
    Window* w = find(id);
    const Monitor m = w != nullptr ? monitor_of(*w) : monitors().front();
    if (m.output != 0) {
        if (XrrResources* r = x_.XRRGetScreenResourcesCurrent(display_, root_); r != nullptr) {
            if (XrrOutput* o = x_.XRRGetOutputInfo(display_, r, m.output); o != nullptr) {
                for (int i = 0; i < o->nmode; ++i) {
                    for (int k = 0; k < r->nmode; ++k) {
                        const XrrMode& found = r->modes[k];
                        if (found.id != o->modes[i]) continue;
                        double lines = found.v_total;
                        if ((found.flags & kXrrDoubleScan) != 0) lines *= 2;
                        if ((found.flags & kXrrInterlace) != 0) lines /= 2;
                        const double pixels = static_cast<double>(found.h_total) * lines;
                        out.push_back(DisplayResolution{found.width, found.height, pixels > 0 ? static_cast<float>(static_cast<double>(found.dot_clock) / pixels) : 0.0f});
                    }
                }
                x_.XRRFreeOutputInfo(o);
            }
            x_.XRRFreeScreenResources(r);
        }
    }
    if (out.empty()) out.push_back(DisplayResolution{static_cast<std::uint32_t>(m.area.width), static_cast<std::uint32_t>(m.area.height), 0.0f});
    std::sort(out.begin(), out.end(), [](const DisplayResolution& a, const DisplayResolution& b) {
        return a.width != b.width ? a.width < b.width : a.height != b.height ? a.height < b.height : a.refresh_hz < b.refresh_hz;
    });
    out.erase(std::unique(out.begin(), out.end(), [](const DisplayResolution& a, const DisplayResolution& b) {
        return a.width == b.width && a.height == b.height && a.refresh_hz == b.refresh_hz;
    }), out.end());
    return out;
}

// Each monitor's whole area in root pixels, primary first: X11 keeps one work area for the whole desktop.
// What the desktop's panels leave of a monitor; all of it where the window manager names no work area.
Rect X11System::work_area(const Rect& monitor) const {
    const std::vector<unsigned long> all = longs(root_, atom_.net_workarea, kAtomCardinal), front = longs(root_, atom_.net_current_desktop, kAtomCardinal);
    const std::size_t first = front.empty() ? 0 : static_cast<std::size_t>(front[0]) * 4;
    if (first >= all.size() || all.size() - first < 4) return monitor;
    const auto part = [&](std::size_t at) { return length_of(all[first + at]); };
    const int left = std::max(monitor.x, part(0)), top = std::max(monitor.y, part(1));
    const int right = std::min(monitor.x + monitor.width, part(0) + part(2)), bottom = std::min(monitor.y + monitor.height, part(1) + part(3));
    return right > left && bottom > top ? Rect{left, top, right - left, bottom - top} : monitor;
}

std::vector<DisplayInfo> X11System::displays() {
    std::vector<DisplayInfo> out;
    for (const Monitor& m : monitors()) {
        const Rect area = work_area(m.area);
        out.push_back(DisplayInfo{m.name, area.x, area.y, static_cast<std::uint32_t>(std::max(0, area.width)), static_cast<std::uint32_t>(std::max(0, area.height)), scale_, m.primary});
    }
    std::stable_sort(out.begin(), out.end(), [](const DisplayInfo& a, const DisplayInfo& b) { return a.primary && !b.primary; });
    // a server that names no primary output shows its first monitor first
    if (!out.empty()) out.front().primary = true;
    return out;
}

// ---- a file chooser's lock ----

void X11System::lock_input(bool locked, std::uint32_t chooser) {
    chooser_ = locked ? chooser : 0;
    if (std::exchange(locked_, locked) == locked) return;
    escape_ = false;
    if (!locked) return;
    if (std::exchange(drag_.entered, false)) drag_leave();
    drag_.files = false;
}

// Releases of what was held when the lock began pass, so that nothing stays pressed.
bool X11System::locked_out(const XEvent& e) {
    if (e.type == kButtonPress || e.type == kButtonRelease) {
        const std::uint32_t bit = 1u << (e.xbutton.button & 31u);
        if (e.type == kButtonRelease) return (std::exchange(dropped_presses_, dropped_presses_ & ~bit) & bit) != 0;
        if (!locked_) { dropped_presses_ &= ~bit; return false; }
        dropped_presses_ |= bit;
        if (e.xbutton.button <= 3) raise_chooser(e.xbutton.time);
        return true;
    }
    if (!locked_) return false;
    if (e.type == kKeyPress) escape_ = escape_ || (e.xkey.keycode < keys_.size() && keys_[e.xkey.keycode] == Key::Escape);
    return e.type == kKeyPress || e.type == kMotionNotify || e.type == kEnterNotify;
}

// A chooser behind the locked window is brought forward, as a press beside a modal dialog does.
void X11System::raise_chooser(XTime at) {
    if (chooser_ == 0) return;
    constexpr long kSourceApplication = 1;
    for (const unsigned long client : longs(root_, drop_atom_.client_list, kAtomWindow)) {
        const std::vector<unsigned long> pid = longs(client, atom_.net_wm_pid, kAtomCardinal);
        if (!pid.empty() && pid[0] == chooser_) ask_root(client, atom_.net_active_window, {kSourceApplication, static_cast<long>(at), 0});
    }
}

// ---- files dragged in ----

void X11System::open_drops() {
    const auto a = [this](const char* name) { return x_.XInternAtom(display_, name, kFalse); };
    drop_atom_ = DropAtoms{a("XdndAware"), a("XdndEnter"), a("XdndPosition"), a("XdndStatus"), a("XdndLeave"), a("XdndDrop"), a("XdndFinished"), a("XdndSelection"),
                           a("XdndTypeList"), a("XdndActionCopy"), a("text/uri-list"), a("JAGE_DROP"), a("_NET_CLIENT_LIST")};
    drop_helper_ = x_.XCreateWindow(display_, root_, -1, -1, 1, 1, 0, 0, kInputOnly, nullptr, 0, nullptr);
    (void)x_.XSelectInput(display_, drop_helper_, kPropertyChangeMask);
}

void X11System::set_file_drops(WindowId id, FileDrops mode) {
    Window* w = find(id);
    if (w == nullptr) return;
    const FileDrops before = std::exchange(w->drops, mode);
    if ((before == FileDrops::Off) == (mode == FileDrops::Off)) return;
    constexpr unsigned long kVersion[] = {5};
    if (mode != FileDrops::Off) set_longs(w->handle, drop_atom_.aware, kAtomAtom, kVersion);
    else (void)x_.XDeleteProperty(display_, w->handle, drop_atom_.aware);
    (void)x_.XFlush(display_);
}

bool X11System::drag_message(Window& w, const XClientMessageEvent& e) {
    const XAtom m = e.message_type;
    if (m == drop_atom_.enter) { drag_enter(w, e); return true; }
    if (m != drop_atom_.position && m != drop_atom_.leave && m != drop_atom_.drop) return false;
    if (drag_.source == 0 || drag_.source != static_cast<XWindow>(e.data.l[0]) || drag_.window != w.id) return true;
    if (m == drop_atom_.leave) { drag_over(); return true; }
    if (m == drop_atom_.drop) { drag_.dropped = true; return true; }
    const auto at = static_cast<unsigned long>(e.data.l[2]);
    drag_.x = static_cast<std::int16_t>((at >> 16) & 0xFFFFu);
    drag_.y = static_cast<std::int16_t>(at & 0xFFFFu);
    drag_.owed = true;
    drag_.told = false;
    if (locked_ || w.drops == FileDrops::Off) drag_.files = false;
    if (drag_.files && !drag_.asked) {
        drag_.asked = true;
        drag_.until = monotonic_ns() + kSelectionWaitNs;
        (void)x_.XDeleteProperty(display_, drop_helper_, drop_atom_.files);
        (void)x_.XConvertSelection(display_, drop_atom_.selection, drop_atom_.uri_list, drop_atom_.files, drop_helper_, static_cast<XTime>(e.data.l[3]));
    } else if (drag_.read) {
        drag_move(EventType::FileDragMove);
    }
    return true;
}

void X11System::drag_enter(const Window& w, const XClientMessageEvent& e) {
    drag_over();
    const auto flags = static_cast<unsigned long>(e.data.l[1]);
    const unsigned long version = (flags >> 24) & 0xFFu;
    if (version < 3 || version > 5) return;  // 3 is the first that names the top-level window
    drag_.source = static_cast<XWindow>(e.data.l[0]);
    drag_.window = w.id;
    const std::vector<unsigned long> listed = (flags & 1u) != 0 ? longs(drag_.source, drop_atom_.type_list, kAtomAtom) : std::vector<unsigned long>{};
    drag_.files = std::find(listed.begin(), listed.end(), drop_atom_.uri_list) != listed.end();
    for (int i = 2; i < 5; ++i) drag_.files = drag_.files || static_cast<XAtom>(e.data.l[i]) == drop_atom_.uri_list;
    (void)x_.XSelectInput(display_, drag_.source, kStructureNotifyMask);  // a source that crashes sends no leave
}

// The answer to the question for the files: the whole list, the start of one in pieces, or none.
void X11System::drag_list(const XSelectionEvent& e) {
    if (!drag_.asked || drag_.read || drag_.pieces || e.selection != drop_atom_.selection) return;
    if (e.property == 0) { drag_read(); return; }
    XAtom actual = 0;
    int format = 0;
    unsigned long count = 0, after = 0;
    unsigned char* data = nullptr;
    (void)x_.XGetWindowProperty(display_, drop_helper_, drop_atom_.files, 0, 0, kFalse, kAnyPropertyType, &actual, &format, &count, &after, &data);
    if (data != nullptr) (void)x_.XFree(data);
    drag_.pieces = actual == atom_.incr;
    std::string whole = bytes(drop_helper_, drop_atom_.files, true);  // its deletion asks for the first piece
    drag_.until = monotonic_ns() + kSelectionWaitNs;
    if (drag_.pieces) return;
    drag_.list = std::move(whole);
    drag_read();
}

void X11System::drag_piece(const XPropertyEvent& e) {
    if (!drag_.pieces || drag_.read || e.atom != drop_atom_.files || e.state != kPropertyNewValue) return;
    const std::string piece = bytes(drop_helper_, drop_atom_.files, true);
    if (piece.empty()) { drag_read(); return; }
    if (drag_.list.size() + piece.size() > kLargestDrop) { drag_.list.clear(); drag_read(); return; }
    drag_.list += piece;
    drag_.until = monotonic_ns() + kSelectionWaitNs;
}

// The list is complete, or none comes: files are told to the program, a drag without one is refused.
void X11System::drag_read() {
    drag_.read = true;
    std::vector<std::string> files = files_of_uri_list(std::exchange(drag_.list, {}));
    drag_.files = !files.empty();
    if (!drag_.files) return;
    set_dragged_files(std::move(files));
    if (drag_.owed) drag_move(EventType::FileDragMove);
}

void X11System::drag_move(EventType type) {
    Window* w = find(drag_.window);
    if (w == nullptr || !drag_.files) return;
    place(*w);
    XWindow at_root = 0, child = 0;
    int rx = 0, ry = 0, wx = 0, wy = 0;
    unsigned state = 0;
    (void)x_.XQueryPointer(display_, root_, &at_root, &child, &rx, &ry, &wx, &wy, &state);
    Event e;
    e.type = type;
    e.window = w->id;
    e.x = static_cast<float>(drag_.x - w->x) / w->scale;
    e.y = static_cast<float>(drag_.y - w->y) / w->scale;
    e.mods = modifiers(state);
    backend::queue_event(e);
    drag_.told = drag_.entered = drag_queued_ = true;
}
void X11System::drag_leave() {
    Event e;
    e.type = EventType::FileDragLeave;
    e.window = drag_.window;
    backend::queue_event(e);
    drag_queued_ = true;
}

// Before each wait and each poll, when the program has seen what the last poll queued: the position's answer, then the drop.
void X11System::settle_drag() {
    if (drag_.source == 0) return;
    if (drag_.asked && !drag_.read && monotonic_ns() > drag_.until) { drag_.list.clear(); drag_read(); }  // the source went silent
    if (drag_.files && !drag_.read && (drag_.asked || !drag_.dropped)) return;
    const Window* w = find(drag_.window);
    const bool accept = drag_.files && drag_.read && w != nullptr && w->drops == FileDrops::Accept;
    if (drag_.owed && (drag_.told || !drag_.files)) {
        drag_.owed = false;
        drag_status(accept);
    }
    if (!drag_.dropped) return;
    if (accept) {
        drag_move(EventType::FileDrop);
        drag_.entered = false;
    }
    drag_finished(accept);
    drag_over();
}

void X11System::tell_source(XAtom message, long second, long fourth, long fifth) const {
    const Window* w = find(drag_.window);
    XEvent e{};
    e.xclient.type = kClientMessage;
    e.xclient.send_event = kTrue;
    e.xclient.display = display_;
    e.xclient.window = drag_.source;
    e.xclient.message_type = message;
    e.xclient.format = 32;
    e.xclient.data.l[0] = w != nullptr ? static_cast<long>(w->handle) : 0;
    e.xclient.data.l[1] = second;
    e.xclient.data.l[2] = fourth;
    e.xclient.data.l[4] = fifth;
    (void)x_.XSendEvent(display_, drag_.source, kFalse, 0, &e);
    (void)x_.XFlush(display_);
}
void X11System::drag_status(bool accept) {
    constexpr long kEveryPosition = 2;
    tell_source(drop_atom_.status, (accept ? 1L : 0L) | kEveryPosition, 0, accept ? static_cast<long>(drop_atom_.action_copy) : 0L);
}
void X11System::drag_finished(bool accept) { tell_source(drop_atom_.finished, accept ? 1L : 0L, accept ? static_cast<long>(drop_atom_.action_copy) : 0L, 0); }

// The drag left, ended or its program went.
void X11System::drag_over() {
    if (drag_.source == 0) return;
    if (drag_.entered) drag_leave();
    if (std::none_of(transfers_.begin(), transfers_.end(), [&](const Transfer& t) { return t.to == drag_.source; })) (void)x_.XSelectInput(display_, drag_.source, 0);
    drag_ = Drag{};
}

// ---- the clipboard ----

void X11System::set_clipboard(std::string_view text) {
    clipboard_ = text;
    clipboard_png_.reset();
    if (!own_clipboard()) core::emit(core::Severity::Warning, "platform", "X11 did not give this process the clipboard");
}

bool X11System::set_clipboard_png(std::span<const std::uint8_t> png) {
    clipboard_.clear();
    clipboard_png_ = std::make_shared<const std::string>(reinterpret_cast<const char*>(png.data()), png.size());
    return own_clipboard();
}

bool X11System::own_clipboard() {
    (void)x_.XSetSelectionOwner(display_, atom_.clipboard, helper_, kCurrentTime);
    owns_clipboard_ = x_.XGetSelectionOwner(display_, atom_.clipboard) == helper_;
    return owns_clipboard_;
}

// The requestor deleted a piece: it gets the next one, and an empty one ends the transfer.
void X11System::next_piece(const XPropertyEvent& e) {
    if (e.state != kPropertyDelete) return;
    const auto t = std::find_if(transfers_.begin(), transfers_.end(), [&](const Transfer& x) { return x.to == e.window && x.property == e.atom; });
    if (t == transfers_.end()) return;
    const std::size_t size = std::min(kPieceBytes, t->data->size() - t->at);
    set_text(t->to, t->property, atom_.image_png, std::string_view(*t->data).substr(t->at, size));
    t->at += size;
    t->until = monotonic_ns() + kSelectionWaitNs;
    if (size == 0) {
        const XWindow to = t->to;
        transfers_.erase(t);
        if (std::none_of(transfers_.begin(), transfers_.end(), [&](const Transfer& x) { return x.to == to; })) (void)x_.XSelectInput(display_, to, 0);
    }
    (void)x_.XFlush(display_);
}

// The transfers' events, for a wait that reads no others.
void X11System::serve_transfers() {
    std::erase_if(transfers_, [now = monotonic_ns()](const Transfer& t) { return t.until < now; });
    std::vector<XWindow> to;
    for (const Transfer& t : transfers_) if (std::find(to.begin(), to.end(), t.to) == to.end()) to.push_back(t.to);
    XEvent e;
    for (const XWindow w : to) while (x_.XCheckTypedWindowEvent(display_, w, kPropertyNotify, &e) != 0) next_piece(e.xproperty);
}

bool X11System::write_selection(XWindow requestor, XAtom target, XAtom property) {
    if (clipboard_png_ != nullptr) {
        if (target == atom_.targets) {
            const unsigned long offered[] = {atom_.targets, atom_.multiple, atom_.image_png};
            set_longs(requestor, property, kAtomAtom, offered);
            return true;
        }
        if (target != atom_.image_png) return false;
        if (clipboard_png_->size() <= kPieceBytes) { set_text(requestor, property, target, *clipboard_png_); return true; }
        std::erase_if(transfers_, [&](const Transfer& t) { return (t.to == requestor && t.property == property) || t.until < monotonic_ns(); });
        transfers_.push_back(Transfer{requestor, property, clipboard_png_, 0, monotonic_ns() + kSelectionWaitNs});
        (void)x_.XSelectInput(display_, requestor, kPropertyChangeMask);
        const unsigned long size[] = {static_cast<unsigned long>(clipboard_png_->size())};
        set_longs(requestor, property, atom_.incr, size);
        return true;
    }
    if (target == atom_.targets) {
        const unsigned long offered[] = {atom_.targets, atom_.multiple, atom_.utf8_string, atom_.text_plain_utf8, atom_.text_plain, kAtomString};
        set_longs(requestor, property, kAtomAtom, offered);
        return true;
    }
    if (target != atom_.utf8_string && target != atom_.text_plain_utf8 && target != atom_.text_plain && target != kAtomString) return false;
    set_text(requestor, property, target, clipboard_);
    return true;
}

void X11System::serve_selection(const XSelectionRequestEvent& e) {
    XEvent reply{};
    reply.xselection.type = kSelectionNotify;
    reply.xselection.requestor = e.requestor;
    reply.xselection.selection = e.selection;
    reply.xselection.target = e.target;
    reply.xselection.time = e.time;
    const XAtom property = e.property != 0 ? e.property : e.target;
    if (e.selection == atom_.clipboard && owns_clipboard_) {
        if (e.target == atom_.multiple && e.property != 0) {
            std::vector<unsigned long> pairs = longs(e.requestor, e.property, kAnyPropertyType);
            if (pairs.empty()) pairs = longs(e.requestor, e.property, x_.XInternAtom(display_, "ATOM_PAIR", kFalse));
            for (std::size_t i = 0; i + 1 < pairs.size(); i += 2) if (!write_selection(e.requestor, pairs[i], pairs[i + 1])) pairs[i + 1] = 0;
            set_longs(e.requestor, e.property, x_.XInternAtom(display_, "ATOM_PAIR", kFalse), pairs);
            reply.xselection.property = e.property;
        } else if (write_selection(e.requestor, e.target, property)) {
            reply.xselection.property = property;
        }
    }
    (void)x_.XSendEvent(display_, e.requestor, kFalse, 0, &reply);
    (void)x_.XFlush(display_);
}

// Asks a selection's owner and waits for its answer; what others ask of this process meanwhile is answered too.
bool X11System::wait_selection(XAtom selection, XAtom target, XEvent& out) {
    (void)x_.XConvertSelection(display_, selection, target, atom_.jage_selection, helper_, kCurrentTime);
    const std::int64_t end = monotonic_ns() + kSelectionWaitNs;
    while (!dead_) {
        if (x_.XCheckTypedWindowEvent(display_, helper_, kSelectionNotify, &out) != 0) return out.xselection.property != 0;
        XEvent request;
        if (x_.XCheckTypedWindowEvent(display_, helper_, kSelectionRequest, &request) != 0) { serve_selection(request.xselectionrequest); continue; }
        serve_transfers();
        const std::int64_t left = end - monotonic_ns();
        if (left <= 0) return false;
        pollfd fd{x_.XConnectionNumber(display_), POLLIN, 0};
        (void)::poll(&fd, 1, static_cast<int>(std::min<std::int64_t>(left / 1'000'000 + 1, 20)));
    }
    return false;
}

bool X11System::clipboard(std::string& out) {
    out.clear();
    if (owns_clipboard_) { out = clipboard_; return clipboard_png_ == nullptr; }
    if (x_.XGetSelectionOwner(display_, atom_.clipboard) == 0) return false;
    XEvent answer;
    if (!wait_selection(atom_.clipboard, atom_.utf8_string, answer)) return false;
    XAtom actual = 0;
    int format = 0;
    unsigned long count = 0, after = 0;
    unsigned char* data = nullptr;
    (void)x_.XGetWindowProperty(display_, helper_, atom_.jage_selection, 0, 0, kFalse, kAnyPropertyType, &actual, &format, &count, &after, &data);
    if (data != nullptr) (void)x_.XFree(data);
    if (actual != atom_.incr) {
        out = bytes(helper_, atom_.jage_selection, true);
        return true;
    }
    // a long text comes in pieces: each deletion of the property asks for the next, an empty one ends it
    (void)bytes(helper_, atom_.jage_selection, true);
    (void)x_.XFlush(display_);
    std::int64_t end = monotonic_ns() + kSelectionWaitNs;
    while (!dead_ && monotonic_ns() < end) {
        XEvent e;
        if (x_.XCheckTypedWindowEvent(display_, helper_, kPropertyNotify, &e) == 0) {
            pollfd fd{x_.XConnectionNumber(display_), POLLIN, 0};
            (void)::poll(&fd, 1, 20);
            continue;
        }
        if (e.xproperty.atom != atom_.jage_selection || e.xproperty.state != kPropertyNewValue) continue;
        const std::string piece = bytes(helper_, atom_.jage_selection, true);
        if (piece.empty()) return true;
        out += piece;
        end = monotonic_ns() + kSelectionWaitNs;
    }
    return false;
}

// A clipboard manager takes the text over, so that a copy outlives the game.
void X11System::hand_over_clipboard() {
    if (!owns_clipboard_ || x_.XGetSelectionOwner(display_, atom_.clipboard_manager) == 0) return;
    XEvent answer;
    (void)wait_selection(atom_.clipboard_manager, atom_.save_targets, answer);
}

}  // namespace

std::unique_ptr<WindowSystem> open_x11(std::string& why) {
    const Api& a = api();
    if (!a.error.empty()) {
        why = a.error;
        return nullptr;
    }
    auto system = std::make_unique<X11System>(a);
    if (!system->open(why)) return nullptr;
    return system;
}

}  // namespace jage::platform::linux_desktop
