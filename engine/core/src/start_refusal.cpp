#include "jage/core/start_refusal.hpp"

#include <atomic>

namespace jage::core {

namespace {
constinit std::atomic<StartRefusalListener> g_listener{nullptr};
}  // namespace

void set_start_refusal_listener(StartRefusalListener listener) noexcept { g_listener.store(listener, std::memory_order_release); }

void report_start_refusal(StartKind kind, std::string_view why) noexcept {
    if (const StartRefusalListener listener = g_listener.load(std::memory_order_acquire); listener != nullptr) listener(kind, why);
}

}  // namespace jage::core
