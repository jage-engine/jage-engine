#pragma once
#include <cstddef>
#include <cstdint>

namespace jage::player {

// A new request during the fade out covers the scene from the weight the last picture showed.
inline double cover_scene_weight(double from, double fraction) noexcept {
    return fraction >= 1.0 ? 0.0 : from * (1.0 - fraction);
}

// The fade's start: the release, on the wall clock the first input poll if later (now until it comes); negative while the game loads.
inline double splash_fade_start(double release, std::int64_t first_input_ns, std::int64_t origin_ns, std::uint32_t fixed_hz, double now) noexcept {
    if (release < 0) return -1;
    if (fixed_hz != 0) return release;
    if (first_input_ns < 0) return now;
    const double input = static_cast<double>(first_input_ns - origin_ns) / 1e9;
    return input > release ? input : release;
}

// A release the game is ready for (the splash's, a held start's, a loading screen's) while UI images or glyphs are on their way (manual 26, "Startup").
enum class UiHold : std::uint8_t {
    Release,         // none pending
    Hold,            // pending: one more frame
    ReleasePending,  // pending at the cap: the release comes with a warning naming them
};

// The wall time a release waits for the UI's images and glyphs, from the first frame it waited; a sanitizer build runs the
// glyph and image work several times slower and scales it, the thread sanitizer twice as far (manual 01, "Sanitizers").
inline constexpr std::uint64_t kUiHoldProductCapMs = 500;
#if defined(__SANITIZE_THREAD__)
#define JAGE_UI_HOLD_THREAD_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define JAGE_UI_HOLD_THREAD_SANITIZER 1
#endif
#endif
#if defined(JAGE_UI_HOLD_THREAD_SANITIZER)
inline constexpr std::uint64_t kUiHoldSanitizerScale = 16;
#elif defined(JAGE_SANITIZED)
inline constexpr std::uint64_t kUiHoldSanitizerScale = 8;
#else
inline constexpr std::uint64_t kUiHoldSanitizerScale = 1;
#endif
inline constexpr std::uint64_t kUiHoldCapMs = kUiHoldProductCapMs * kUiHoldSanitizerScale;

[[nodiscard]] constexpr UiHold ui_hold(bool pending, std::uint64_t waited_ns, std::uint64_t cap_ns = kUiHoldCapMs * 1000000) noexcept {
    if (!pending) return UiHold::Release;
    return waited_ns < cap_ns ? UiHold::Hold : UiHold::ReleasePending;
}

// A cover's time for its light, kUiHoldCapMs in all: what the hidden frames waited of it counts on under the cover.
struct LightTime {
    std::uint64_t used = 0, waited = 0;
    constexpr UiHold hold(bool pending, std::uint64_t since_ns) noexcept {
        waited = used + since_ns;
        return ui_hold(pending, waited);
    }
    constexpr void hand_over() noexcept { used = waited; }
};

// When the next hidden frame begins at the latest, 0 at once: one that built something is followed without a wait, whatever the display's pace.
inline constexpr std::int64_t kHiddenFrameNs = 1'000'000'000LL / 120;
[[nodiscard]] constexpr std::int64_t next_hidden_frame(bool built, std::int64_t frame_start_ns, std::int64_t display_ns) noexcept {
    return built ? 0 : frame_start_ns + (display_ns > kHiddenFrameNs ? display_ns : kHiddenFrameNs);
}

}  // namespace jage::player
