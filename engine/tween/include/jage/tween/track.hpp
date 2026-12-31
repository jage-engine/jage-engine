#pragma once
#include <span>

#include "jage/tween/tween.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::tween {

struct TrackKey {
    std::int64_t time_ns = 0;
    Value value{}, in_slope{}, out_slope{};
    Ease ease = Ease::Linear;
    bool step = false, hermite = false;
};

class KeyTrack {
public:
    [[nodiscard]] bool assign(schema::Kind kind, std::span<const TrackKey> keys);
    [[nodiscard]] schema::Kind kind() const noexcept { return kind_; }
    [[nodiscard]] std::span<const TrackKey> keys() const noexcept { return keys_; }

private:
    schema::Kind kind_ = schema::Kind::F32;
    std::vector<TrackKey> keys_;
};

[[nodiscard]] schema::Quat blend_rotation(schema::Quat a, schema::Quat b, float weight) noexcept;
[[nodiscard]] Value sample(const KeyTrack& track, std::int64_t time_ns) noexcept;

}  // namespace jage::tween
JAGE_FP_STRICT_END
