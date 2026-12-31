#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::player::annotate {

struct ClipFrames;
class ClipRing {
public:
    ClipRing(std::uint32_t seconds, std::uint32_t width);
    void pause(std::int64_t now);
    void resume(std::int64_t now);
    [[nodiscard]] std::int64_t time(std::int64_t now) const;
    void append(std::int64_t stamp, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> jpeg) const;
    void extent(std::int64_t now, std::uint32_t width, std::uint32_t height, float scale);
    [[nodiscard]] bool due(std::int64_t now) const;
    void sampled(std::int64_t now);
    void submit(std::int64_t stamp, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> pixels);
    [[nodiscard]] std::shared_ptr<const ClipFrames> snapshot(std::int64_t now) const;

private:
    struct State;
    std::shared_ptr<State> state_;
    std::int64_t next_ = 0, paused_ = -1, excluded_ = 0;
    void encode(std::int64_t stamp, std::uint32_t width, std::uint32_t height, const std::vector<std::uint8_t>& pixels) const;
};

[[nodiscard]] std::vector<std::uint8_t> clip_movie(const ClipFrames& clip);

}  // namespace jage::player::annotate

JAGE_FP_STRICT_END
