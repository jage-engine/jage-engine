#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/platform/window.hpp"

JAGE_FP_STRICT_BEGIN

// The small frameless window of a program that is starting, made by the system's own calls before there is a graphics device (manual 04, "Start window").
namespace jage::platform {

// What the window shows: RGBA with 8 bits each, opaque, rows top-down. The window calls it on a thread of its own.
class StartWindowPainter {
public:
    StartWindowPainter() = default;
    virtual ~StartWindowPainter() = default;
    StartWindowPainter(const StartWindowPainter&) = delete;
    StartWindowPainter& operator=(const StartWindowPainter&) = delete;
    // The whole picture at `scale` pixels per point; false leaves the program without the window.
    [[nodiscard]] virtual bool paint(std::uint32_t width, std::uint32_t height, float scale, std::vector<std::uint8_t>& rgba) = 0;
    // The rows from `first` on that change with the line and the bar, drawn again into the same picture; `share` is 0 to 1.
    virtual void paint_line(std::string_view line, double share, std::vector<std::uint8_t>& rgba, std::uint32_t& first, std::uint32_t& rows) = 0;
};

struct StartWindowDesc {
    std::string title;                         // what the system and a screen reader call it
    std::uint32_t width = 720, height = 405;   // points
    std::unique_ptr<StartWindowPainter> painter;
    bool on_screen_of = false;                 // on the screen that shows this desktop point, else on the one a new window of the program opens on
    std::int32_t x = 0, y = 0;
};

// Puts the window up beside the caller, which goes on at once; on macOS call it on the main thread. It takes no keyboard focus and has no
// button in the task bar. False in batch mode, without a display or while one stands.
bool open_start_window(StartWindowDesc desc);
// What the program does now and the share of its steps it has begun; a smaller share than the last one leaves the bar where it is.
void set_start_window_line(std::string_view line, double share);
// Above the program's own window that has just opened (native_surface of it), where that came up in front.
void raise_start_window(const NativeSurface& over);
// Lets the window go and comes back at once: its thread takes it away. For a start that is through.
void release_start_window() noexcept;
// Takes the window away and comes back when it is gone. Every dialog of this layer does so before it opens.
void close_start_window() noexcept;

struct StartWindowState {
    bool open = false;           // asked for and not closed
    bool shown = false;          // its picture is on the screen
    std::int64_t shown_ns = 0;   // monotonic_ns() of that moment, kept after the close
    std::uint32_t width = 0, height = 0;  // in pixels
    float scale = 0;
    std::string line;
    double share = 0;
};
[[nodiscard]] StartWindowState start_window_state();
// The picture as it stands in the window, for a test or a report; false without one.
[[nodiscard]] bool start_window_pixels(std::vector<std::uint8_t>& rgba, std::uint32_t& width, std::uint32_t& height);

}  // namespace jage::platform

JAGE_FP_STRICT_END
