#pragma once
#include <cstdint>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core {

// The milliseconds of one frame that work which can wait may take, one budget for all of it (manual 14, "The frame's budget"). Its owner's thread only.
class FrameBudget {
public:
    explicit FrameBudget(double ms) noexcept;
    void begin_frame() noexcept;                    // what ran over goes off the frames after it, eight of them at most
    [[nodiscard]] bool spent() const noexcept;      // ask before each piece of work, and start none when it is
    [[nodiscard]] double left_ms() const noexcept;  // of this frame, 0 when it is spent
    // Around one piece of work: its time counts.
    class Use {
    public:
        explicit Use(FrameBudget& budget) noexcept;
        ~Use();
        Use(const Use&) = delete;
        Use& operator=(const Use&) = delete;

    private:
        FrameBudget& budget_;
        std::int64_t began_;
    };

private:
    std::int64_t frame_ns_, used_ns_ = 0;
};

}  // namespace jage::core

JAGE_FP_STRICT_END
