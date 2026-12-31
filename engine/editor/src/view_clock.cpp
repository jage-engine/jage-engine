// The Scene view's clock while editing: its time, and the particles of the drawn world played up to it.
#include "jage/editor/view_clock.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/profiler.hpp"
#include "jage/platform/time.hpp"
#include "jage/sim/sim.hpp"
#include "jage/vfx/vfx.hpp"

namespace jage::editor {
namespace {
constexpr double kStep = 1.0 / 60;
}  // namespace

void ViewClock::set_animate(bool on) noexcept {
    if (on == animate_) return;
    animate_ = on;
    if (!on) set_seconds(0);
    ++revision_;
}

void ViewClock::set_seconds(double seconds) noexcept {
    seconds_ = std::isfinite(seconds) ? std::clamp(seconds, 0.0, kMaxSeconds) : 0.0;
    restart_ = true;
    ++revision_;
}

void ViewClock::advance(double real_seconds) noexcept {
    if (!animate_ || !(real_seconds > 0) || !std::isfinite(real_seconds)) return;
    seconds_ += real_seconds;
    ++revision_;
}

void ViewClock::play(ecs::World& world, double seconds) {
    vfx::System& particles = vfx::system_for(world);
    particles.set_edit_view(true);
    particles.set_gpu(false);  // the GPU form plays one update a frame
    // a set time plays in the steps of a 60 Hz run, so it gives the same particles every time
    for (double left = seconds; left > 1e-9; left -= kStep) particles.update(static_cast<float>(std::min(left, kStep)));
    particles_ = particles.stats().particles + particles.stats().gpu_particles;
}

void ViewClock::prepare(ecs::World& world, bool with_particles) {
    const bool runs = active();
    if (!runs || !with_particles) {
        if (played_world_ == world.id()) vfx::release_presentation(world);
        played_world_ = 0;
        played_ = 0;
        restart_ = runs && (restart_ || !animate_);  // switched on again, a set time plays its particles again
        cpu_ms_ = 0;
        particles_ = 0;
        if (runs) sim::compose_frame(world);
        return;
    }
    JAGE_PROFILE_ZONE("editor.viewport.clock", "editor");
    const std::int64_t start = platform::monotonic_ns();
    sim::compose_frame(world);
    // a set time holds the seconds its effects missed while their files were read
    const bool waits = vfx::effects_wait(world);
    restart_ = restart_ || (waited_ && !waits && !animate_);
    waited_ = waits;
    if (restart_ || played_world_ != world.id()) {
        if (played_world_ == world.id()) vfx::release_presentation(world);
        // a world the view starts to draw while the clock runs begins its particles now, a set time plays the seconds before it
        played_ = restart_ ? std::max(0.0, seconds_ - kParticleSeconds) : seconds_;
        played_world_ = world.id();
        restart_ = false;
    }
    if (seconds_ > played_ && animate_ && seconds_ - played_ <= 0.25) {
        vfx::System& particles = vfx::system_for(world);
        particles.set_edit_view(true);
        particles.update(static_cast<float>(seconds_ - played_));
        particles_ = particles.stats().particles + particles.stats().gpu_particles;
    } else if (seconds_ > played_) {
        play(world, std::min(seconds_ - played_, kParticleSeconds));  // after a long hold no more than a set time plays
    }
    played_ = seconds_;
    cpu_ms_ = static_cast<double>(platform::monotonic_ns() - start) / 1e6;
}

}  // namespace jage::editor
