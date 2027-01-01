#pragma once
// What a window system of the Linux desktop gives window_linux.cpp: one object per open connection, every call on the thread that ran init().
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/desktop.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform::linux_desktop {

class WindowSystem {
public:
    virtual ~WindowSystem() = default;
    WindowSystem() = default;
    WindowSystem(const WindowSystem&) = delete;
    WindowSystem& operator=(const WindowSystem&) = delete;

    [[nodiscard]] virtual bool alive() const noexcept = 0;  // false once the server closed the connection
    virtual void poll() = 0;                                // hands what is pending to backend::queue_event
    virtual void wait(double timeout_seconds) = 0;
    virtual void wake() noexcept = 0;                       // any thread

    [[nodiscard]] virtual bool create(WindowId id, const WindowDesc& desc) = 0;
    virtual void destroy(WindowId id) noexcept = 0;
    virtual void set_title(WindowId id, std::string_view title) = 0;
    virtual void set_size(WindowId id, std::uint32_t width, std::uint32_t height) = 0;  // points
    virtual void set_position(WindowId id, std::int32_t x, std::int32_t y) = 0;          // top-left on the root, pixels
    virtual void framebuffer_size(WindowId id, std::uint32_t& width, std::uint32_t& height) const noexcept = 0;
    [[nodiscard]] virtual float scale(WindowId id) const noexcept = 0;
    [[nodiscard]] virtual NativeSurface surface(WindowId id) const noexcept = 0;
    virtual void show(WindowId id, bool show) = 0;
    [[nodiscard]] virtual bool state(WindowId id, WindowState& out) = 0;
    [[nodiscard]] virtual bool stands(WindowId id, WindowPlace& out) = 0;
    virtual void set_background(WindowId id, float r, float g, float b) = 0;
    virtual void focus(WindowId id) = 0;
    [[nodiscard]] virtual bool focused(WindowId id) const noexcept = 0;
    virtual void set_mode(WindowId id, WindowMode mode, std::uint32_t width, std::uint32_t height) = 0;  // pixels, 0 keeps the size
    [[nodiscard]] virtual WindowMode mode(WindowId id) const noexcept = 0;
    [[nodiscard]] virtual std::vector<DisplayResolution> resolutions(WindowId id) = 0;
    [[nodiscard]] virtual std::vector<DisplayInfo> displays() = 0;

    virtual void mouse_position(WindowId id, float& x, float& y) noexcept = 0;  // points
    [[nodiscard]] virtual bool post_pointer(WindowId id, EventType type, MouseButton button, float x, float y) = 0;
    virtual void set_cursor_visible(bool visible) = 0;
    virtual void set_shape(WindowId id, CursorShape shape) = 0;
    [[nodiscard]] virtual bool cursor_hidden() const noexcept = 0;
    [[nodiscard]] virtual bool shape_shown(WindowId id, CursorShape shape) const noexcept = 0;  // the window's cursor is that shape while visible
    virtual void set_captured(WindowId id, bool captured) = 0;
    virtual void set_confined(WindowId id, bool confined) = 0;
    virtual void set_secure(WindowId id, bool secure) = 0;  // no input method reads what the window's keys type
    [[nodiscard]] virtual std::string key_label(Key key) = 0;  // empty: the layout prints nothing of its own on it
    [[nodiscard]] virtual std::string layout() = 0;
    [[nodiscard]] virtual bool clipboard(std::string& out) = 0;
    virtual void set_clipboard(std::string_view text) = 0;
    [[nodiscard]] virtual bool set_clipboard_png(std::span<const std::uint8_t> png) = 0;
    [[nodiscard]] virtual std::size_t icon_images() const noexcept = 0;
    virtual void set_file_drops(WindowId id, FileDrops mode) = 0;

    [[nodiscard]] virtual WindowId focused_window() const noexcept = 0;  // 0: none of ours
    // While a file chooser is open every window draws on and takes no key, press or drop, as beside a modal dialog; a press brings the window of `chooser` forward.
    virtual void lock_input(bool locked, std::uint32_t chooser) = 0;
    [[nodiscard]] virtual bool take_escape() noexcept = 0;  // Escape was pressed in a locked window since the last call
};

// The X server DISPLAY names (Xwayland on a Wayland desktop, gamescope on the Steam Deck); null with the reason in `why`.
[[nodiscard]] std::unique_ptr<WindowSystem> open_x11(std::string& why);

// A message box on a connection of its own, so it also opens before init() and beside the game's windows; false when none could open.
[[nodiscard]] bool x11_message_box(const MessageBoxDesc& desc, unsigned long parent, MessageResult& out);

// The pixels of an 8-bit RGBA PNG without interlacing, as app_icon.hpp embeds them; false for any other file.
[[nodiscard]] bool decode_icon_png(std::span<const std::uint8_t> png, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba);
// The PNGs of a window's icon up to `largest` pixels: a built game's own, which its build lays into icons/hicolor of the program's `folder`, else the engine's.
[[nodiscard]] std::vector<std::vector<std::uint8_t>> window_icon_pngs(std::string_view folder, std::uint32_t largest);

}  // namespace jage::platform::linux_desktop
