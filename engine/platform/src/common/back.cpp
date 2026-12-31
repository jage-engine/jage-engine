// Android's Back (manual 04, "Back"): a Back no consumer took by the next drain runs the backend's default action.
#include <atomic>
#include <span>

#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/window.hpp"
#include "suspend_internal.hpp"

namespace jage::platform {
namespace {
std::atomic<bool> g_default{true};
std::atomic<bool> g_taken{false};
std::atomic<bool> g_due{false};
std::atomic<backend::BackAction> g_action{nullptr};
}  // namespace

bool back_default() noexcept { return g_default.load(std::memory_order_relaxed); }
void set_back_default(bool on) noexcept { g_default.store(on, std::memory_order_relaxed); }
void take_back() noexcept { g_taken.store(true, std::memory_order_relaxed); }

namespace backend {
void set_back_action(BackAction action) noexcept { g_action.store(action, std::memory_order_release); }
}  // namespace backend

namespace detail {
void back_drain(std::span<const Event> drained) noexcept {
    const bool due = g_due.exchange(false, std::memory_order_relaxed);
    const bool taken = g_taken.exchange(false, std::memory_order_relaxed);
    if (due && !taken && back_default())
        if (const backend::BackAction action = g_action.load(std::memory_order_acquire)) action();
    for (const Event& e : drained)
        if (e.back && e.type == EventType::KeyDown && !e.repeat) g_due.store(true, std::memory_order_relaxed);
}
}  // namespace detail

}  // namespace jage::platform
