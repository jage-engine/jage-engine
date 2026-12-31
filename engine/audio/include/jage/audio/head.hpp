#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/audio/spatial.hpp"
#include "jage/core/json.hpp"

// The head's pose as a headset or any tracker gives it, and sessions of poses (manual chapter 30, "Head tracking").
namespace jage::audio {

struct HeadPose {
    Quat rotation{};           // from the body's frame, which is the listener's, into the head's: right +x, up +y, forward -z
    Vec3 position{};           // metres from the listener
    bool in_listener = false;  // the listener already carries the pose (a headset's camera): only the beds, which stand around the body, turn
};

// At unit length; none for a rotation without a length or with a value that is not finite.
[[nodiscard]] Quat normalized(Quat q) noexcept;
// The rotation that turns by `second` within the frame `first` turned into.
[[nodiscard]] Quat compose(Quat first, Quat second) noexcept;
// v into the frame q turns into, back out: the inverse of inverse_rotate.
[[nodiscard]] Vec3 rotate(Quat q, Vec3 v) noexcept;
// The listener with a head pose on it.
[[nodiscard]] Listener with_head(const Listener& body, const HeadPose& pose) noexcept;

// A session: poses over time, recorded from a tracker or computed, played back in tests and by `jage audio play --head`.
struct HeadTrack {
    struct Sample { double seconds = 0; Quat rotation{}; Vec3 position{}; };
    std::vector<Sample> samples;  // by time
    [[nodiscard]] double seconds() const noexcept { return samples.empty() ? 0 : samples.back().seconds; }
    // The pose at a time, interpolated between the samples around it; the first and the last one hold outside.
    [[nodiscard]] HeadPose at(double seconds) const noexcept;
    // The document: format "jage-head-track", version 1, samples of [seconds, x, y, z, w, px, py, pz].
    [[nodiscard]] core::json::Value json() const;
    [[nodiscard]] static bool parse(std::string_view text, HeadTrack& out, std::string& error);
};

}  // namespace jage::audio
