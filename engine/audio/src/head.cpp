#include "jage/audio/head.hpp"

#include <algorithm>
#include <cmath>

namespace jage::audio {
namespace {
Quat between(Quat a, Quat b, float t) noexcept {
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0) { b = {-b.x, -b.y, -b.z, -b.w}; d = -d; }
    float wa = 1 - t, wb = t;
    if (d < 0.9995f) {
        const float angle = std::acos(d), s = std::sin(angle);
        wa = std::sin((1 - t) * angle) / s;
        wb = std::sin(t * angle) / s;
    }
    return normalized({a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb});
}
HeadPose pose_of(const HeadTrack::Sample& s) noexcept { return {s.rotation, s.position, false}; }
}  // namespace

Quat normalized(Quat q) noexcept {
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return std::isfinite(n) && n > 1e-6f ? Quat{q.x / n, q.y / n, q.z / n, q.w / n} : Quat{};
}

Quat compose(Quat a, Quat b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

Vec3 rotate(Quat q, Vec3 v) noexcept { return inverse_rotate({-q.x, -q.y, -q.z, q.w}, v); }

Listener with_head(const Listener& body, const HeadPose& pose) noexcept {
    if (pose.in_listener) return body;
    Listener out = body;
    const Vec3 offset = rotate(body.rotation, pose.position);
    out.rotation = compose(body.rotation, pose.rotation);
    out.position = {body.position.x + offset.x, body.position.y + offset.y, body.position.z + offset.z};
    return out;
}

HeadPose HeadTrack::at(double seconds) const noexcept {
    if (samples.empty()) return {};
    const auto next = std::upper_bound(samples.begin(), samples.end(), seconds, [](double t, const Sample& s) { return t < s.seconds; });
    if (next == samples.begin()) return pose_of(samples.front());
    if (next == samples.end()) return pose_of(samples.back());
    const Sample& a = *(next - 1);
    const Sample& b = *next;
    const double span = b.seconds - a.seconds;
    const float t = span > 0 ? static_cast<float>((seconds - a.seconds) / span) : 1.0f;
    const auto mix = [&](float x, float y) { return x + (y - x) * t; };
    return {between(a.rotation, b.rotation, t), {mix(a.position.x, b.position.x), mix(a.position.y, b.position.y), mix(a.position.z, b.position.z)}, false};
}

core::json::Value HeadTrack::json() const {
    using core::json::Value;
    core::json::Array rows;
    for (const Sample& s : samples) {
        core::json::Array row{Value(s.seconds)};
        for (const float v : {s.rotation.x, s.rotation.y, s.rotation.z, s.rotation.w, s.position.x, s.position.y, s.position.z}) row.emplace_back(Value(static_cast<double>(v)));
        rows.emplace_back(Value(std::move(row)));
    }
    return Value(core::json::Object{{"format", Value("jage-head-track")}, {"version", Value(std::int64_t{1})}, {"samples", Value(std::move(rows))}});
}

bool HeadTrack::parse(std::string_view text, HeadTrack& out, std::string& error) {
    using core::json::Type;
    out.samples.clear();
    core::json::Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(text, doc, pe) || doc.type() != Type::Object) { error = "head track: not a JSON object"; return false; }
    const core::json::Value* const format = doc.find("format");
    const core::json::Value* const rows = doc.find("samples");
    if (format == nullptr || format->type() != Type::String || format->as_string() != "jage-head-track") { error = "head track: its format is not jage-head-track"; return false; }
    if (rows == nullptr || rows->type() != Type::Array || rows->as_array().empty()) { error = "head track: no samples"; return false; }
    for (const core::json::Value& row : rows->as_array()) {
        double v[8]{};
        bool ok = row.type() == Type::Array && row.as_array().size() == 8;
        for (std::size_t i = 0; ok && i < 8; ++i) {
            const core::json::Value& n = row.as_array()[i];
            ok = n.is_number() && std::isfinite(n.as_double());
            if (ok) v[i] = n.as_double();
        }
        if (!ok || (!out.samples.empty() && v[0] < out.samples.back().seconds)) {
            error = "head track: sample " + std::to_string(out.samples.size()) + " is not [seconds, x, y, z, w, px, py, pz] in time order";
            out.samples.clear();
            return false;
        }
        const auto f = [&](int i) { return static_cast<float>(v[i]); };
        out.samples.push_back({v[0], normalized({f(1), f(2), f(3), f(4)}), {f(5), f(6), f(7)}});
    }
    return true;
}

}  // namespace jage::audio
