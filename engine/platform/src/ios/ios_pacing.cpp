// The iOS frame pacing's rules on ticks and presentations, tested on every host (manual 04, "A late frame").
#include "ios_pacing.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace jage::platform::ios {

std::uint64_t start_tick(const PaceState& s, const PaceAsk& a) noexcept {
    const std::uint64_t due = s.frame_tick + (a.per > 0 ? a.per : 1);
    if (a.now_tick < due) return due;
    return a.since_tick_ns * 4 <= a.period_ns ? a.now_tick : a.now_tick + 1;
}

bool queued_behind_display(const PaceState& s, std::uint64_t tick) noexcept {
    if (s.shown >= s.handed) return false;
    if (s.shown + 1 < s.handed) return true;
    return s.shown_tick >= tick;
}

std::uint64_t presented_tick(std::uint64_t tick, double tick_s, double period_s, double presented_s) noexcept {
    if (presented_s <= 0.0 || period_s <= 0.0) return 0;
    const double steps = std::round((presented_s - tick_s) / period_s);
    if (steps < 0.0 && static_cast<double>(tick) < -steps) return 0;
    // a display link callback the busy main thread skipped is no tick: a presentation is at most the tick after the newest
    return std::min(static_cast<std::uint64_t>(static_cast<double>(tick) + steps), tick + 1);
}

std::string trace_line(const TraceFrame& f, double origin_s) {
    const auto ms = [&](double s) {
        if (s <= 0.0) return std::string("-");
        char text[32];
        std::snprintf(text, sizeof text, "%.2f", (s - origin_s) * 1000.0);
        return std::string(text);
    };
    std::string line = "pacing " + std::to_string(f.serial) + (f.unpaced ? std::string(" unpaced") : " tick " + std::to_string(f.tick) + " " + ms(f.tick_s) + "/" + ms(f.target_s)) + " start " + ms(f.start_s);
    line += " next " + ms(f.next_s) + "-" + ms(f.got_s) + " out " + (f.out < 0 ? std::string("-") : std::to_string(f.out)) + " commit " + ms(f.commit_s);
    line += " shown " + (f.reported && f.presented_s <= 0.0 ? std::string("dropped") : ms(f.presented_s)) + " handler " + ms(f.handler_s);
    return line;
}

std::string trace_header(std::uint64_t first, std::uint64_t started, std::uint64_t unpaced, bool queue_aware) {
    const std::uint64_t recorded = started - first;
    std::string line = "pacing trace: " + std::to_string(recorded) + " frames recorded";
    if (unpaced != 0) line += " (" + std::to_string(unpaced) + " unpaced: no tick wait)";
    if (recorded == 0) return line + ", " + (queue_aware ? "queue-aware" : "display") + " pacing";
    return line + ", frames " + std::to_string(first) + " to " + std::to_string(started - 1) + ", " + (queue_aware ? "queue-aware" : "display") +
           " pacing, ms after the first frame's tick: tick <index> <timestamp>/<targetTimestamp> or unpaced, start, nextDrawable called-answered, drawables out, present committed, presentedTime, handler ran";
}

std::string_view thermal_state_name(int state) noexcept {
    switch (state) {
        case 0: return "nominal";
        case 1: return "fair";
        case 2: return "serious";
        case 3: return "critical";
        default: return "unknown";
    }
}

std::string thermal_change_line(int from, int to) { return "thermal state: " + std::string(thermal_state_name(from)) + " -> " + std::string(thermal_state_name(to)); }

}  // namespace jage::platform::ios
