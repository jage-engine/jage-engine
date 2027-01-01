#pragma once
#include "jage/platform/window.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform {

constexpr std::uint64_t kMousePointer = std::uint64_t{1} << 32;
constexpr std::uint32_t kMaxPointers = kMaxTouches * 2 + 1;

struct PointerState {
    std::uint64_t id = 0;
    WindowId window = 0;
    TouchPhase phase = TouchPhase::Stationary;
    float x = 0, y = 0;
    float normalized_x = 0, normalized_y = 0;
    float delta_x = 0, delta_y = 0;
    std::int64_t timestamp_ns = 0;
    float pressure = 1.0f;
    float radius = 0.0f;
    float tilt_x = 0.0f, tilt_y = 0.0f;
    PointerKind pointer_kind = PointerKind::Touch;
    bool eraser = false;
    bool barrel = false;
    bool upper = false;
    float turn = 0.0f;
    bool tap = false;  // primary_pointer only: it lifted in this poll as a tap
};
// A tap: the primary touch lifts within this time of landing and never left this distance, in points, around where it landed.
constexpr std::int64_t kTapNs = 300'000'000;
constexpr float kTapTravel = 12.0f;

[[nodiscard]] std::uint32_t pointer_count(WindowId window) noexcept;
[[nodiscard]] bool pointer_at(WindowId window, std::uint32_t index, std::uint32_t width, std::uint32_t height,
                              float scale, PointerState& out) noexcept;
[[nodiscard]] bool pointer_by_id(WindowId window, std::uint64_t id, std::uint32_t width, std::uint32_t height,
                                 float scale, PointerState& out) noexcept;
// Touch slots 0 to kMaxTouches - 1: a finger takes the lowest free one when it lands and keeps it through the poll it lifts in.
[[nodiscard]] bool pointer_at_slot(WindowId window, std::uint32_t slot, std::uint32_t width, std::uint32_t height,
                                   float scale, PointerState& out) noexcept;
// The primary touch: the finger that landed with none down, through the poll it lifts in; a finger landing in that poll takes over at the next.
[[nodiscard]] bool primary_pointer(WindowId window, std::uint32_t width, std::uint32_t height,
                                   float scale, PointerState& out) noexcept;
// Ordered uncoalesced contact events of the current input frame (direct touch, pen and uncaptured left mouse).
[[nodiscard]] std::uint32_t pointer_event_count(WindowId window) noexcept;
[[nodiscard]] bool pointer_event_at(WindowId window, std::uint32_t index, std::uint32_t width, std::uint32_t height,
                                    float scale, PointerState& out) noexcept;
// The next poll's timestamp; a negative value selects the monotonic clock.
void set_input_timestamp(std::int64_t timestamp_ns) noexcept;
// Counts input frames: one per poll.
[[nodiscard]] std::uint64_t input_frame() noexcept;

}  // namespace jage::platform

JAGE_FP_STRICT_END
