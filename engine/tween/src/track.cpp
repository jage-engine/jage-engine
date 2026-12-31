#include "jage/tween/track.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "internal.hpp"
#include "jage/core/saturate.hpp"

namespace jage::tween {
namespace {
using schema::Kind;

bool float_lanes(Kind kind) noexcept {
    return kind == Kind::F32 || detail::field_components(kind) > 1;
}

double rounded(Kind kind, double x) noexcept {
    switch (kind) {
        case Kind::I8: return core::saturate_cast<std::int8_t>(std::round(x));
        case Kind::I16: return core::saturate_cast<std::int16_t>(std::round(x));
        case Kind::I32: return core::saturate_cast<std::int32_t>(std::round(x));
        case Kind::U8: return core::saturate_cast<std::uint8_t>(std::round(x));
        case Kind::U16: return core::saturate_cast<std::uint16_t>(std::round(x));
        case Kind::U32: return core::saturate_cast<std::uint32_t>(std::round(x));
        default: return x;
    }
}

schema::Quat rotation(const Value& v) noexcept {
    return {static_cast<float>(v.v[0]), static_cast<float>(v.v[1]), static_cast<float>(v.v[2]), static_cast<float>(v.v[3])};
}

template<class T>
T interpolate(const TrackKey& a, const TrackKey& b, int lane, T t, T seconds) noexcept {
    const auto x = static_cast<T>(a.value.v[lane]), y = static_cast<T>(b.value.v[lane]);
    if (!a.hermite) return x + (y - x) * t;
    const T t2 = t * t, t3 = t2 * t;
    const T h00 = 2 * t3 - 3 * t2 + 1, h10 = t3 - 2 * t2 + t, h01 = -2 * t3 + 3 * t2, h11 = t3 - t2;
    return h00 * x + h10 * seconds * static_cast<T>(a.out_slope.v[lane]) +
           h01 * y + h11 * seconds * static_cast<T>(b.in_slope.v[lane]);
}
}  // namespace

bool KeyTrack::assign(Kind kind, std::span<const TrackKey> keys) {
    if (keys.empty() || !detail::field_kind_tweenable(kind)) return false;
    const int lanes = detail::field_components(kind);
    std::vector<TrackKey> prepared;
    prepared.reserve(keys.size());
    for (TrackKey key : keys) {
        if (key.time_ns < 0 || (!prepared.empty() && key.time_ns <= prepared.back().time_ns) ||
            static_cast<std::uint16_t>(key.ease) >= kEaseCount) return false;
        if (key.hermite && (kind == Kind::Quat || kind == Kind::Bool || key.ease != Ease::Linear)) return false;
        for (int i = 0; i < lanes; ++i) {
            for (double x : {key.value.v[i], key.in_slope.v[i], key.out_slope.v[i]}) {
                if (!std::isfinite(x) || (float_lanes(kind) && std::abs(x) > static_cast<double>(std::numeric_limits<float>::max()))) return false;
            }
        }
        for (int i = lanes; i < 4; ++i) key.value.v[i] = 0;
        if (kind == Kind::Quat) {
            double length2 = 0;
            for (double x : key.value.v) length2 += x * x;
            if (!(length2 > 0)) return false;
            const double length = std::sqrt(length2);
            for (double& x : key.value.v) x /= length;
        }
        if (float_lanes(kind)) {
            for (double& x : key.value.v) x = static_cast<double>(static_cast<float>(x));
        }
        if (kind == Kind::Bool) key.value.v[0] = key.value.v[0] >= 0.5 ? 1 : 0;
        prepared.push_back(key);
    }
    kind_ = kind;
    keys_ = std::move(prepared);
    return true;
}

schema::Quat blend_rotation(schema::Quat a, schema::Quat b, float weight) noexcept {
    if (weight <= 0) return a;
    if (weight >= 1) return b;
    return detail::slerp_quat(a, b, weight);
}

Value sample(const KeyTrack& track, std::int64_t time_ns) noexcept {
    const auto keys = track.keys();
    if (keys.empty()) return {};
    const auto right = std::upper_bound(keys.begin(), keys.end(), time_ns,
        [](std::int64_t time, const TrackKey& key) { return time < key.time_ns; });
    const auto& a = right == keys.begin() ? keys.front() : *(right - 1);
    const Kind kind = track.kind();
    if (right == keys.end() || time_ns <= a.time_ns || a.step) {
        Value out = a.value;
        out.v[0] = rounded(kind, out.v[0]);
        return out;
    }
    const auto& b = *right;
    const auto length = static_cast<double>(b.time_ns - a.time_ns);
    const double u = static_cast<double>(time_ns - a.time_ns) / length;
    const double share = a.ease == Ease::Linear ? u : static_cast<double>(evaluate(a.ease, u));
    if (kind == Kind::Bool) return share < 0.5 ? a.value : b.value;
    if (kind == Kind::Quat) {
        const auto q = detail::slerp_quat(rotation(a.value), rotation(b.value), static_cast<float>(share));
        return value(static_cast<double>(q.x), static_cast<double>(q.y), static_cast<double>(q.z), static_cast<double>(q.w));
    }
    const double seconds = length / 1e9;
    if (!float_lanes(kind)) return value(rounded(kind, interpolate(a, b, 0, share, seconds)));
    Value out;
    for (int i = 0; i < detail::field_components(kind); ++i)
        out.v[i] = static_cast<double>(interpolate(a, b, i, static_cast<float>(share), static_cast<float>(seconds)));
    return out;
}

}  // namespace jage::tween
