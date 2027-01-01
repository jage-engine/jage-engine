#pragma once
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "jage/platform/start_window.hpp"

// One system's start window: the window's thread calls everything but the constructor, `raise`, `leave` and the destructor (manual 04, "Start window").
namespace jage::platform::start_window {

class Surface {
public:
    Surface() = default;
    virtual ~Surface() = default;
    Surface(const Surface&) = delete;
    Surface& operator=(const Surface&) = delete;
    // The screen's scale and the window's size in pixels there; false without a screen.
    [[nodiscard]] virtual bool place(std::uint32_t& width, std::uint32_t& height, float& scale) = 0;
    [[nodiscard]] virtual bool show(const std::vector<std::uint8_t>& rgba) = 0;
    virtual void rows(const std::vector<std::uint8_t>& rgba, std::uint32_t first, std::uint32_t count) = 0;
    virtual void raise(const NativeSurface& over) = 0;  // with the mutex of `wait` held, and `wake` after it
    virtual void leave() noexcept {}  // from the closing thread: out of sight at once where only that thread may do it
    virtual void take_down() {}  // the thread's last call
    // Until `wake` was called; `lock` is free meanwhile. A system whose windows need their messages read does that here.
    virtual void wait(std::unique_lock<std::mutex>& lock, std::condition_variable& woken) { woken.wait(lock); }
    virtual void wake(std::condition_variable& woken) noexcept { woken.notify_all(); }
};

// Null where the system has no such window or the session no display.
[[nodiscard]] std::unique_ptr<Surface> make_surface(const StartWindowDesc& desc);

}  // namespace jage::platform::start_window
