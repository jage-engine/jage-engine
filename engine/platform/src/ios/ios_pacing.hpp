#pragma once
// When the iOS frame loop starts a frame: display link ticks and the window's presentations; no UIKit header needed (manual 04, "A late frame").
#include <cstdint>
#include <string>
#include <string_view>

namespace jage::platform::ios {

// What the display link and the drawables' presented handlers told the pacer; the platform layer keeps it under the display's lock.
struct PaceState {
    std::uint64_t frame_tick = 0;  // the tick the newest frame started on
    std::uint64_t handed = 0;      // frames that took a drawable of the window's layer
    std::uint64_t shown = 0;       // of those, the frames shown or dropped, in their order
    std::uint64_t shown_tick = 0;  // the tick the newest shown frame went on the screen; 0 for a dropped one
};

// The frame thread's question after a frame: the ticks so far, the time since the newest one, the link's period and the ticks per frame.
struct PaceAsk {
    std::uint64_t now_tick = 0;
    std::int64_t since_tick_ns = 0;
    std::int64_t period_ns = 0;
    std::uint64_t per = 1;
};

// The tick the next frame starts on: `per` ticks after the last start. Past that tick, the frame starts on the newest tick while it is
// less than a quarter period old, else on the next one: a late frame costs one tick and the next frame starts with the display again.
[[nodiscard]] std::uint64_t start_tick(const PaceState& s, const PaceAsk& a) noexcept;

// True while starting a frame on `tick` would put a second frame in the queue behind the display: the frame before the newest handed one
// has not gone on the screen before `tick`. A frame of that queue shows two ticks after its start, for every frame after it.
[[nodiscard]] bool queued_behind_display(const PaceState& s, std::uint64_t tick) noexcept;

// The tick a drawable presented at `presented_s` host seconds went on the screen, from the newest tick's index and timestamp; at most the next tick.
[[nodiscard]] std::uint64_t presented_tick(std::uint64_t tick, double tick_s, double period_s, double presented_s) noexcept;

// One frame of --pacing-trace, times in host seconds (CACurrentMediaTime, a drawable's presentedTime): the display link tick the frame
// started after (its timestamp and targetTimestamp), the start, nextDrawable called and answered, the present committed, the presentation.
struct TraceFrame {
    std::uint64_t serial = 0, tick = 0;
    double tick_s = 0, target_s = 0, start_s = 0, next_s = 0, got_s = 0, commit_s = 0, presented_s = 0, handler_s = 0;
    std::int32_t out = -1;   // drawables taken and not released when nextDrawable was called; -1: no drawable this frame
    bool reported = false;   // the presented handler ran
    bool unpaced = false;    // the frame did not wait for a tick (the loop slept or ran on: inactive, held, a fixed rate)
};

// The frame's console line, milliseconds after `origin_s`: "pacing 12 tick 840 0.00/16.67 start 0.41 next 1.20-1.31 out 2 commit 3.02
// shown 33.33 handler 34.10"; a dropped drawable shows "dropped", an event that did not happen "-".
[[nodiscard]] std::string trace_line(const TraceFrame& f, double origin_s);
// The trace's first line, also when it recorded nothing: "pacing trace: 240 frames recorded (12 unpaced), frames 0 to 239, display pacing, ..."
[[nodiscard]] std::string trace_header(std::uint64_t first, std::uint64_t started, std::uint64_t unpaced, bool queue_aware);

// ProcessInfo's thermal states 0 to 3 by name, and the console line of a change ("thermal state: nominal -> fair").
[[nodiscard]] std::string_view thermal_state_name(int state) noexcept;
[[nodiscard]] std::string thermal_change_line(int from, int to);

}  // namespace jage::platform::ios
