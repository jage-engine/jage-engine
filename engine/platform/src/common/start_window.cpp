// The start window's thread and its one owner; the systems' windows are behind start_window::Surface (manual 04, "Start window").
#include "start_window.hpp"

#include <algorithm>
#include <thread>
#include <utility>

#include "jage/platform/application.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

struct Running {
    std::mutex mutex;
    std::condition_variable woken;
    std::unique_ptr<start_window::Surface> surface;
    std::unique_ptr<StartWindowPainter> painter;
    std::mutex picture;  // over rgba, which the thread draws with `mutex` free
    std::vector<std::uint8_t> rgba;
    std::string line;
    double share = 0;
    std::uint64_t asked = 0;  // moves with every line
    bool closing = false;
    std::uint32_t points_width = 0, points_height = 0, width = 0, height = 0;
    float scale = 0;
    std::int64_t shown_ns = 0;
    std::thread thread;
};

std::mutex g_mutex;  // over g_running and g_last
std::unique_ptr<Running> g_running;
std::unique_ptr<Running> g_leaving;  // told to go; its thread ends by itself
StartWindowState g_last;  // of the window that was closed last
struct AtExit { ~AtExit() { close_start_window(); } } g_at_exit;  // a program that ends while it starts

StartWindowState state_of(Running& r, bool open) {
    const std::lock_guard lock(r.mutex);
    return StartWindowState{open, open && r.shown_ns != 0, r.shown_ns, r.width, r.height, r.scale, r.line, r.share};
}

// Draws with the lock free, so that a caller who sets a line or closes the window never waits for a picture.
void run(Running& r) {
    set_current_thread_name("start-window");
    std::uint32_t width = r.points_width, height = r.points_height, first = 0, rows = 0;
    float scale = 1;
    bool up = r.surface->place(width, height, scale);
    if (up) {
        const std::lock_guard drawing(r.picture);
        up = r.painter->paint(width, height, scale, r.rgba) && r.rgba.size() == std::size_t{width} * height * 4;
    }
    std::unique_lock lock(r.mutex);
    for (std::uint64_t drawn = 0; up && !r.closing;) {
        if (r.shown_ns != 0 && drawn == r.asked) { r.surface->wait(lock, r.woken); continue; }
        drawn = r.asked;
        const std::string line = r.line;
        const double share = r.share;
        const bool first_picture = r.shown_ns == 0;
        lock.unlock();
        {
            const std::lock_guard drawing(r.picture);
            r.painter->paint_line(line, share, r.rgba, first, rows);
            if (first_picture) up = r.surface->show(r.rgba);
            else r.surface->rows(r.rgba, first, rows);
        }
        lock.lock();
        if (first_picture && up) { r.shown_ns = monotonic_ns(); r.width = width; r.height = height; r.scale = scale; }
    }
    lock.unlock();
    r.surface->take_down();
}

// With g_mutex held: out of sight or about to be, and nobody waited.
void let_go() noexcept {
    if (g_running == nullptr) return;
    Running& r = *g_running;
    {
        const std::lock_guard held(r.mutex);
        r.closing = true;
        r.surface->leave();
        r.surface->wake(r.woken);
    }
    g_last = state_of(r, false);
    g_leaving = std::move(g_running);
}

void wait_for_the_end() noexcept {
    if (g_leaving == nullptr) return;
    g_leaving->thread.join();
    g_leaving.reset();
}

}  // namespace

bool open_start_window(StartWindowDesc desc) {
    if (batch_mode() || desc.painter == nullptr || desc.width == 0 || desc.height == 0) return false;
    const std::lock_guard lock(g_mutex);
    if (g_running != nullptr) return false;
    wait_for_the_end();
    g_last = {};
    auto r = std::make_unique<Running>();
    r->surface = start_window::make_surface(desc);
    if (r->surface == nullptr) return false;
    r->painter = std::move(desc.painter);
    r->points_width = desc.width;
    r->points_height = desc.height;
    r->thread = std::thread([&running = *r] { run(running); });
    g_running = std::move(r);
    return true;
}

void set_start_window_line(std::string_view line, double share) {
    const std::lock_guard lock(g_mutex);
    if (g_running == nullptr) return;
    Running& r = *g_running;
    const std::lock_guard held(r.mutex);
    const double wanted = std::max(r.share, std::clamp(share, 0.0, 1.0));
    if (r.line == line && r.share == wanted) return;
    r.line = line;
    r.share = wanted;
    ++r.asked;
    r.surface->wake(r.woken);
}

void raise_start_window(const NativeSurface& over) {
    const std::lock_guard lock(g_mutex);
    if (g_running == nullptr) return;
    const std::lock_guard held(g_running->mutex);
    g_running->surface->raise(over);
    g_running->surface->wake(g_running->woken);
}

void release_start_window() noexcept {
    const std::lock_guard lock(g_mutex);
    let_go();
}

void close_start_window() noexcept {
    const std::lock_guard lock(g_mutex);
    let_go();
    wait_for_the_end();
}

StartWindowState start_window_state() {
    const std::lock_guard lock(g_mutex);
    return g_running != nullptr ? state_of(*g_running, true) : g_last;
}

bool start_window_pixels(std::vector<std::uint8_t>& rgba, std::uint32_t& width, std::uint32_t& height) {
    const std::lock_guard lock(g_mutex);
    if (g_running == nullptr) return false;
    const StartWindowState state = state_of(*g_running, true);
    const std::lock_guard drawing(g_running->picture);
    rgba = g_running->rgba;
    width = state.width;
    height = state.height;
    return state.shown;
}

}  // namespace jage::platform
