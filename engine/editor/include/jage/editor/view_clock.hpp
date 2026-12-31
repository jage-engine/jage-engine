#pragma once

#include <cstdint>

#include "jage/ecs/ecs.hpp"

namespace jage::editor {

// The Scene view's time while editing (manual 14, "View clock"): 0 and still unless Animate is on or a command sets it.
class ViewClock {
public:
    static constexpr double kMaxSeconds = 86400;      // the largest time a command sets
    static constexpr double kParticleSeconds = 10;    // how much of a set time the particles play up to it

    void set_animate(bool on) noexcept;               // off: the time is 0 again, the picture of a view that never ran
    void set_seconds(double seconds) noexcept;        // the particles play up to it in the next frame
    void advance(double real_seconds) noexcept;       // while Animate is on

    [[nodiscard]] bool animate() const noexcept { return animate_; }
    [[nodiscard]] double seconds() const noexcept { return seconds_; }
    [[nodiscard]] bool active() const noexcept { return animate_ || seconds_ > 0; }  // the frame has a time of its own
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }
    // What the clock's work on the CPU took in the last frame, particles in it; 0 while it stands.
    [[nodiscard]] double cpu_ms() const noexcept { return cpu_ms_; }
    [[nodiscard]] std::uint32_t particles() const noexcept { return particles_; }

    // Before a frame of `world` draws: plays its particles up to the clock's time, or takes away what an earlier frame played.
    // Without `particles` the view draws none and none are played.
    void prepare(ecs::World& world, bool with_particles = true);

private:
    void play(ecs::World& world, double seconds);

    bool animate_ = false, restart_ = false;
    bool waited_ = false;  // an effect's files were still read when the clock last played
    double seconds_ = 0;
    double played_ = 0;              // the time the particles of the world stand at
    std::uint64_t played_world_ = 0;  // the world that carries them, 0: none
    std::uint64_t revision_ = 0;
    double cpu_ms_ = 0;
    std::uint32_t particles_ = 0;
};

}  // namespace jage::editor
