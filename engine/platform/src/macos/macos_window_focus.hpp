#pragma once

#include <optional>

#include "jage/platform/backend.hpp"

namespace jage::platform::macos {

class WindowFocus {
public:
    void first_show(WindowId id) { pending_ = id; }
    [[nodiscard]] WindowId pending() const { return pending_.value_or(0); }

    void became_key(WindowId id) {
        pending_.reset();
        if (key_ == id) return;
        key_ = id;
        Event e;
        e.type = EventType::WindowFocus;
        e.window = id;
        backend::queue_event(e);
        backend::ask_keyboard();
    }

    void resigned(WindowId id) {
        if (pending_ == id) pending_.reset();
        if (key_ == id) key_.reset();
    }

    // Making a window key can call became_key synchronously or leave an already-key window unchanged.
    void finish_show(WindowId id, bool active, bool key, auto make_key) {
        if (pending_ != id || !active) return;
        pending_.reset();
        if (key || make_key()) became_key(id);
    }

private:
    std::optional<WindowId> pending_;
    std::optional<WindowId> key_;
};

}  // namespace jage::platform::macos
