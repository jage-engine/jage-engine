// Device haptics behind one interface (manual 04, "Device haptics"): the checks, the selected backend, the null backend's record.
#include "jage/platform/haptics.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <memory>
#include <mutex>

#include "haptics_internal.hpp"
#include "jage/platform/haptics_backend.hpp"

namespace jage::platform::haptics {
namespace {

class NullBackend final : public SystemBackend {
public:
    std::string_view name() const noexcept override { return "null"; }
    void state(bool& available, bool& off, std::string& reason) override {
        available = config_.available;
        off = config_.available && config_.off;
        reason = config_.reason;
        if (reason.empty() && !available) reason = "the null backend is configured without haptics";
        if (reason.empty() && off) reason = "the null backend is configured with the touch-feedback setting off";
    }
    void play(const Play& p) override {
        if (played_.size() == null_backend::kMaxPlayed) played_.pop_front();
        played_.push_back(p);
    }
    void configure(const null_backend::Config& c) {
        config_ = c;
        played_.clear();
    }
    std::vector<Play> played() const { return {played_.begin(), played_.end()}; }

private:
    null_backend::Config config_;
    std::deque<Play> played_;
};

struct State {
    std::mutex mutex;
    std::atomic<SystemBackendFactory> factory{nullptr};
    Backend selected = Backend::System;
    std::unique_ptr<SystemBackend> system;
    bool system_made = false;
    NullBackend null;
};

State& state() {
    static State s;
    return s;
}

// The system backend, made on its first use; null when the build has none. Under the lock.
SystemBackend* system_locked(State& s) {
    if (!s.system_made) {
        s.system_made = true;
        const SystemBackendFactory f = s.factory.load();
        s.system = f != nullptr ? f() : detail::make_builtin_backend();
    }
    return s.system.get();
}

SystemBackend* backend_locked(State& s) { return s.selected == Backend::Null ? &s.null : system_locked(s); }

Availability availability_of(SystemBackend* b) {
    Availability a;
    if (b == nullptr) {
        a.backend = "none";
        a.reason = std::string(detail::builtin_missing_reason());
        return a;
    }
    a.backend = b->name();
    b->state(a.available, a.off, a.reason);
    if (!a.available) a.off = false;
    return a;
}

Status play(const Play& p) {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    SystemBackend* b = backend_locked(s);
    if (b == nullptr) return Status::NotSupported;
    bool available = false, off = false;
    std::string reason;
    b->state(available, off, reason);
    if (!available) return Status::NotSupported;
    if (off) return Status::Off;
    b->play(p);
    return Status::Ok;
}

}  // namespace

std::string_view status_name(Status s) noexcept {
    switch (s) {
        case Status::Ok: return "ok";
        case Status::NotSupported: return "not-supported";
        case Status::Off: return "off";
        case Status::InvalidRequest: return "invalid-request";
    }
    return "unknown";
}

std::string_view kind_name(Kind k) noexcept {
    switch (k) {
        case Kind::Impact: return "impact";
        case Kind::Selection: return "selection";
        case Kind::Notification: return "notification";
        case Kind::Vibrate: return "vibrate";
    }
    return "unknown";
}

Status check_vibrate(float seconds, std::uint32_t& ms, std::string& error) {
    ms = 0;
    if (!std::isfinite(seconds) || seconds <= 0.0f) {
        error = "a vibration lasts more than 0 seconds";
        return Status::InvalidRequest;
    }
    const double whole = std::max(1.0, std::round(static_cast<double>(seconds) * 1000.0));
    if (whole > static_cast<double>(kMaxVibrateMs)) {
        error = "a vibration lasts at most " + std::to_string(kMaxVibrateMs / 1000) + " seconds";
        return Status::InvalidRequest;
    }
    ms = static_cast<std::uint32_t>(whole);
    return Status::Ok;
}

void select(Backend b) {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    s.selected = b;
}

Backend selected() noexcept {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    return s.selected;
}

Availability availability() {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    return availability_of(backend_locked(s));
}

Availability system_availability() {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    return availability_of(system_locked(s));
}

Status impact(Impact strength) {
    if (strength > Impact::Heavy) return Status::InvalidRequest;
    return play(Play{Kind::Impact, static_cast<std::uint8_t>(strength), 0});
}

Status selection() { return play(Play{Kind::Selection, 0, 0}); }

Status notification(Notification type) {
    if (type > Notification::Error) return Status::InvalidRequest;
    return play(Play{Kind::Notification, static_cast<std::uint8_t>(type), 0});
}

Status vibrate(float seconds) {
    std::uint32_t ms = 0;
    std::string error;
    if (const Status c = check_vibrate(seconds, ms, error); c != Status::Ok) return c;
    return play(Play{Kind::Vibrate, 0, ms});
}

void shutdown() {
    std::unique_ptr<SystemBackend> gone;
    State& s = state();
    const std::lock_guard lock(s.mutex);
    gone = std::move(s.system);
    s.system_made = false;
}

void register_system_backend(SystemBackendFactory factory) noexcept { state().factory.store(factory); }

}  // namespace jage::platform::haptics

namespace jage::platform::haptics::null_backend {

void configure(const Config& c) {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    s.null.configure(c);
}

std::vector<Play> played() {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    return s.null.played();
}

}  // namespace jage::platform::haptics::null_backend
