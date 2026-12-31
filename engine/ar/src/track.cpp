// Route track and stations: the projection onto the track, progress with a backlash, the station rules (manual 40, "Track and stations").
#include "jage/ar/track.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/saturate.hpp"
#include "jage/platform/time.hpp"

namespace jage::ar {
namespace {

double D(float v) { return static_cast<double>(v); }

}  // namespace

Vec3 route_point(const Pose& pose, Vec3 p) noexcept {
    const double qx = -D(pose.rotation.x), qy = -D(pose.rotation.y), qz = -D(pose.rotation.z), qw = D(pose.rotation.w);
    const double vx = D(p.x) - D(pose.position.x), vy = D(p.y) - D(pose.position.y), vz = D(p.z) - D(pose.position.z);
    const double tx = 2 * (qy * vz - qz * vy), ty = 2 * (qz * vx - qx * vz), tz = 2 * (qx * vy - qy * vx);
    return {static_cast<float>(vx + qw * tx + (qy * tz - qz * ty)), static_cast<float>(vy + qw * ty + (qz * tx - qx * tz)), static_cast<float>(vz + qw * tz + (qx * ty - qy * tx))};
}

void RouteProgress::configure(const spline::Curve& track, const ProgressOptions& options, const Pose& place, double step) {
    options_ = options;
    points_.clear();
    s_.clear();
    length_ = track.empty() ? 0 : track.length();
    closed_ = track.closed();
    if (!std::isfinite(length_)) length_ = 0;
    const double qx = D(place.rotation.x), qy = D(place.rotation.y), qz = D(place.rotation.z), qw = D(place.rotation.w);
    // bounded before the conversion: a 1e20 m track takes the cap, never an out-of-range cast
    const double samples = std::clamp(std::ceil(length_ / std::max(0.01, std::isfinite(step) ? step : 0.25)), 1.0, static_cast<double>(1u << 20));
    const std::size_t n = length_ > 0 ? static_cast<std::size_t>(samples) : 0;
    for (std::size_t i = 0; length_ > 0 && i <= n; ++i) {
        const double s = length_ * static_cast<double>(i) / static_cast<double>(n);
        const spline::Vec3d p = track.evaluate(s).position;
        // q p q* plus the place's position
        const double tx = 2 * (qy * p.z - qz * p.y), ty = 2 * (qz * p.x - qx * p.z), tz = 2 * (qx * p.y - qy * p.x);
        const double x = p.x + qw * tx + (qy * tz - qz * ty), y = p.y + qw * ty + (qz * tx - qx * tz), z = p.z + qw * tz + (qx * ty - qy * tx);
        points_.push_back({static_cast<float>(x + D(place.position.x)), static_cast<float>(y + D(place.position.y)), static_cast<float>(z + D(place.position.z))});
        s_.push_back(s);
    }
    reset();
}

void RouteProgress::set_stations(std::span<const StationSpec> stations) {
    std::vector<Station> next;
    for (const StationSpec& spec : stations) {
        Station st;
        st.spec = spec;
        st.start = D(spec.start);
        bool kept = false;
        for (const Station& old : stations_)
            if (old.spec.key == spec.key) {
                kept = true;
                st.phase = old.phase, st.lap = old.lap;
                st.start = D(spec.start) + static_cast<double>(old.lap) * length_;
                if (old.spec.start == spec.start || !known_) continue;
                // a moved start: left first when inside, then armed when it lies ahead of the progress, done when behind
                if (old.phase == Phase::Inside) pending_.push_back({spec.key, StationEventKind::Left, false, old.lap, progress_, last_ns_});
                if (closed_ && length_ > 0) {
                    // a closed track: its next crossing ahead of the progress, on this lap when the start moved ahead of it
                    st.lap = static_cast<std::uint32_t>(std::max(0.0, std::floor((progress_ - D(spec.start)) / length_) + 1));
                    st.start = D(spec.start) + static_cast<double>(st.lap) * length_;
                    st.phase = Phase::Armed;
                } else {
                    st.phase = progress_ < st.start ? Phase::Armed : Phase::Done;
                }
            }
        if (!kept && spec.restore) {
            st.phase = spec.phase, st.lap = spec.lap;
            st.start = D(spec.start) + static_cast<double>(spec.lap) * length_;
        } else if (!kept && known_) {
            // a station new to a running progress: done when its start lies behind, so adding one never fires it in place
            if (closed_ && length_ > 0) st.lap = static_cast<std::uint32_t>(std::max(0.0, std::floor((progress_ - st.start) / length_) + 1)), st.start += static_cast<double>(st.lap) * length_;
            if (progress_ >= st.start) st.phase = Phase::Done;
        }
        next.push_back(st);
    }
    // a station removed while inside is left
    for (const Station& old : stations_)
        if (old.phase == Phase::Inside && std::none_of(stations.begin(), stations.end(), [&](const StationSpec& s) { return s.key == old.spec.key; }))
            pending_.push_back({old.spec.key, StationEventKind::Left, false, old.lap, progress_, last_ns_});
    stations_ = std::move(next);
}

void RouteProgress::reset() {
    known_ = on_track_ = shown_before_ = false;
    hidden_ = true;
    progress_ = offset_ = 0;
    last_shown_ = -1e300;
    shown_ns_ = last_ns_ = 0;
    events_.clear();
    pending_.clear();
    for (Station& st : stations_) st.phase = Phase::Armed, st.lap = 0, st.start = D(st.spec.start);
}

void RouteProgress::resume(double progress) {
    if (!std::isfinite(progress)) return;
    known_ = true;
    hidden_ = true;
    shown_before_ = false;
    progress_ = last_shown_ = progress;
}

bool RouteProgress::station(std::uint64_t key, StationPhase& phase, std::uint32_t& lap) const noexcept {
    for (const Station& st : stations_)
        if (st.spec.key == key) {
            phase = st.phase, lap = st.lap;
            return true;
        }
    return false;
}

std::uint32_t RouteProgress::lap() const noexcept {
    return closed_ && length_ > 0 && progress_ > 0 ? core::saturate_cast<std::uint32_t>(std::floor(progress_ / length_)) : 0;
}

Vec3 RouteProgress::point_at(double s) const noexcept {
    if (points_.empty()) return {};
    if (points_.size() < 2) return points_.front();
    if (closed_ && length_ > 0) s -= std::floor(s / length_) * length_;
    s = std::clamp(s, 0.0, length_);
    const std::size_t up = static_cast<std::size_t>(std::upper_bound(s_.begin(), s_.end(), s) - s_.begin());
    const std::size_t i = std::min(up == 0 ? 0 : up - 1, points_.size() - 2);
    const double span = s_[i + 1] - s_[i], a = span > 0 ? (s - s_[i]) / span : 0;
    const Vec3 p = points_[i], q = points_[i + 1];
    return {static_cast<float>(D(p.x) + a * (D(q.x) - D(p.x))), static_cast<float>(D(p.y) + a * (D(q.y) - D(p.y))), static_cast<float>(D(p.z) + a * (D(q.z) - D(p.z)))};
}

double RouteProgress::project(Vec3 p, double near, double window, double& distance) const noexcept {
    distance = 1e300;
    if (points_.size() < 2) return 0;
    const std::size_t segments = points_.size() - 1;
    const double step = length_ / static_cast<double>(segments);
    std::size_t first = 0, count = segments;
    double base = 0;
    if (window > 0 && step > 0) {
        const long long f = core::saturate_cast<long long>(std::floor((near - window) / step));
        count = std::min<std::size_t>(segments, core::saturate_cast<std::size_t>(std::ceil(2 * window / step)) + 1);
        if (closed_) {
            const long long wraps = core::saturate_cast<long long>(std::floor(static_cast<double>(f) / static_cast<double>(segments)));
            base = static_cast<double>(wraps) * length_;
            first = static_cast<std::size_t>(f - wraps * static_cast<long long>(segments));
        } else {
            first = static_cast<std::size_t>(std::clamp<long long>(f, 0, static_cast<long long>(segments) - 1));
            count = std::min(count, segments - first);
        }
    } else if (closed_ && length_ > 0) {
        base = std::floor(near / length_) * length_;
    }
    // each segment's nearest point; of the local minima along the track within 0.5 m of the nearest, the arc length nearest the progress
    auto nearest = [&](std::size_t k, double& s) {
        std::size_t i = first + k;
        double lap = base;
        if (i >= segments) i -= segments, lap += length_;
        const Vec3 a = points_[i], b = points_[i + 1];
        const double ex = D(b.x) - D(a.x), ey = D(b.y) - D(a.y), ez = D(b.z) - D(a.z);
        const double px = D(p.x) - D(a.x), py = D(p.y) - D(a.y), pz = D(p.z) - D(a.z);
        const double ee = ex * ex + ey * ey + ez * ez;
        const double t = ee > 0 ? std::clamp((px * ex + py * ey + pz * ez) / ee, 0.0, 1.0) : 0;
        const double dx = px - t * ex, dy = py - t * ey, dz = pz - t * ez;
        s = lap + s_[i] + t * (s_[i + 1] - s_[i]);
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    };
    std::vector<double>& d = scratch_d_;
    std::vector<double>& at = scratch_s_;
    d.resize(count), at.resize(count);
    for (std::size_t k = 0; k < count; ++k) {
        d[k] = nearest(k, at[k]);
        distance = std::min(distance, d[k]);
    }
    const bool ring = closed_ && count == segments;
    double best = near, best_d = 1e300;
    for (std::size_t k = 0; k < count; ++k) {
        const double before = k > 0 ? d[k - 1] : ring ? d[count - 1] : 1e300, after = k + 1 < count ? d[k + 1] : ring ? d[0] : 1e300;
        if (d[k] > distance + 0.5 || d[k] > before || d[k] > after) continue;
        double s = at[k];
        if (closed_ && window <= 0 && length_ > 0) s += std::round((near - s) / length_) * length_;
        if (best_d > 1e299 || std::fabs(s - near) < std::fabs(best - near)) best = s, best_d = d[k];
    }
    distance = best_d;
    return best;
}

void RouteProgress::update(bool shown, Vec3 camera, std::int64_t timestamp_ns) {
    const std::int64_t t0 = platform::monotonic_ns();
    events_.clear();
    events_.swap(pending_);
    last_ns_ = timestamp_ns;
    on_track_ = false;
    if (!shown || points_.size() < 2) {
        hidden_ = true;
        update_ns_ += platform::monotonic_ns() - t0, ++updates_;
        return;
    }
    // shown again after a gap in time (the app suspended, no update at all) or with the time going back: a recovery like one after hiding
    const bool gap = shown_before_ && (timestamp_ns < shown_ns_ || static_cast<double>(timestamp_ns - shown_ns_) > D(options_.resume_gap_s) * 1e9);
    double distance = 0;
    const double s = project(camera, progress_, known_ && !hidden_ && !gap ? D(options_.search_m) : 0, distance);
    offset_ = distance;
    if (distance > D(options_.max_offset_m)) {
        hidden_ = true;
        update_ns_ += platform::monotonic_ns() - t0, ++updates_;
        return;
    }
    on_track_ = true;
    const bool late = hidden_ || gap;
    shown_ns_ = timestamp_ns, shown_before_ = true;
    if (!known_) progress_ = closed_ && length_ > 0 ? s - std::floor(s / length_) * length_ : s, known_ = true;
    else if (s > progress_) progress_ = s;
    else if (s < progress_ - D(options_.reverse_m)) progress_ = s + D(options_.reverse_m);
    hidden_ = false;
    const double p = progress_;
    auto emit = [&](const Station& st, StationEventKind kind, bool is_late) { events_.push_back({st.spec.key, kind, is_late, st.lap, p, timestamp_ns}); };
    for (Station& st : stations_) {
        const double end = st.start + std::max(0.0, D(st.spec.length));
        // back before the start by rearm_m: armed again (a closed track's earlier lap first)
        if (closed_ && st.lap > 0 && st.spec.rearm_m > 0 && p < st.start - length_ - D(st.spec.rearm_m)) st.start -= length_, --st.lap, st.phase = Phase::Armed;
        if (st.phase != Phase::Armed && st.spec.rearm_m > 0 && p < st.start - D(st.spec.rearm_m)) {
            if (st.phase == Phase::Inside) emit(st, StationEventKind::Left, false);
            st.phase = Phase::Armed;
        }
        if (st.phase == Phase::Armed && p >= st.start) {
            // a start passed while hidden: entered once on recovery within late_m, else skipped
            const bool passed_hidden = late && last_shown_ < st.start;
            if (passed_hidden && p > st.start + D(st.spec.late_m)) {
                emit(st, StationEventKind::Skipped, true);
                st.phase = Phase::Done;
            } else {
                emit(st, StationEventKind::Entered, passed_hidden);
                st.phase = Phase::Inside;
            }
        }
        // an open track's progress stops at its end: a window reaching it is left there
        if (st.phase == Phase::Inside && ((p >= end && (p > end || st.spec.length <= 0)) || (!closed_ && p >= length_))) {
            emit(st, StationEventKind::Left, false);
            st.phase = Phase::Done;
        }
        if (st.phase == Phase::Done && closed_ && length_ > 0 && p >= end) {
            // the next lap's crossing
            st.start += length_, ++st.lap, st.phase = Phase::Armed;
        }
    }
    last_shown_ = p;
    update_ns_ += platform::monotonic_ns() - t0, ++updates_;
}

}  // namespace jage::ar
