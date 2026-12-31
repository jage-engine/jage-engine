#include "jage/animation/distance.hpp"

#include <algorithm>
#include <cmath>

#include "jage/scene/origin.hpp"

namespace jage::animation {
namespace {
Vec3 flat(Vec3 v) noexcept { return {v.x, 0, v.z}; }
bool finite(Vec3 v) noexcept { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

float marker_time(const Clip& clip, std::string_view mode) {
    const auto last = clip.motion.size() - 1;
    const auto height = [&](std::size_t i) { return figure_frame(clip, i).position.y; };
    std::size_t best = mode == "start" || mode == "landing" ? 0 : last;
    Vec3 first{};
    for (std::size_t i = 1; i <= last; ++i) {
        const Vec3 delta = flat(sub(figure_frame(clip, i).position, figure_frame(clip, i - 1).position));
        if (mode == "landing") {
            if (height(i) < height(best)) best = i;
        } else if (length(delta) > 1e-6f) {
            if (mode == "start") { best = i - 1; break; }
            if (mode == "stop") best = i;
            if (mode == "pivot") {
                if (dot(first, first) == 0) first = delta;
                if (dot(delta, first) < 0) { best = i - 1; break; }
            }
        }
    }
    return clip.duration * (static_cast<float>(best) / static_cast<float>(last));
}
}  // namespace

std::string distance_issue(const Graph& graph, std::size_t layer, const State& state) {
    if (state.distance.empty()) return {};
    if (std::ranges::find(distance_modes, state.distance) == std::end(distance_modes)) return "expected start, stop, pivot or landing";
    const auto motion = static_cast<std::size_t>(state.motion);
    if (layer != 0 || motion >= graph.motions.size() || graph.motions[motion].clip.empty()) return "needs one clip on the base layer";
    if (state.cycle_offset != 0 || !state.cycle_offset_parameter.empty() || !state.time_parameter.empty())
        return "cannot combine distance with a time parameter or cycle offset";
    return {};
}

DistanceCurve distance_curve(const Clip& clip, std::string_view mode, std::string& error) {
    error.clear();
    if (std::ranges::find(distance_modes, mode) == std::end(distance_modes)) error = "expected start, stop, pivot or landing";
    else if (clip.motion.size() < 2 || !std::isfinite(clip.duration) || clip.duration <= 0) error = "missing root motion";
    if (!error.empty()) return {};
    DistanceCurve curve;
    curve.mode = mode;
    bool found = false;
    for (const ClipMarker& marker : clip.markers) if (marker.name == mode) {
        if (found || !std::isfinite(marker.time) || marker.time < 0 || marker.time > clip.duration) {
            error = "expected one marker inside the clip";
            return {};
        }
        found = true;
        curve.marker = marker.time;
    }
    if (!found) curve.marker = marker_time(clip, mode);
    const auto last = clip.motion.size() - 1;
    auto& keys = curve.keys;
    keys.reserve(last + 2);
    keys.push_back({});
    for (std::size_t i = 1; i <= last; ++i) {
        const Vec3 delta = sub(figure_frame(clip, i).position, figure_frame(clip, i - 1).position);
        const float step = mode == "landing" ? std::max(0.0f, -delta.y) : length(flat(delta));
        const float t = clip.duration * (static_cast<float>(i) / static_cast<float>(last));
        const auto prev = keys.back();
        if (!finite(delta) || !std::isfinite(prev.metres + step) || t <= prev.seconds) { error = "invalid motion table"; return {}; }
        if (prev.seconds < curve.marker && curve.marker < t)
            keys.push_back({curve.marker, prev.metres + step * ((curve.marker - prev.seconds) / (t - prev.seconds))});
        keys.push_back({t, prev.metres + step});
    }
    const float origin = std::ranges::lower_bound(keys, curve.marker, {}, &DistanceKey::seconds)->metres;
    for (auto& key : keys) key.metres -= origin;
    if (mode == "landing" && origin <= 1e-6f) error = "landing needs vertical root travel before touchdown";
    else if ((mode != "start" && origin <= 1e-6f) || ((mode == "start" || mode == "pivot") && keys.back().metres <= 1e-6f))
        error = "no root travel on the required side of the marker";
    if (!error.empty()) return {};
    return curve;
}

float DistanceCurve::sample(float metres) const noexcept {
    if (keys.empty() || !std::isfinite(metres)) return 0;
    if (metres == 0) return marker;
    const auto it = metres < 0 ? std::ranges::upper_bound(keys, metres, {}, &DistanceKey::metres)
                               : std::ranges::lower_bound(keys, metres, {}, &DistanceKey::metres);
    if (it == keys.begin()) return it->seconds;
    if (it == keys.end()) return keys.back().seconds;
    const auto& a = *(it - 1);
    const float u = (metres - a.metres) / (it->metres - a.metres);
    return a.seconds + (it->seconds - a.seconds) * u;
}

bool predict_distance(std::string_view mode, const DistanceMatch& input, Vec3 position, Vec3 velocity, DistancePrediction& out,
                      const scene::SceneOrigin* origin) noexcept {
    if (!finite(position) || !finite(velocity) || std::ranges::find(distance_modes, mode) == std::end(distance_modes)) return false;
    const auto to_world_pt = [&](Vec3 p) noexcept -> schema::Vec3d {
        return origin != nullptr ? scene::to_world(*origin, p)
                                 : schema::Vec3d{static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)};
    };
    const auto to_local_pt = [&](const schema::Vec3d& p) noexcept -> Vec3 {
        return origin != nullptr ? scene::to_local(*origin, p)
                                 : Vec3{static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
    };
    const auto finite_d = [](const schema::Vec3d& v) noexcept {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    };
    out = {to_world_pt(position)};
    const Vec3 horizontal = flat(velocity);
    if (input.use_distance) {
        out.metres = input.distance;
    } else if (mode == "start") {
        out.metres = input.start_distance;
    } else if (mode == "stop") {
        if (!(input.braking > 0) || !std::isfinite(input.braking)) return false;
        out.seconds = length(horizontal) / input.braking;
        const Vec3 travel = mul(horizontal, 0.5f * out.seconds);
        out.point = to_world_pt(add(position, travel));
        out.metres = -length(travel);
    } else if (mode == "pivot") {
        const Vec3 turn = flat(input.turn_acceleration);
        if (input.leaving) {
            if (!finite_d(input.point) || !finite_d(input.previous_position)) return false;
            out.leaving = true;
            out.point = input.point;
            out.metres = input.metres + length(flat(sub(position, to_local_pt(input.previous_position))));
        } else {
            const float aa = dot(turn, turn);
            if (!(aa > 1e-10f) || !std::isfinite(aa)) return false;
            const float t = -dot(horizontal, turn) / aa;
            out.leaving = t <= 0;
            out.seconds = std::max(0.0f, t);
            const Vec3 travel = mul(add(horizontal, mul(turn, t * 0.5f)), t);
            out.point = to_world_pt(add(position, travel));
            out.metres = out.leaving ? length(travel) : -length(travel);
        }
    } else {
        if (!(input.gravity > 0) || !std::isfinite(input.gravity) || !std::isfinite(input.ground_height)) return false;
        const float height = std::max(0.0f, input.ground_height);
        const float impact = std::sqrt(velocity.y * velocity.y + 2 * input.gravity * height);
        out.seconds = velocity.y < 0 ? 2 * height / (impact - velocity.y) : (velocity.y + impact) / input.gravity;
        const Vec3 at = add(position, mul(horizontal, out.seconds));
        out.point = to_world_pt({at.x, position.y - height, at.z});
        out.metres = -height;
    }
    return finite_d(out.point) && std::isfinite(out.metres) && std::isfinite(out.seconds);
}

}  // namespace jage::animation
