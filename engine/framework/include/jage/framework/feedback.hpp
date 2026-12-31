#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::ui { class Element; }

namespace jage::framework {
enum class Cue { Move, Tick, Open, Back, Confirm, Error };
using Sounds = std::map<std::string, std::string, std::less<>>;

class Feedback {
public:
    Feedback();
    ~Feedback();
    Feedback(const Feedback&) = delete;
    Feedback& operator=(const Feedback&) = delete;
    Sounds sounds;
    std::function<void(std::string_view)> play;
    std::function<std::uint32_t()> gamepad;
    std::function<void(std::uint32_t, float, float)> rumble;
    void request(Cue cue, const Sounds& screen, const jage::ui::Element* element = nullptr);
    void update(float seconds, bool vibration, bool reduce = false);
    void stop();
private:
    std::string group_;
    std::string bus_;
    Cue priority_ = Cue::Move;
    bool pending_ = false;
    std::uint32_t pad_ = 0;
    float remaining_ = 0;
};
}  // namespace jage::framework

JAGE_FP_STRICT_END
