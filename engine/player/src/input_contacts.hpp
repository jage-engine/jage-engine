#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/platform/inject.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::player {

class ContactScript {
public:
    [[nodiscard]] static bool recognizes(const core::json::Value& value);
    [[nodiscard]] bool append(const core::json::Value& value, std::uint32_t hz, std::string& error);
    [[nodiscard]] bool finish(std::string& error);
    std::uint64_t apply(std::uint64_t frame, platform::WindowId window, bool native = false);
    void cancel(platform::WindowId window, bool native = false);

private:
    struct Step {
        std::uint64_t frame = 0;
        platform::TouchPhase phase = platform::TouchPhase::Began;
        std::uint32_t id = 0;
        float x = 0, y = 0;
        float pressure = 1.0f;
        float radius = 0.0f;
        float tilt_x = 0.0f, tilt_y = 0.0f;
        platform::MouseButton button = platform::MouseButton::Count;
        bool pen = false;
        bool eraser = false;
        bool barrel = false;
        bool check_from = false;
    };
    static constexpr std::int64_t kMaxFrame = 1'000'000'000;
    static constexpr std::size_t kMaxSteps = 1'000'000;
    std::array<bool, static_cast<std::size_t>(platform::MouseButton::Count)> buttons_{};
    float mouse_x_ = 0, mouse_y_ = 0;
    void mouse(platform::WindowId window, bool native, platform::EventType type, platform::MouseButton button);
    std::vector<Step> steps_;
    std::size_t next_ = 0;

    static bool fail(std::string& error, const char* text);
    static bool position(const core::json::Value* value, float& x, float& y);
    bool operation(const core::json::Value& value, std::uint64_t frame, std::uint32_t hz, bool group, std::string& error);
};

}  // namespace jage::player

JAGE_FP_STRICT_END
