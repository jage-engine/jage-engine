#pragma once
#include "jage/animation/clip.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/graph.hpp"

namespace jage::scene { struct SceneOrigin; }

JAGE_FP_STRICT_BEGIN

namespace jage::animation {

inline constexpr std::string_view distance_modes[] = {"start", "stop", "pivot", "landing"};
[[nodiscard]] std::string distance_issue(const Graph& graph, std::size_t layer, const State& state);
struct DistanceKey { float seconds = 0, metres = 0; };
struct DistanceCurve {
    std::string mode;
    float marker = 0;
    std::vector<DistanceKey> keys;
    [[nodiscard]] float sample(float metres) const noexcept;
};
// The signed path through a one-shot clip. A named marker overrides the marker inferred from travel.
[[nodiscard]] DistanceCurve distance_curve(const Clip& clip, std::string_view mode, std::string& error);
struct DistancePrediction {
    schema::Vec3d point{};
    float seconds = 0, metres = 0;
    bool leaving = false;
};
// Position and velocity share the capsule's frame; predicted point and previous pivot position use world coordinates.
[[nodiscard]] bool predict_distance(std::string_view mode, const DistanceMatch& input, Vec3 position, Vec3 velocity, DistancePrediction& out,
                                    const scene::SceneOrigin* origin = nullptr) noexcept;

}  // namespace jage::animation

JAGE_FP_STRICT_END
