#include <algorithm>
#include <cmath>

#include "director.hpp"
#include "jage/core/detmath.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::audio {
namespace {
constexpr double kDbPerOctave = 6.020599913279624;
constexpr float kEdgeDb = 6;
}

bool Engine::set_loudness_window(LoudnessWindow settings) noexcept {
    if (!(settings.height_db >= 1 && settings.height_db <= 160 && settings.rise >= 0 && settings.rise <= 60 &&
          settings.fall >= 0 && settings.fall <= 60)) return false;
    Impl& m = *impl_;
    if (!settings.enabled && m.window.settings.enabled) {
        for (Impl::Voice& v : m.pool) {
            v.arrival_db.reset();
            m.place_in_window(v);
        }
        m.window = {};
    }
    m.window.settings = settings;
    return true;
}

LoudnessState Engine::loudness_window() const noexcept { return impl_->window; }

void Engine::Impl::measure_arrival(Voice& v, bool playing) const {
    v.arrival_db.reset();
    if (v.held || v.group == 0 || v.group > groups.size() || (v.parked & (kParkedDistance | kParkedPending | kParkedSilent)) != 0 ||
        !(v.audibility > 0) || !std::isfinite(v.audibility) || v.delay > 0 || (v.at != 0 && v.at > clock())) return;
    if (v.slot >= 0) {
        const auto at = slots[static_cast<std::size_t>(v.slot)].at;
        if (at != 0 && at > clock()) return;
    }
    const auto db = groups[v.group - 1].loudness_db;
    if (!db || !std::isfinite(*db) || v.bus >= buses.size() || (playing ? chain_heard(v.bus) : buses[v.bus].heard) == 0) return;
    float level = *db;
    for (std::int32_t i = static_cast<std::int32_t>(v.bus); i >= 0; ) {
        const BusRec& b = buses[static_cast<std::size_t>(i)];
        if (b.desc.bypass_window) return;
        level += b.snapshot_db + b.zone_db;
        i = b.parent;
    }
    level += static_cast<float>(kDbPerOctave * core::detmath::log2(static_cast<double>(v.audibility)));
    if (std::isfinite(level)) v.arrival_db = level;
}

void Engine::Impl::place_in_window(Voice& v) {
    v.window_gain = 1;
    if (v.arrival_db && window.top_db) {
        const float height = window.settings.height_db;
        const float above = *v.arrival_db - (*window.top_db - height);
        const float wake = (v.parked & kParkedWindow) != 0 ? std::min(1.0f, height * 0.25f) : 0;
        if (above <= wake) {
            if ((v.parked & kParkedWindow) == 0) {
                keep_clock(v);
                release_voice(v, true);
                v.parked = static_cast<std::uint8_t>(v.parked | kParkedWindow);
            }
            v.window_gain = 0;
            ++window.hidden;
            return;
        }
        const float t = std::min(1.0f, above / std::min(kEdgeDb, height));
        // Apply only the extra attenuation. Distance, occlusion and bus gains already reach the mixer.
        const float trim = std::min(0.0f, *groups[v.group - 1].loudness_db - *window.top_db);
        v.window_gain = t * t * (3 - 2 * t) * static_cast<float>(core::detmath::exp2(static_cast<double>(trim) / kDbPerOctave));
    }
    if ((v.parked & kParkedWindow) != 0) {
        v.parked = static_cast<std::uint8_t>(v.parked & ~kParkedWindow);
        v.return_ms = static_cast<std::uint16_t>(std::max(1.0f, window.settings.fall * 1000 + 0.5f));
    }
}

void Engine::Impl::window_start(Voice& v) {
    measure_arrival(v, true);
    if (!v.arrival_db) return;
    if (!window.top_db || (*v.arrival_db > *window.top_db && window.settings.rise == 0)) {
        window.top_db = v.arrival_db;
        // A blast between frames also catches voices queued for the same block.
        window.hidden = 0;
        for (Voice& other : pool) {
            if (!other.active || other.music) continue;
            const float before = other.window_gain;
            if (&other != &v) measure_arrival(other, true);
            place_in_window(other);
            if (other.slot >= 0 && before != other.window_gain) slot_params(other.slot, voice_params(other));
        }
    } else {
        place_in_window(v);
    }
}

void Engine::Impl::tick_window(double dt) {
    std::optional<float> peak;
    for (Voice& v : pool) {
        if (!v.active || v.music) continue;
        measure_arrival(v, false);
        if (v.arrival_db && (!peak || *v.arrival_db > *peak)) peak = v.arrival_db;
    }
    const LoudnessWindow& w = window.settings;
    if (window.top_db) {
        const float goal = peak.value_or(-1000);
        const float seconds = goal > *window.top_db ? w.rise : w.fall;
        if (seconds == 0) window.top_db = peak;
        else {
            const float step = static_cast<float>(std::min(2000.0, dt * static_cast<double>(w.height_db) / static_cast<double>(seconds)));
            *window.top_db += std::clamp(goal - *window.top_db, -step, step);
            if (!peak && *window.top_db <= -160) window.top_db.reset();
        }
    } else window.top_db = peak;
    window.hidden = 0;
    for (Voice& v : pool) if (v.active && !v.music) place_in_window(v);
}
}  // namespace jage::audio
JAGE_FP_STRICT_END
