#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/platform/pen.hpp"
#include "jage/platform/window.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/ui/shortcut.hpp"

// The windowed host of a program drawn by the UI toolkit: windows, device, fonts, stylesheets, events, idle wait, screenshots (manual 13).
namespace jage::ui {

constexpr float kTooltipDelay = 0.4f;  // seconds of rest before a tooltip shows (JAGE docs/39 section 7.14)

// One window of a host with its document; headless it has no OS window and paints only into screenshots.
struct HostWindow {
    platform::WindowId window = 0;  // 0 in headless mode
    rhi::SwapchainHandle swapchain;
    int vsync_applied = 1;  // platform::vsync_count() as the swapchain has it
    std::int32_t x = 0, y = 0;                // top-left in desktop coordinates
    bool positioned = false;
    std::string display;                      // display name reported by the OS
    std::uint32_t width = 1280, height = 800;  // the framebuffer in pixels
    float dpi = 1.0f;                           // pixels per point (2 on Retina); the document lays out in points
    [[nodiscard]] std::uint32_t points_width() const noexcept { return layout_extent(width, dpi); }
    [[nodiscard]] std::uint32_t points_height() const noexcept { return layout_extent(height, dpi); }
    std::unique_ptr<Document> doc;
    std::size_t tag = static_cast<std::size_t>(-1);  // the owner's number for the window (the editor's floating group)
    bool closed = false;  // a window other than the main one that the person closed
    bool dirty = true;    // an event or a resize since the last paint
    bool blur_waits = false;  // the focus went while a pen pressed: the document hears of it after the lift
    bool text_waits = false;  // the last paint left out a text whose letters are still being made
    std::uint64_t text_revision = 0, face_revision = 0;  // FontSet::revision() at the last paint, face_revision() at the last layout
    const Element* tip_source = nullptr;  // the element under the pointer whose tooltip is pending or shown (compared, never read)
    double tip_time = 0;                  // seconds the pointer rested on it
    Rect tip_over;                        // where it stood when its tooltip was placed
    platform::CursorShape cursor_shape = platform::CursorShape::Arrow;  // last cursor shape sent to platform::set_cursor_shape
    bool cursor_synced = false;
    std::vector<std::string> files_out;  // of a drag that left the program's windows: the system gets them after the frame without the ghost
};

// Whether a point lies more than `margin` beyond the box around all the rectangles: a drag there heads for no window of the program.
[[nodiscard]] bool beyond_windows(std::span<const Rect> windows, float x, float y, float margin) noexcept;

struct WindowHostDesc {
    std::string subsystem = "ui";       // the diagnostics' subsystem
    std::string device_name = "jage-ui";
    std::string title = "JAGE";         // the main window's title
    std::uint32_t width = 1440, height = 900;  // the main window in points when it opens on a display
    bool fits_work_area = false;               // the main window opens inside its display's work area, smaller where that has no room for it; set_size is exact
    std::vector<std::string> stylesheets;      // files every document of the host loads, in order
    std::string font_directory;                // the chrome's faces (Roboto, Noto Naskh Arabic, the defaults); empty: the engine's font library
    bool installed_font_fallback = false;      // an installed Arial or DejaVu may stand in for a missing Roboto
    std::string tooltip_class = "jage-tooltip";
    bool file_drops = false;                   // files dragged in from other programs reach the documents as a drag of type "files"
    Color clear = Color::rgba(0.16f, 0.16f, 0.17f, 1);
    bool headless = false;
};

// What the owner adds to a host; every hook may be empty.
struct WindowHostHooks {
    std::function<bool(HostWindow*, const platform::Event&)> event;  // first look at each event (window null: not one of the host's); true takes it
    std::function<bool(const Shortcut&)> shortcut;                   // a key chord outside a text field; true when it ran
    std::function<float(std::uint32_t tablet, float raw)> pressure;  // what the elements get for the pressure of a pen that is down
    std::function<void(HostWindow&)> before_paint;                    // before a window's document is painted
    std::function<void(HostWindow&, const DrawList&)> after_paint;   // the visible batches, also for a screenshot's warm paint
    std::function<void(CanvasRenderer&, bool offscreen)> upload;      // images for the renderer; offscreen: a fresh renderer of a screenshot
    std::function<void(CanvasRenderer&)> in_frame;                    // inside a window's frame, before its draw
    std::function<void(HostWindow&)> before_picture;                  // a screenshot's last step before its render
    std::function<void()> begin_frame;  // opens the device frame a window draws in unless the owner has one open (empty: the device's)
    std::function<void()> end_frame;    // ends it (empty: the device's)
};

// Fills `out` from a key event: false for a key without a name.
[[nodiscard]] bool shortcut_of(const platform::Event& e, Shortcut& out);

// The chrome's faces into `fonts` from `directory` (empty: the engine's font library): Roboto, Arabic, and the defaults on demand.
// Without Roboto there an installed font stands in only with `installed_fallback`; else the error names the folder it read.
[[nodiscard]] bool load_chrome_fonts(FontSet& fonts, std::string_view subsystem, std::string& error, std::string_view directory = {}, bool installed_fallback = true);
// Roboto of `directory` (empty: the engine's font library), else with `installed_fallback` an installed font, else empty.
[[nodiscard]] std::string chrome_font_path(std::string_view directory = {}, bool installed_fallback = true);

// The parts of WindowHost::init that take time, in their order.
enum class HostStart : std::uint8_t { Device, Interface, Window };

class WindowHost {
public:
    explicit WindowHost(WindowHostDesc desc);
    ~WindowHost();
    WindowHost(const WindowHost&) = delete;
    WindowHost& operator=(const WindowHost&) = delete;
    // platform (with a display), device, fonts, stylesheets, the main window and its document
    // `starts` is told each part as it begins
    [[nodiscard]] bool init(std::string& error, const std::function<void(HostStart)>& starts = {});
    void set_hooks(WindowHostHooks hooks) { hooks_ = std::move(hooks); }
    [[nodiscard]] bool headless() const noexcept { return desc_.headless; }

    [[nodiscard]] HostWindow& main_window() noexcept JAGE_LIFETIMEBOUND { return *windows_.front(); }
    [[nodiscard]] const std::vector<std::unique_ptr<HostWindow>>& windows() const noexcept JAGE_LIFETIMEBOUND { return windows_; }
    // another window of `width` x `height` points at the main window's scale, with its own document
    HostWindow& open_window(const std::string& title, std::uint32_t width, std::uint32_t height,
                            bool positioned = false, std::int32_t x = 0, std::int32_t y = 0) JAGE_LIFETIMEBOUND;
    void close_window(std::size_t index);  // never the main window (index 0)
    void close_windows();                   // every window, before the owner releases what draws on the device

    [[nodiscard]] rhi::Device* device() const noexcept { return device_.get(); }
    // After a loss: a new device, canvas renderer and swapchain per window; the owner first lets go of everything on the old one.
    [[nodiscard]] bool renew_device(std::string& error);
    [[nodiscard]] Painter& painter() noexcept JAGE_LIFETIMEBOUND { return *painter_; }
    [[nodiscard]] CanvasRenderer* renderer() noexcept { return renderer_.get(); }  // null on the null device
    [[nodiscard]] std::string theme_text() const;  // the loaded stylesheets, in order

    void set_size(std::uint32_t width, std::uint32_t height);  // the main window's size in points
    void set_dpi(float scale);                                  // headless: pixels per point of the main window (a window takes its screen's)
    void sync_framebuffer(HostWindow& w);                       // a window's framebuffer and scale as the platform reports them

    void poll_events();                          // the platform's events, each through handle_event
    void handle_event(const platform::Event& e);  // one platform event: mouse positions in window points
    void handle_event(HostWindow& w, const platform::Event& e);  // delivers an event directly to one window
    // the button an event stands for: on a Mac the left one pressed with Control is the right one until its release
    [[nodiscard]] platform::MouseButton pressed_button(const platform::Event& e) const noexcept { return control_press_ && e.button == platform::MouseButton::Left ? platform::MouseButton::Right : e.button; }
    bool run_shortcut(const platform::Event& e);  // a key event against the shortcut hook; true when one ran

    void begin_pass() noexcept { painted_ = rests_ = false; }
    // Brings a window's document up to date and paints it when anything changed or `force`; true when it painted.
    bool present(HostWindow& w, float dt, bool force);
    // Events, then every window: false once the person quit.
    bool frame(float dt);
    // Seconds a loop may block in platform::wait_events: 0 while a window changed or animates, a pending tooltip's rest, else `heartbeat`.
    [[nodiscard]] double idle_wait(double heartbeat) const;
    [[nodiscard]] bool painted() const noexcept { return painted_; }
    [[nodiscard]] bool rests() const noexcept { return rests_; }  // a window that has to paint waits for the graphics card after a hang
    [[nodiscard]] std::uint64_t repaints() const noexcept { return repaints_; }  // window paints so far (rendered and presented with a display)
    void request_quit() noexcept { quit_ = true; }
    void withdraw_quit() noexcept { quit_ = false; }  // the person kept the program open
    [[nodiscard]] bool quit_requested() const noexcept { return quit_; }
    [[nodiscard]] bool pen_presses() const noexcept { return pen_.presses(); }

    // A window's document as RGBA8 at its framebuffer's size, offscreen on the host's device.
    [[nodiscard]] bool screenshot(HostWindow& w, std::vector<std::uint8_t>& out, std::string& error);

private:
    void make_document(HostWindow& w);
    [[nodiscard]] bool open_device(std::string& error);
    [[nodiscard]] bool open_renderer(std::string& error);
    void make_swapchain(HostWindow& w);
    void create_surface(HostWindow& w, const std::string& title, std::uint32_t width, std::uint32_t height);
    bool update_tooltip(HostWindow& w, float dt);  // true when the tooltip appeared, went or moved
    void sync_cursor(HostWindow& w);               // sends the document's resolved cursor shape to the platform window
    bool lay_out_new_faces(HostWindow& w);         // on a Wall clock: a face read since the window's last layout sizes its texts anew
    void render(HostWindow& w);
    void send_files_out();  // hands the files of drags that left the windows to the system (platform::drag_files_out)
    [[nodiscard]] HostWindow* other_window(const HostWindow& from, float& x, float& y);  // the window under a drag that left `from`, the point in it
    WindowHostDesc desc_;
    WindowHostHooks hooks_;
    void route(HostWindow& w, const platform::Event& e);  // one event in the mouse's terms
    [[nodiscard]] PointerEvent with_pen(PointerEvent p, const platform::Event& e) const;
    platform::PenPointer pen_;
    bool control_press_ = false;  // macOS: the left button went down with Control, so it stands for the right one
    bool control_held_ = false;   // macOS: and it is still down
    bool platform_up_ = false, quit_ = false, painted_ = true, rests_ = false;
    std::int64_t fits_until_ns_ = 0;  // the main window is fitted again until its window manager has framed it or that time; 0: it stays as it is
    bool faces_ahead_ = false;  // the read of the chrome's large fallback faces has begun
    std::uint64_t repaints_ = 0;
    std::unique_ptr<rhi::Device> device_;
    std::shared_ptr<FontSet> fonts_;
    std::unique_ptr<Painter> painter_;
    std::unique_ptr<CanvasRenderer> renderer_;
    std::vector<std::pair<std::string, std::string>> sheets_;  // file name and text
    std::vector<std::unique_ptr<HostWindow>> windows_;
};

}  // namespace jage::ui
