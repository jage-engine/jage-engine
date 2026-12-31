#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/player/player.hpp"

namespace jage::player {

// The line of a frame of a start that stood (manual 26, "Startup report").
inline std::string stood_frame_line(const StoodFrame& f) {
    std::string s = "frame " + std::to_string(f.frame) + " of the start stood " + std::to_string(f.took_ns / 1'000'000) + " ms";
    if (f.draw_wait_ns >= 1'000'000) s += ", " + std::to_string(f.draw_wait_ns / 1'000'000) + " ms of it until the frame before was recorded";
    if (f.card_wait_ns >= 1'000'000) s += ", " + std::to_string(f.card_wait_ns / 1'000'000) + " ms of it for the graphics card";
    std::string_view before = ", built in it: ";
    for (const auto& [kind, count] : f.built) { s.append(before).append(kind).append("=").append(std::to_string(count)); before = ", "; }
    if (f.made_itself > 0) s += "; programs it made itself: " + std::to_string(f.made_itself);
    if (f.load_waits > 0) s += "; waits for loading: " + std::to_string(f.load_waits);
    return s;
}
// A slow machine makes a frame stand and no run fails on it; a frame that made a program or waited for loading broke the start's rule.
inline core::Severity stood_frame_severity(const StoodFrame& f) { return f.made_itself > 0 || f.load_waits > 0 ? core::Severity::Warning : core::Severity::Info; }
// Keeps the `keep` longest in the frames' order: a full list loses its shortest, never a longer one.
inline void keep_longest(std::vector<StoodFrame>& kept, StoodFrame f, std::size_t keep) {
    kept.push_back(std::move(f));
    if (kept.size() > keep) kept.erase(std::ranges::min_element(kept, {}, &StoodFrame::took_ns));
}

}  // namespace jage::player
