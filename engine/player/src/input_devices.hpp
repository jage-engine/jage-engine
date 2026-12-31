#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/platform/inject.hpp"

namespace jage::player {

[[nodiscard]] bool script_mouse_button(const core::json::Value& row, platform::MouseButton& button, std::string& error);

class KeyScript {
public:
    using Label = std::string (*)(platform::Key);
    [[nodiscard]] static bool recognizes(const core::json::Value& value);
    [[nodiscard]] bool append(const core::json::Value& value, std::string& error, Label label = platform::key_label);
    void finish();
    std::uint64_t apply(std::uint64_t frame, platform::WindowId window);
    void release(std::uint64_t frame, platform::WindowId window);
    void apply_next(platform::WindowId window);
    void cancel(platform::WindowId window);

private:
    struct Step {
        std::uint64_t frame = 0;
        platform::Key key = platform::Key::Unknown;
        bool down = false, system = false;
    };
    std::vector<Step> steps_, ups_;
    std::size_t next_ = 0, next_up_ = 0;
    std::array<bool, static_cast<std::size_t>(platform::Key::Count)> held_{}, system_held_{};
    static void inject(const Step& step, platform::WindowId window);
    void take(const Step& step, platform::WindowId window);
};

class GamepadScript {
public:
    [[nodiscard]] bool empty() const noexcept { return steps_.empty(); }
    [[nodiscard]] bool append(const core::json::Value& value, std::string& error);
    [[nodiscard]] bool finish(std::string& error);
    [[nodiscard]] bool start(std::string& error);
    std::uint64_t apply(std::uint64_t frame);
    void cancel();

private:
    struct Step {
        std::uint64_t frame = 0;
        std::uint32_t id = 0;
        platform::GamepadState state;
        bool automatic = false;
    };
    struct Pad {
        bool used = false;
        std::uint32_t slot = platform::kNoGamepad;
        platform::DeviceClass device_class = platform::DeviceClass::None;
    };
    std::array<Pad, platform::kMaxGamepads> pads_{};
    std::vector<Step> steps_;
    std::size_t next_ = 0;
};

}  // namespace jage::player
