// A window inside the work area of its display (manual 04, "Window placement").
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/core/saturate.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace {

std::int64_t desktop_units(std::uint32_t points, double units) { return core::saturate_cast<std::int64_t>(std::ceil(static_cast<double>(points) * units)); }

// The points of a content with `frame` around it that `area` has room for, at most `wanted` and at least one.
std::uint32_t fit_length(std::uint32_t wanted, std::int64_t frame, std::int64_t area, double units) {
    const std::int64_t room = std::max<std::int64_t>(0, area - frame);
    std::uint32_t points = std::max<std::uint32_t>(1, std::min(wanted, core::saturate_cast<std::uint32_t>(std::floor(static_cast<double>(room) / units))));
    while (points > 1 && desktop_units(points, units) > room) --points;
    return points;
}

std::int32_t fit_edge(std::int32_t at, std::int64_t length, std::int32_t area_at, std::int64_t area) {
    const std::int64_t last = static_cast<std::int64_t>(area_at) + std::max<std::int64_t>(0, area - length);
    return static_cast<std::int32_t>(std::clamp<std::int64_t>(at, area_at, last));
}

std::int64_t shared(std::int64_t a, std::int64_t a_length, std::int64_t b, std::int64_t b_length) { return std::max<std::int64_t>(0, std::min(a + a_length, b + b_length) - std::max(a, b)); }

}  // namespace

WindowPlace fit_window(const WindowPlace& wanted, std::span<const DisplayInfo> displays, bool keep_shape) {
    const double units = wanted.units > 0 ? static_cast<double>(wanted.units) : 1.0;
    const std::int64_t across = std::int64_t{wanted.left} + wanted.right, down = std::int64_t{wanted.top} + wanted.bottom;
    const std::int64_t wide = desktop_units(wanted.width, units) + across, high = desktop_units(wanted.height, units) + down;
    const DisplayInfo* best = nullptr;
    std::int64_t most = -1;
    for (const DisplayInfo& d : displays) {
        if (d.width == 0 || d.height == 0) continue;
        const std::int64_t shown = shared(wanted.x, wide, d.x, d.width) * shared(wanted.y, high, d.y, d.height);
        if (shown > most || (shown == most && d.primary)) { most = shown; best = &d; }
    }
    WindowPlace out = wanted;
    if (best == nullptr) return out;
    out.width = fit_length(wanted.width, across, best->width, units);
    out.height = fit_length(wanted.height, down, best->height, units);
    if (keep_shape && wanted.width != 0 && wanted.height != 0) {
        const std::uint64_t by_width = std::uint64_t{wanted.height} * out.width / wanted.width, by_height = std::uint64_t{wanted.width} * out.height / wanted.height;
        if (by_width <= out.height) out.height = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(by_width));
        else out.width = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(by_height));
    }
    out.x = fit_edge(wanted.x, desktop_units(out.width, units) + across, best->x, best->width);
    out.y = fit_edge(wanted.y, desktop_units(out.height, units) + down, best->y, best->height);
    return out;
}

bool fit_to_work_area(WindowId id, std::uint32_t width, std::uint32_t height, bool keep_shape) {
    WindowPlace now;
    if (window_mode(id) != WindowMode::Windowed || !window_place(id, now)) return true;
    WindowPlace wanted = now;
    if (width != 0 && height != 0) {
        wanted.width = width;
        wanted.height = height;
    }
    const std::vector<DisplayInfo> shown = displays();
    const WindowPlace fitted = fit_window(wanted, shown, keep_shape);
    if (fitted.width != now.width || fitted.height != now.height) set_window_size(id, fitted.width, fitted.height);
    // an unframed window is not placed yet, and a position here would overrule its window manager's
    if (!now.framed) return false;
    if (WindowPlace then; window_place(id, then) && (then.x != fitted.x || then.y != fitted.y)) set_window_position(id, fitted.x, fitted.y);
    return true;
}

}  // namespace jage::platform
