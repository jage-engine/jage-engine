#pragma once
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/trace/scene.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::trace {

// A place that wants to know how much of the sky it sees: on a surface with its unit normal, or a probe with a normal of zero.
struct Receiver { Vec3 at, normal; };

// How much of an even sky arrives. `open` is the light on the surface's own normal, for a probe the mean over all directions: 1 under a
// free sky. `toward` is the mean of direction times visibility over the mean visibility: where the open part lies, at most 1 long.
struct SkyLight {
    float open = 0;
    std::array<float, 3> toward{};
    float back = 0;  // of a probe: the share of its rays that first meet the back of a solid face, high inside a wall
};

struct SkySettings {
    std::uint32_t rays = 1024;  // a receiver
    double reach = std::numeric_limits<double>::infinity();  // metres; what stands further off shades nothing
    double lift = 0.001;        // metres along the normal to the rays' start
};

// The directions of `rays` rays about +z, shared by all receivers; each turns them by an angle of its own.
class SkyRays {
public:
    explicit SkyRays(std::uint32_t rays);
    [[nodiscard]] std::span<const std::array<double, 2>> turns() const noexcept { return turns_; }  // cosine and sine

private:
    std::vector<std::array<double, 2>> turns_;
};

// One receiver, on this thread. The answer depends on the scene, the receiver and the settings alone.
[[nodiscard]] SkyLight sky_at(const Scene& scene, const Receiver& receiver, const SkySettings& settings, const SkyRays& rays);

// Every receiver into the same place of `out`, on background jobs: returns at once, and `done` reaches zero after the last one.
// The scene and both spans outlive that. No frame thread waits for it: read `done.done()` there.
void trace_sky(const Scene& scene, std::span<const Receiver> receivers, const SkySettings& settings, std::span<SkyLight> out, jobs::Counter& done);

}  // namespace jage::trace

JAGE_FP_STRICT_END
