// What a panel shows of files: read beside the frames of a window, the last read shown meanwhile.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "jage/editor/session.hpp"
#include "jage/platform/time.hpp"

namespace jage::editor {

template <typename T> class HeldRead {
public:
    // What was read of `of` last, null while a window makes the first read. It is read again when `turn` changes.
    // `changed` runs with a read that came later and marks the panel that shows it: no other one is built again.
    const T* now(Session& s, const std::string& of, const std::string& turn, std::function<T()> read, std::function<void()> changed) JAGE_LIFETIMEBOUND {
        State& h = *state_;
        std::string wanted = std::to_string(s.project_revision()) + " " + of;
        if (h.of != wanted) { h.of = std::move(wanted); h.value.reset(); h.asked.reset(); }
        if (h.asked == turn || h.reading) return shown();
        h.asked = turn;
        if (!s.saves_beside()) { h.value = read(); return shown(); }
        const auto made = std::make_shared<std::optional<T>>();
        std::string error;
        h.reading = s.start_background("panel-read-" + std::to_string(reinterpret_cast<std::uintptr_t>(&h)), "", [made, read] { *made = read(); },
                                       [made, held = std::weak_ptr<State>(state_), from = h.of, changed = std::move(changed)](Session&) {
                                           const std::shared_ptr<State> to = held.lock();
                                           if (to == nullptr) return;
                                           to->reading = false;
                                           if (to->of == from) to->value = std::move(*made);
                                           changed();
                                       }, error, Session::JobPanels::Leave);
        if (!h.reading) h.value = read();
        return shown();
    }
    [[nodiscard]] const T* shown() const noexcept JAGE_LIFETIMEBOUND { return state_->value ? &*state_->value : nullptr; }
    [[nodiscard]] bool reading() const noexcept { return state_->reading; }

private:
    struct State {
        std::string of;
        std::optional<std::string> asked;
        std::optional<T> value;
        bool reading = false;
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();
};

// Every two seconds of a window at most: a panel that lists files looks then whether another program changed them.
class FileLooks {
public:
    [[nodiscard]] bool due(const Session& s) noexcept {
        const std::int64_t now = platform::monotonic_ns();
        if (!s.saves_beside() || now - last_ns_ < 2'000'000'000) return false;
        last_ns_ = now;
        return true;
    }

private:
    std::int64_t last_ns_ = 0;
};

}  // namespace jage::editor
