#include "jage/animation/clip.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <map>

#include "jage/assets/model.hpp"
#include "jage/core/bounds.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"

namespace jage::animation {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

float wrap_time(float t, float duration) {
    if (duration <= 0) return 0;
    float r = std::fmod(t, duration);
    if (r < 0) r += duration;
    return r;
}

// Turns about z first, then x, then y (degrees)
Quat euler_zxy(float x, float y, float z) {
    constexpr double kRad = 3.14159265358979323846 / 180.0;
    const Quat qx = qaxis_angle({1, 0, 0}, static_cast<float>(static_cast<double>(x) * kRad)), qy = qaxis_angle({0, 1, 0}, static_cast<float>(static_cast<double>(y) * kRad)), qz = qaxis_angle({0, 0, 1}, static_cast<float>(static_cast<double>(z) * kRad));
    return qnormalize(qmul(qy, qmul(qx, qz)));
}

// --- binary writer -------------------------------------------------------------------------------
struct Out {
    std::vector<std::uint8_t> b;
    void raw(const void* p, std::size_t n) { const auto* c = static_cast<const std::uint8_t*>(p); b.insert(b.end(), c, c + n); }
    void u32(std::uint32_t v) { raw(&v, 4); }
    void f32(float v) { raw(&v, 4); }
    void str(const std::string& s) { u32(static_cast<std::uint32_t>(s.size())); raw(s.data(), s.size()); }
    template <typename T> void vec(const std::vector<T>& v) { u32(static_cast<std::uint32_t>(v.size())); if (!v.empty()) raw(v.data(), v.size() * sizeof(T)); }
};
struct In {
    std::span<const std::uint8_t> b;
    std::size_t p = 0;
    bool ok = true;
    bool fits(std::size_t count, std::size_t stride = 1) {
        ok = ok && core::in_bounds(b.size(), p, count, stride);
        return ok;
    }
    void raw(void* d, std::size_t n) {
        if (!fits(n)) return;
        if (n != 0) std::memcpy(d, b.data() + p, n);
        p += n;
    }
    std::uint32_t u32() { std::uint32_t v = 0; raw(&v, 4); return v; }
    float f32() { float v = 0; raw(&v, 4); return v; }
    std::string str() {
        const std::uint32_t n = u32();
        if (!fits(n)) return {};
        std::string s(reinterpret_cast<const char*>(b.data() + p), n);
        p += n;
        return s;
    }
    template <typename T> void vec(std::vector<T>& v) {
        const std::uint32_t n = u32();
        if (!fits(n, sizeof(T))) return;
        v.resize(n);
        raw(v.data(), std::size_t{n} * sizeof(T));
    }
};

// --- quantisation ---------------------------------------------------------------------------------
constexpr float kInvSqrt2 = 0.70710678118654752f;
void encode_rotation(Quat q, std::uint16_t out[3]) {
    const float c[4] = {q.x, q.y, q.z, q.w};
    int big = 0;
    for (int i = 1; i < 4; ++i) if (std::abs(c[i]) > std::abs(c[big])) big = i;
    const float sign = c[big] < 0 ? -1.0f : 1.0f;
    std::uint64_t bits = static_cast<std::uint64_t>(big);
    int k = 0;
    for (int i = 0; i < 4; ++i) {
        if (i == big) continue;
        const float v = std::clamp(c[i] * sign, -kInvSqrt2, kInvSqrt2);
        const auto q15 = static_cast<std::uint64_t>(jage::core::saturate_cast<long>(std::round((v + kInvSqrt2) / (2 * kInvSqrt2) * 32767.0f)));
        bits |= q15 << (2 + 15 * k++);
    }
    out[0] = static_cast<std::uint16_t>(bits);
    out[1] = static_cast<std::uint16_t>(bits >> 16);
    out[2] = static_cast<std::uint16_t>(bits >> 32);
}
Quat decode_rotation(const std::uint16_t in[3]) {
    const std::uint64_t bits = static_cast<std::uint64_t>(in[0]) | (static_cast<std::uint64_t>(in[1]) << 16) | (static_cast<std::uint64_t>(in[2]) << 32);
    const int big = static_cast<int>(bits & 3u);
    float c[4];
    float sum = 0;
    int k = 0;
    for (int i = 0; i < 4; ++i) {
        if (i == big) continue;
        const float v = static_cast<float>((bits >> (2 + 15 * k++)) & 0x7FFFu) / 32767.0f * (2 * kInvSqrt2) - kInvSqrt2;
        c[i] = v;
        sum += v * v;
    }
    c[big] = std::sqrt(std::max(0.0f, 1.0f - sum));
    return qnormalize(Quat{c[0], c[1], c[2], c[3]});
}

struct Samples {
    std::vector<Vec3> t, s;
    std::vector<Quat> r;
    bool has_t = false, has_r = false, has_s = false;
};

constexpr std::uint32_t kLongestSpan = 1024;  // frames between two keys: each frame more looks at all of them again

// keeps a frame when skipping it would move the interpolation off the samples by more than `tolerance`
template <typename V, typename Err>
std::vector<std::uint32_t> reduce(const std::vector<V>& v, Err&& error_of) {
    std::vector<std::uint32_t> keep;
    if (v.empty()) return keep;
    keep.push_back(0);
    if (v.size() == 1) return keep;
    std::uint32_t last = 0;
    for (std::uint32_t e = 2; e < v.size(); ++e) {
        bool fits = e - last <= kLongestSpan;
        for (std::uint32_t m = last + 1; m < e && fits; ++m) fits = !error_of(v[last], v[e], static_cast<float>(m - last) / static_cast<float>(e - last), v[m]);
        if (!fits) { keep.push_back(e - 1); last = e - 1; }
    }
    keep.push_back(static_cast<std::uint32_t>(v.size() - 1));
    return keep;
}

// keyframe reduction by frame: a key goes while `error(first kept, candidate end, frame between)` holds for no frame between
template <typename Err>
std::vector<std::uint32_t> reduce_frames(std::size_t frames, Err&& error) {
    std::vector<std::uint32_t> keep;
    if (frames == 0) return keep;
    keep.push_back(0);
    if (frames == 1) return keep;
    std::uint32_t last = 0;
    for (std::uint32_t e = 2; e < frames; ++e) {
        bool fits = e - last <= kLongestSpan;
        for (std::uint32_t m = last + 1; m < e && fits; ++m) fits = !error(last, e, m);
        if (!fits) { keep.push_back(e - 1); last = e - 1; }
    }
    keep.push_back(static_cast<std::uint32_t>(frames - 1));
    return keep;
}

inline Vec3 decode_vec(const Track& t, std::size_t k) {
    const std::uint16_t* v = &t.values[k * 3];
    return {t.lo[0] + static_cast<float>(v[0]) / 65535.0f * t.extent[0], t.lo[1] + static_cast<float>(v[1]) / 65535.0f * t.extent[1], t.lo[2] + static_cast<float>(v[2]) / 65535.0f * t.extent[2]};
}

Value key_json(const CurveKey& k) {
    Array a{Value(static_cast<double>(k.time)), Value(static_cast<double>(k.value)), Value(static_cast<double>(k.in_slope)), Value(static_cast<double>(k.out_slope))};
    if (k.step) a.emplace_back(Value(1.0));
    return Value(std::move(a));
}
bool curve_json(const Value* v, Curve& out) {
    out.keys.clear();
    if (v == nullptr) return true;
    if (v->type() != Type::Array) return false;
    for (const Value& k : v->as_array()) {
        if (k.type() != Type::Array || k.as_array().size() < 2) return false;
        const Array& a = k.as_array();
        CurveKey ck;
        ck.time = static_cast<float>(a[0].as_double());
        ck.value = static_cast<float>(a[1].as_double());
        if (a.size() >= 4) { ck.in_slope = static_cast<float>(a[2].as_double()); ck.out_slope = static_cast<float>(a[3].as_double()); }
        ck.step = a.size() >= 5 && a[4].as_double() != 0;
        out.keys.push_back(ck);
    }
    return true;
}
Value curve_out(const Curve& c) { Array a; for (const CurveKey& k : c.keys) a.emplace_back(key_json(k)); return Value(std::move(a)); }

}  // namespace

float Curve::evaluate(float time) const noexcept {
    if (keys.empty()) return 0;
    if (time <= keys.front().time) return keys.front().value;
    if (time >= keys.back().time) return keys.back().value;
    std::size_t lo = 0, hi = keys.size() - 1;
    while (hi - lo > 1) { const std::size_t mid = (lo + hi) / 2; if (keys[mid].time <= time) lo = mid; else hi = mid; }
    const CurveKey& a = keys[lo];
    const CurveKey& b = keys[hi];
    if (a.step) return a.value;
    const float dt = b.time - a.time;
    if (dt <= 0) return b.value;
    if (!std::isfinite(a.out_slope) || !std::isfinite(b.in_slope)) return a.value;  // an infinite slope holds the key's value
    const float t = (time - a.time) / dt, t2 = t * t, t3 = t2 * t;
    const float h00 = 2 * t3 - 3 * t2 + 1, h10 = t3 - 2 * t2 + t, h01 = -2 * t3 + 3 * t2, h11 = t3 - t2;
    return h00 * a.value + h10 * dt * a.out_slope + h01 * b.value + h11 * dt * b.in_slope;
}

namespace {
float source_rate(const assets::ClipData& take) {
    double regular = 0, fastest = 0;
    std::vector<double> gaps;
    for (const auto& channel : take.channels) {
        const auto& times = channel.times;
        if (times.size() < 2) continue;
        // A channel has its own clock. Joining the times of two channels can invent a finer one.
        gaps.clear();
        gaps.reserve(times.size() - 1);
        for (std::size_t i = 1; i < times.size(); ++i) {
            const double gap = static_cast<double>(times[i]) - static_cast<double>(times[i - 1]);
            if (gap > 0 && std::isfinite(gap)) gaps.push_back(gap);
        }
        if (gaps.empty()) continue;
        const auto [low, high] = std::minmax_element(gaps.begin(), gaps.end());
        fastest = std::max(fastest, 1 / *low);
        if (gaps.size() < 2) continue;
        const double noise = static_cast<double>(std::numeric_limits<float>::epsilon() * std::max(std::abs(times.front()), std::abs(times.back())));
        const auto margin = [noise](double gap) { return 0.005 * gap + 2 * noise; };
        if (*high - *low > margin(*low)) std::sort(gaps.begin(), gaps.end());
        bool checked_multiples = false;
        for (std::size_t first = 0, last = 0; first < gaps.size(); first = last) {
            const double tolerance = margin(gaps[first]);
            double sum = 0;
            while (last < gaps.size() && gaps[last] - gaps[first] <= tolerance) sum += gaps[last++];
            // A single stray key can split one interval into two.
            if (last - first < 3 && last - first != gaps.size()) continue;
            const double step = sum / static_cast<double>(last - first);
            if (last - first > gaps.size() / 2) {
                regular = std::max(regular, 1 / step);
                break;
            }
            if (checked_multiples) continue;
            checked_multiples = true;
            std::size_t on_grid = 0;
            for (const double gap : gaps) {
                const double steps = std::round(gap / step);
                if (steps >= 1 && std::abs(gap - steps * step) <= tolerance) ++on_grid;
            }
            if (on_grid > gaps.size() / 2) {
                regular = std::max(regular, 1 / step);
                break;
            }
        }
    }
    double rate = regular > 0 ? regular : fastest;
    const double whole = std::round(rate);
    if (std::abs(whole - rate) <= 0.0002 * whole) rate = whole;
    if (regular == 0) return static_cast<float>(std::clamp(rate, 30.0, 120.0));
    if (rate < 30) rate *= std::ceil(30 / rate);
    if (rate > 120) rate /= std::ceil(rate / 120);
    return static_cast<float>(rate);
}
}  // namespace

const char* sample_rate_source_name(SampleRateSource source) noexcept {
    switch (source) {
    case SampleRateSource::Document: return "document";
    case SampleRateSource::Source: return "source";
    case SampleRateSource::Model: return "model";
    case SampleRateSource::Take: return "take";
    case SampleRateSource::FrameLimit: return "frame_limit";
    }
    return "document";
}

TakeSampling take_sampling(const assets::ClipData& take) {
    TakeSampling result;
    float start = std::numeric_limits<float>::max(), end = std::numeric_limits<float>::lowest();
    for (const auto& ch : take.channels) if (!ch.times.empty()) {
        start = std::min(start, ch.times.front());
        end = std::max(end, ch.times.back());
    }
    if (start <= end) {
        result.start = start;
        result.duration = end - start;
    }
    const auto& settings = take.settings;
    const int fixed = settings.sample_rate.value_or(settings.model_sample_rate);
    if (fixed > 0) {
        result.rate = static_cast<float>(fixed);
        result.source = settings.sample_rate ? SampleRateSource::Take : SampleRateSource::Model;
    } else result.rate = source_rate(take);
    if (result.duration * result.rate > 65534) {
        const double fits = 65534.0 / static_cast<double>(result.duration);
        result.rate = static_cast<float>(fits >= 1 ? std::floor(fits) : fits);
        result.source = SampleRateSource::FrameLimit;
    }
    return result;
}

bool clip_from_model(const assets::Model& model, std::size_t index, ClipSource& out, std::string& error) {
    if (index >= model.clips.size()) { error = "no clip " + std::to_string(index); return false; }
    const assets::ClipData& cd = model.clips[index];
    out = ClipSource{};
    out.name = cd.name;
    const assets::TakeSettings& ts = cd.settings;
    out.settings = ClipSettings{ts.loop, ts.loop_pose, ts.cycle_offset, ts.bake_rotation, ts.bake_height, ts.bake_xz, ts.speed};
    out.warp = ts.warp;
    for (const assets::TakeMarker& m : ts.markers) out.markers.push_back(ClipMarker{m.time, m.name});
    const auto sampling = take_sampling(cd);
    const float start = sampling.start;
    out.duration = sampling.duration;
    if (sampling.rate != 30) out.time_precision = std::numeric_limits<float>::epsilon() * std::max(std::abs(start), std::abs(start + out.duration));
    out.sample_rate = sampling.rate;
    out.sample_rate_source = sampling.source;
    if (sampling.source == SampleRateSource::FrameLimit)
        core::emit(core::Severity::Warning, "animation", cd.name + ": reduced sample rate to " + std::to_string(sampling.rate) + " to keep the end within 65535 frames");
    const std::vector<char> way = assets::take_way_channels(model, cd);
    std::map<int, std::size_t> by_node;
    std::map<std::string_view, const assets::AnimationChannel*> shapes;
    for (const assets::AnimationChannel& ch : cd.channels) {
        if (ch.node < 0 || static_cast<std::size_t>(ch.node) >= model.nodes.size()) continue;
        using Path = assets::AnimationChannel::Path;
        const int comps = ch.path == Path::Weights ? 1 : ch.path == Path::Rotation ? 4 : 3;
        Curve* curves = nullptr;
        if (ch.path == Path::Weights) {
            if (ch.shape.empty()) continue;
            const auto [it, first] = shapes.emplace(ch.shape, &ch);
            if (!first) {
                const auto& prior = *it->second;
                if (prior.interpolation != ch.interpolation || prior.times != ch.times || prior.values != ch.values)
                    core::emit(core::Severity::Warning, "animation", cd.name + ": conflicting curves for " + ch.shape + ", using the first mesh's curve");
                continue;
            }
            out.properties.push_back({":BlendShapes." + ch.shape, {}});
            curves = &out.properties.back().curve;
        } else {
            auto [it, fresh] = by_node.emplace(ch.node, out.bones.size());
            if (fresh) { out.bones.emplace_back(); out.bones.back().bone = model.nodes[static_cast<std::size_t>(ch.node)].name; }
            BoneCurves& bc = out.bones[it->second];
            if (ch.path == Path::Rotation) { curves = bc.r; bc.has_r = true; }
            else if (ch.path == Path::Scale) { curves = bc.s; bc.has_s = true; }
            else { curves = bc.t; bc.has_t = true; bc.aside = way[static_cast<std::size_t>(&ch - cd.channels.data())] == 0 && ch.node != cd.decision.root; }
        }
        const bool cubic = ch.interpolation == assets::AnimationChannel::Interpolation::CubicSpline;
        const std::size_t stride = static_cast<std::size_t>(comps) * (cubic ? 3 : 1);
        const std::size_t n = std::min(ch.times.size(), ch.values.size() / stride);
        for (int c = 0; c < comps; ++c) {
            Curve& cv = curves[c];
            cv.keys.clear();
            for (std::size_t k = 0; k < n; ++k) {
                CurveKey key;
                key.time = ch.times[k] - start;
                const std::size_t base = k * stride;
                key.value = ch.values[base + (cubic ? static_cast<std::size_t>(comps) : 0) + static_cast<std::size_t>(c)];
                if (cubic) { key.in_slope = ch.values[base + static_cast<std::size_t>(c)]; key.out_slope = ch.values[base + 2 * static_cast<std::size_t>(comps) + static_cast<std::size_t>(c)]; }
                key.step = ch.interpolation == assets::AnimationChannel::Interpolation::Step;
                cv.keys.push_back(key);
            }
            if (!cubic) for (std::size_t k = 0; k + 1 < cv.keys.size(); ++k) {
                const float dt = cv.keys[k + 1].time - cv.keys[k].time;
                const float slope = dt > 0 ? (cv.keys[k + 1].value - cv.keys[k].value) / dt : 0;
                cv.keys[k].out_slope = slope;
                cv.keys[k + 1].in_slope = slope;
            }
        }
    }
    return true;
}

bool clip_from_json(const Value& v, ClipSource& out, std::string& error) {
    if (v.type() != Type::Object || v.find("format") == nullptr || v.find("format")->as_string() != "jage-clip") { error = "not a jage-clip document"; return false; }
    if (core::newer_format(v, "jage-clip", error)) return false;
    out = ClipSource{};
    auto num = [&](const Value* x, float d) { return x != nullptr && x->is_number() ? static_cast<float>(x->as_double()) : d; };
    auto flag = [&](const Value* x, bool d) { return x != nullptr && x->type() == Type::Bool ? x->as_bool() : d; };
    auto text = [&](const Value* x) { return x != nullptr && x->type() == Type::String ? x->as_string() : std::string(); };
    out.name = text(v.find("name"));
    out.duration = num(v.find("duration"), 0);
    out.sample_rate = std::clamp(num(v.find("sample_rate"), 30), 1.0f, 240.0f);
    out.root_bone = text(v.find("root_bone"));
    if (const Value* s = v.find("settings"); s != nullptr && s->type() == Type::Object) {
        out.settings.loop = flag(s->find("loop"), false);
        out.settings.loop_pose = flag(s->find("loop_pose"), false);
        out.settings.cycle_offset = num(s->find("cycle_offset"), 0);
        out.settings.bake_rotation = flag(s->find("bake_rotation"), false);
        out.settings.bake_height = flag(s->find("bake_height"), false);
        out.settings.bake_xz = flag(s->find("bake_xz"), false);
        out.settings.speed = num(s->find("speed"), 1);
    }
    if (const Value* bs = v.find("bones"); bs != nullptr && bs->type() == Type::Array) for (const Value& b : bs->as_array()) {
        BoneCurves bc;
        bc.bone = text(b.find("bone"));
        bc.euler = flag(b.find("euler"), false);
        bc.error = std::clamp(num(b.find("error"), 0), 0.0f, 1.0f);
        bc.aside = flag(b.find("aside"), false);
        auto read = [&](const char* key, Curve* c, int n, bool& has) {
            const Value* arr = b.find(key);
            if (arr == nullptr || arr->type() != Type::Array) return true;
            has = true;
            for (int i = 0; i < n && static_cast<std::size_t>(i) < arr->as_array().size(); ++i) if (!curve_json(&arr->as_array()[static_cast<std::size_t>(i)], c[i])) return false;
            return true;
        };
        if (!read("t", bc.t, 3, bc.has_t) || !read("r", bc.r, 4, bc.has_r) || !read("s", bc.s, 3, bc.has_s)) { error = "bone " + bc.bone + ": malformed keys"; return false; }
        out.bones.push_back(std::move(bc));
    }
    if (const Value* ps = v.find("properties"); ps != nullptr && ps->type() == Type::Array) for (const Value& p : ps->as_array()) {
        PropertyCurve pc;
        pc.path = text(p.find("path"));
        if (!curve_json(p.find("keys"), pc.curve)) { error = "property " + pc.path + ": malformed keys"; return false; }
        out.properties.push_back(std::move(pc));
    }
    if (const Value* es = v.find("events"); es != nullptr && es->type() == Type::Array) for (const Value& e : es->as_array()) {
        ClipEvent ev;
        ev.time = num(e.find("time"), 0);
        ev.name = text(e.find("name"));
        ev.float_value = num(e.find("float"), 0);
        ev.int_value = static_cast<std::int32_t>(num(e.find("int"), 0));
        ev.string_value = text(e.find("string"));
        out.events.push_back(std::move(ev));
    }
    if (const Value* ms = v.find("markers"); ms != nullptr && ms->type() == Type::Array) for (const Value& m : ms->as_array()) out.markers.push_back(ClipMarker{num(m.find("time"), 0), text(m.find("name"))});
    if (const Value* ws = v.find("warp"); ws != nullptr && !assets::warp_windows_from_json(*ws, out.warp, error)) return false;
    std::stable_sort(out.events.begin(), out.events.end(), [](const ClipEvent& a, const ClipEvent& b) { return a.time < b.time; });
    if (out.duration <= 0) for (const BoneCurves& b : out.bones) for (const Curve* c : {&b.t[0], &b.t[1], &b.t[2], &b.r[0], &b.r[1], &b.r[2], &b.r[3], &b.s[0], &b.s[1], &b.s[2]}) if (!c->keys.empty()) out.duration = std::max(out.duration, c->keys.back().time);
    return true;
}

Value clip_to_json(const ClipSource& c) {
    Object o;
    o.emplace_back("format", Value("jage-clip"));
    o.emplace_back("version", Value(1));
    o.emplace_back("name", Value(c.name));
    o.emplace_back("duration", Value(static_cast<double>(c.duration)));
    o.emplace_back("sample_rate", Value(static_cast<double>(c.sample_rate)));
    if (!c.root_bone.empty()) o.emplace_back("root_bone", Value(c.root_bone));
    Object s;
    s.emplace_back("loop", Value(c.settings.loop));
    s.emplace_back("loop_pose", Value(c.settings.loop_pose));
    s.emplace_back("cycle_offset", Value(static_cast<double>(c.settings.cycle_offset)));
    s.emplace_back("bake_rotation", Value(c.settings.bake_rotation));
    s.emplace_back("bake_height", Value(c.settings.bake_height));
    s.emplace_back("bake_xz", Value(c.settings.bake_xz));
    s.emplace_back("speed", Value(static_cast<double>(c.settings.speed)));
    o.emplace_back("settings", Value(std::move(s)));
    Array bones;
    for (const BoneCurves& b : c.bones) {
        Object bo;
        bo.emplace_back("bone", Value(b.bone));
        if (b.euler) bo.emplace_back("euler", Value(true));
        if (b.error > 0) bo.emplace_back("error", Value(static_cast<double>(b.error)));
        if (b.aside) bo.emplace_back("aside", Value(true));
        auto put = [&](const char* key, const Curve* cs, int n, bool has) { if (!has) return; Array a; for (int i = 0; i < n; ++i) a.emplace_back(curve_out(cs[i])); bo.emplace_back(key, Value(std::move(a))); };
        put("t", b.t, 3, b.has_t);
        put("r", b.r, b.euler ? 3 : 4, b.has_r);
        put("s", b.s, 3, b.has_s);
        bones.emplace_back(std::move(bo));
    }
    o.emplace_back("bones", Value(std::move(bones)));
    if (!c.properties.empty()) {
        Array ps;
        for (const PropertyCurve& p : c.properties) { Object po; po.emplace_back("path", Value(p.path)); po.emplace_back("keys", curve_out(p.curve)); ps.emplace_back(std::move(po)); }
        o.emplace_back("properties", Value(std::move(ps)));
    }
    if (!c.events.empty()) {
        Array es;
        for (const ClipEvent& e : c.events) {
            Object eo;
            eo.emplace_back("time", Value(static_cast<double>(e.time)));
            eo.emplace_back("name", Value(e.name));
            if (e.float_value != 0) eo.emplace_back("float", Value(static_cast<double>(e.float_value)));
            if (e.int_value != 0) eo.emplace_back("int", Value(static_cast<std::int64_t>(e.int_value)));
            if (!e.string_value.empty()) eo.emplace_back("string", Value(e.string_value));
            es.emplace_back(std::move(eo));
        }
        o.emplace_back("events", Value(std::move(es)));
    }
    if (!c.markers.empty()) {
        Array ms;
        for (const ClipMarker& m : c.markers) { Object mo; mo.emplace_back("time", Value(static_cast<double>(m.time))); mo.emplace_back("name", Value(m.name)); ms.emplace_back(std::move(mo)); }
        o.emplace_back("markers", Value(std::move(ms)));
    }
    if (!c.warp.empty()) o.emplace_back("warp", assets::warp_windows_to_json(c.warp));
    return Value(std::move(o));
}

std::uint32_t Clip::kept_keys() const noexcept { std::uint32_t n = 0; for (const Track& t : tracks) n += static_cast<std::uint32_t>(t.frames.size()); return n; }
std::size_t Clip::bytes() const noexcept { std::size_t n = 0; for (const Track& t : tracks) n += t.frames.size() * 2 + t.values.size() * 2 + 24; return n; }

// Quaternion keys on one hemisphere: q and -q are one rotation, but curves between them pass through no rotation at all
void continuous(BoneCurves& bc) {
    if (!bc.has_r || bc.euler) return;
    const std::size_t n = bc.r[0].keys.size();
    for (int c = 1; c < 4; ++c) {
        if (bc.r[c].keys.size() != n) return;
        for (std::size_t k = 0; k < n; ++k) if (bc.r[c].keys[k].time != bc.r[0].keys[k].time) return;
    }
    for (std::size_t k = 1; k < n; ++k) {
        float d = 0;
        for (int c = 0; c < 4; ++c) d += bc.r[c].keys[k].value * bc.r[c].keys[k - 1].value;
        if (d >= 0) continue;
        for (int c = 0; c < 4; ++c) { CurveKey& key = bc.r[c].keys[k]; key.value = -key.value; key.in_slope = -key.in_slope; key.out_slope = -key.out_slope; }
    }
}

Clip compress(const ClipSource& src, const Compression& settings, const Skeleton* skeleton) {
    JAGE_PROFILE_ZONE("clip-compress", "animation");
    Clip c;
    c.name = src.name;
    c.duration = std::max(0.0f, src.duration);
    c.sample_rate = src.sample_rate > 0 ? src.sample_rate : 30.0f;
    c.sample_rate_source = src.sample_rate_source;
    const float tolerance = std::clamp(src.time_precision * c.sample_rate, 1e-4f, 0.25f);
    c.frames = 1 + std::min<std::uint32_t>(65534, core::saturate_cast<std::uint32_t>(std::ceil(c.duration * c.sample_rate - tolerance)));
    c.events = src.events;
    c.markers = src.markers;
    c.warp = src.warp;
    c.settings = src.settings;
    const float step = c.frames > 1 ? c.duration / static_cast<float>(c.frames - 1) : 0.0f;
    auto at = [&](std::uint32_t f) { return f + 1 == c.frames ? c.duration : static_cast<float>(f) * step; };
    std::vector<float> reach;
    if (skeleton != nullptr) reach = skeleton->reach();
    // the root motion bone: the named one, else the first clip bone that is a root of the skeleton (or the first clip bone)
    c.root_bone = src.root_bone;
    if (c.root_bone.empty() && !src.bones.empty()) {
        const auto way = std::find_if(src.bones.begin(), src.bones.end(), [](const BoneCurves& b) { return b.has_t && !b.aside; });
        c.root_bone = (way != src.bones.end() ? *way : src.bones.front()).bone;
        if (skeleton != nullptr) {
            std::vector<std::string> names;
            for (const BoneCurves& b : src.bones) names.push_back(b.bone);
            const std::vector<int> bound = bind_names(*skeleton, names);
            int best = 1 << 30;
            for (std::size_t i = 0; i < bound.size(); ++i) {
                if (bound[i] < 0) continue;
                int depth = src.bones[i].aside ? 1 << 20 : 0;
                for (int p = skeleton->parents[static_cast<std::size_t>(bound[i])]; p >= 0; p = skeleton->parents[static_cast<std::size_t>(p)]) ++depth;
                if (depth < best && src.bones[i].has_t) { best = depth; c.root_bone = src.bones[i].bone; }
            }
        }
    }
    std::vector<int> skeleton_bone;
    if (skeleton != nullptr) { std::vector<std::string> names; for (const BoneCurves& b : src.bones) names.push_back(b.bone); skeleton_bone = bind_names(*skeleton, names); }
    // every bone's samples at the clip's frames
    std::vector<Samples> all(src.bones.size());
    for (std::size_t bi = 0; bi < src.bones.size(); ++bi) {
        BoneCurves bc = src.bones[bi];
        continuous(bc);
        Samples& s = all[bi];
        s.has_t = bc.has_t; s.has_r = bc.has_r; s.has_s = bc.has_s;
        for (std::uint32_t f = 0; f < c.frames; ++f) {
            const float t = at(f);
            if (s.has_t) s.t.push_back({bc.t[0].evaluate(t), bc.t[1].evaluate(t), bc.t[2].evaluate(t)});
            if (s.has_s) s.s.push_back({bc.s[0].keys.empty() ? 1.0f : bc.s[0].evaluate(t), bc.s[1].keys.empty() ? 1.0f : bc.s[1].evaluate(t), bc.s[2].keys.empty() ? 1.0f : bc.s[2].evaluate(t)});
            if (s.has_r) {
                Quat q = bc.euler ? euler_zxy(bc.r[0].evaluate(t), bc.r[1].evaluate(t), bc.r[2].evaluate(t)) : qnormalize(Quat{bc.r[0].evaluate(t), bc.r[1].evaluate(t), bc.r[2].evaluate(t), bc.r[3].keys.empty() ? 1.0f : bc.r[3].evaluate(t)});
                if (!s.r.empty() && qdot(s.r.back(), q) < 0) q = Quat{-q.x, -q.y, -q.z, -q.w};
                s.r.push_back(q);
            }
        }
        // loop pose: the end drifts onto the start over the clip
        if (c.settings.loop_pose && c.frames > 2) {
            const float n = static_cast<float>(c.frames - 1);
            if (s.has_t) { const Vec3 d = sub(s.t.front(), s.t.back()); for (std::uint32_t f = 0; f < c.frames; ++f) s.t[f] = add(s.t[f], mul(d, static_cast<float>(f) / n)); }
            if (s.has_r) { const Quat d = qmul(s.r.front(), qconj(s.r.back())); for (std::uint32_t f = 0; f < c.frames; ++f) s.r[f] = qnormalize(qmul(qnlerp(Quat{}, d, static_cast<float>(f) / n), s.r[f])); }
        }
        if (bc.bone == c.root_bone && s.has_t) {
            // the turn since the start: the pose keeps the rotation the root starts in, and the body faces ahead in it
            c.motion.resize(c.frames);
            for (std::uint32_t f = 0; f < c.frames; ++f) { c.motion[f].position = s.t[f]; c.motion[f].yaw = s.has_r ? qyaw(qmul(s.r[f], qconj(s.r[0]))) : Quat{}; }
        }
        c.bones.push_back(bc.bone);
    }
    const std::size_t frames = c.frames;
    // a track's value at a frame as the sampler reads it: the kept keys dequantised, linear between them
    auto kept_before = [](const Track& tr, std::uint32_t f) {
        const auto after = std::upper_bound(tr.frames.begin(), tr.frames.end(), f);
        return static_cast<std::size_t>(std::max<std::ptrdiff_t>(1, after - tr.frames.begin()) - 1);
    };
    auto vec_track_at = [kept_before](const Track& tr, std::uint32_t f) {
        const std::size_t k = kept_before(tr, f);
        const Vec3 a = decode_vec(tr, k);
        if (k + 1 >= tr.frames.size() || tr.frames[k] >= f) return a;
        const float u = static_cast<float>(f - tr.frames[k]) / static_cast<float>(tr.frames[k + 1] - tr.frames[k]);
        return lerp(a, decode_vec(tr, k + 1), u);
    };
    auto rot_track_at = [kept_before](const Track& tr, std::uint32_t f) {
        const std::size_t k = kept_before(tr, f);
        const Quat a = decode_rotation(&tr.values[k * 3]);
        if (k + 1 >= tr.frames.size() || tr.frames[k] >= f) return a;
        const float u = static_cast<float>(f - tr.frames[k]) / static_cast<float>(tr.frames[k + 1] - tr.frames[k]);
        return qnlerp(a, decode_rotation(&tr.values[(k + 1) * 3]), u);
    };
    auto quant_rot = [](const Quat& q) { std::uint16_t b[3]; encode_rotation(q, b); return decode_rotation(b); };
    // a vector track from its kept frames: range, 16-bit values over it
    auto vec_track = [&](std::uint16_t bone, std::uint8_t kind, const std::vector<Vec3>& v, const std::vector<std::uint32_t>& keep) {
        Track tr;
        tr.bone = bone; tr.kind = kind;
        Vec3 lo = v[0], hi = v[0];
        for (const Vec3& x : v) { lo = {std::min(lo.x, x.x), std::min(lo.y, x.y), std::min(lo.z, x.z)}; hi = {std::max(hi.x, x.x), std::max(hi.y, x.y), std::max(hi.z, x.z)}; }
        tr.lo[0] = lo.x; tr.lo[1] = lo.y; tr.lo[2] = lo.z;
        tr.extent[0] = hi.x - lo.x; tr.extent[1] = hi.y - lo.y; tr.extent[2] = hi.z - lo.z;
        for (const std::uint32_t f : keep) {
            tr.frames.push_back(static_cast<std::uint16_t>(f));
            const float x[3] = {v[f].x, v[f].y, v[f].z};
            for (int k = 0; k < 3; ++k) tr.values.push_back(tr.extent[k] > 0 ? static_cast<std::uint16_t>(jage::core::saturate_cast<long>(std::round((x[k] - tr.lo[k]) / tr.extent[k] * 65535.0f))) : 0);
        }
        return tr;
    };
    auto rot_track = [&](std::uint16_t bone, const std::vector<Quat>& v, const std::vector<std::uint32_t>& keep) {
        Track tr;
        tr.bone = bone; tr.kind = 1;
        for (const std::uint32_t f : keep) { tr.frames.push_back(static_cast<std::uint16_t>(f)); std::uint16_t q[3]; encode_rotation(v[f], q); tr.values.insert(tr.values.end(), q, q + 3); }
        return tr;
    };
    // the half quantisation step of a vector track over its range: what every kept value may be off by
    auto quant_step = [](const std::vector<Vec3>& v) {
        Vec3 lo = v[0], hi = v[0];
        for (const Vec3& x : v) { lo = {std::min(lo.x, x.x), std::min(lo.y, x.y), std::min(lo.z, x.z)}; hi = {std::max(hi.x, x.x), std::max(hi.y, x.y), std::max(hi.z, x.z)}; }
        return length(sub(hi, lo)) / 65535.0f * 0.5f;
    };
    auto keep_or_constant = [&](const auto& off_between, const auto& off_from_first) {
        for (std::uint32_t f = 1; f < frames; ++f) if (off_from_first(f)) return reduce_frames(frames, off_between);
        return std::vector<std::uint32_t>{0};
    };
    std::vector<char> emitted(src.bones.size(), 0);
    if (skeleton != nullptr && !src.bones.empty()) {
        // All source poses must be ready before a parent can measure its children's motion.
        const std::size_t n = skeleton->size();
        std::vector<std::vector<std::size_t>> children(n);
        for (std::size_t i = 0; i < n; ++i) {
            const int parent = skeleton->parents[i];
            if (parent >= 0) children[static_cast<std::size_t>(parent)].push_back(i);
        }
        std::vector<int> clip_of_bone(n, -1);
        for (std::size_t bi = 0; bi < skeleton_bone.size(); ++bi) if (skeleton_bone[bi] >= 0 && clip_of_bone[static_cast<std::size_t>(skeleton_bone[bi])] < 0) clip_of_bone[static_cast<std::size_t>(skeleton_bone[bi])] = static_cast<int>(bi);
        std::vector<std::vector<Bone>> source(n), kept(n);
        for (std::size_t k = 0; k < n; ++k) {
            const int p = skeleton->parents[k], bi = clip_of_bone[k];
            source[k].resize(frames);
            for (std::uint32_t f = 0; f < frames; ++f) {
                Bone local = skeleton->rest[k];
                if (bi >= 0) { const Samples& s = all[static_cast<std::size_t>(bi)]; if (s.has_t) local.t = s.t[f]; if (s.has_r) local.r = s.r[f]; if (s.has_s) local.s = s.s[f]; }
                source[k][f] = p >= 0 ? compose(source[static_cast<std::size_t>(p)][f], local) : local;
            }
        }
        std::vector<std::size_t> descendants;
        std::vector<Vec3> places;
        std::vector<float> lever;
        for (std::size_t k = 0; k < n; ++k) {
            const int p = skeleton->parents[k], bi = clip_of_bone[k];
            const auto parent_kept = [&](std::uint32_t f) { return p >= 0 ? kept[static_cast<std::size_t>(p)][f] : Bone{}; };
            Track t_track, r_track, s_track;
            bool has_t = false, has_r = false, has_s = false;
            if (bi >= 0) {
                const Samples& s = all[static_cast<std::size_t>(bi)];
                const auto bone_index = static_cast<std::uint16_t>(bi);
                const float own = src.bones[static_cast<std::size_t>(bi)].error;
                const float position_error = own > 0 ? std::min(own, settings.position_error) : settings.position_error;
                if (s.has_t) {
                    // the bone's origin in model space
                    const float tol = std::max(0.0f, (own > 0 ? std::min(own, settings.translation_error) : settings.translation_error) - quant_step(s.t));
                    std::vector<std::uint32_t> keep = keep_or_constant([&](std::uint32_t a, std::uint32_t e, std::uint32_t m) {
                        const float u = static_cast<float>(m - a) / static_cast<float>(e - a);
                        return length(sub(compose(parent_kept(m), Bone{lerp(s.t[a], s.t[e], u), {}, {1, 1, 1}}).t, source[k][m].t)) > tol;
                    }, [&](std::uint32_t f) { return length(sub(compose(parent_kept(f), Bone{s.t[0], {}, {1, 1, 1}}).t, source[k][f].t)) > tol; });
                    t_track = vec_track(bone_index, 0, s.t, keep);
                    has_t = true;
                }
                if (s.has_s) {
                    const float tol = std::max(0.0f, settings.scale_error - quant_step(s.s));
                    std::vector<std::uint32_t> keep = keep_or_constant([&](std::uint32_t a, std::uint32_t e, std::uint32_t m) { return length(sub(lerp(s.s[a], s.s[e], static_cast<float>(m - a) / static_cast<float>(e - a)), s.s[m])) > tol; }, [&](std::uint32_t f) { return length(sub(s.s[f], s.s[0])) > tol; });
                    s_track = vec_track(bone_index, 2, s.s, keep);
                    has_s = true;
                }
                if (s.has_r) {
                    descendants = children[k];
                    for (std::size_t i = 0; i < descendants.size(); ++i) {
                        const auto& next = children[descendants[i]];
                        descendants.insert(descendants.end(), next.begin(), next.end());
                    }
                    places.clear();
                    lever.assign(frames, 0.0f);
                    for (std::uint32_t f = 0; f < frames; ++f) {
                        const Bone back = inverse(source[k][f]);
                        for (const std::size_t d : descendants) {
                            const Vec3 delta = sub(source[d][f].t, source[k][f].t);
                            // Undo the rotation before dividing by a non-uniform scale.
                            places.push_back(mul(back.s, qrotate(back.r, delta)));
                            lever[f] = std::max(lever[f], length(delta));
                        }
                    }
                    auto kept_t = [&](std::uint32_t f) { return has_t ? vec_track_at(t_track, f) : skeleton->rest[k].t; };
                    auto kept_s = [&](std::uint32_t f) { return has_s ? vec_track_at(s_track, f) : skeleton->rest[k].s; };
                    auto off = [&](std::uint32_t f, const Quat& q) {
                        const Bone b = compose(parent_kept(f), Bone{kept_t(f), q, kept_s(f)});
                        const Quat turn = qmul(qconj(b.r), source[k][f].r);
                        const float half = length(Vec3{turn.x, turn.y, turn.z});
                        if (2 * settings.shell * half > position_error) return true;
                        const Vec3 is = b.s, was = source[k][f].s;
                        // With unchanged scale the longest lever bounds every displacement.
                        if (is.x == was.x && is.y == was.y && is.z == was.z && length(sub(b.t, source[k][f].t)) + 2 * half * lever[f] <= position_error) return false;
                        for (std::size_t d = 0; d < descendants.size(); ++d) {
                            const Vec3 local = places[f * descendants.size() + d];
                            const Vec3 joint = add(b.t, qrotate(b.r, mul(b.s, local)));
                            if (length(sub(joint, source[descendants[d]][f].t)) > position_error) return true;
                        }
                        return false;
                    };
                    const Quat first = quant_rot(s.r[0]);
                    std::vector<std::uint32_t> keep = keep_or_constant([&](std::uint32_t a, std::uint32_t e, std::uint32_t m) {
                        return off(m, qnlerp(quant_rot(s.r[a]), quant_rot(s.r[e]), static_cast<float>(m - a) / static_cast<float>(e - a)));
                    }, [&](std::uint32_t f) { return off(f, first); });
                    r_track = rot_track(bone_index, s.r, keep);
                    has_r = true;
                }
                c.source_keys += static_cast<std::uint32_t>((s.has_t ? frames : 0) + (s.has_r ? frames : 0) + (s.has_s ? frames : 0));
                if (has_t) c.tracks.push_back(t_track);
                if (has_r) c.tracks.push_back(r_track);
                if (has_s) c.tracks.push_back(s_track);
                emitted[static_cast<std::size_t>(bi)] = 1;
            }
            // the bone as the sampler will pose it
            kept[k].resize(frames);
            for (std::uint32_t f = 0; f < frames; ++f) {
                Bone local = skeleton->rest[k];
                if (has_t) local.t = vec_track_at(t_track, f);
                if (has_r) local.r = rot_track_at(r_track, f);
                if (has_s) local.s = vec_track_at(s_track, f);
                kept[k][f] = p >= 0 ? compose(kept[static_cast<std::size_t>(p)][f], local) : local;
            }
        }
    }
    // bones without a skeleton bone: local error targets, the quantisation step taken off them
    for (std::size_t bi = 0; bi < src.bones.size(); ++bi) {
        if (emitted[bi]) continue;
        const Samples& s = all[bi];
        const auto bone_index = static_cast<std::uint16_t>(bi);
        const float own = src.bones[bi].error;
        if (s.has_t) {
            const float tol = std::max(0.0f, (own > 0 ? std::min(own, settings.translation_error) : settings.translation_error) - quant_step(s.t));
            std::vector<std::uint32_t> keep = keep_or_constant([&](std::uint32_t a, std::uint32_t e, std::uint32_t m) { return length(sub(lerp(s.t[a], s.t[e], static_cast<float>(m - a) / static_cast<float>(e - a)), s.t[m])) > tol; }, [&](std::uint32_t f) { return length(sub(s.t[f], s.t[0])) > tol; });
            c.tracks.push_back(vec_track(bone_index, 0, s.t, keep));
            c.source_keys += c.frames;
        }
        if (s.has_r) {
            std::vector<std::uint32_t> keep;
            if (own > 0) {
                // finer than a float's cosine tells angles apart: the turn between the two instead
                const auto off = [&](const Quat& q, std::uint32_t f) { const Quat d = qmul(qconj(q), s.r[f]); return 2 * length(Vec3{d.x, d.y, d.z}) > own; };
                const Quat first = quant_rot(s.r[0]);
                keep = keep_or_constant([&](std::uint32_t a, std::uint32_t e, std::uint32_t m) { return off(qnlerp(quant_rot(s.r[a]), quant_rot(s.r[e]), static_cast<float>(m - a) / static_cast<float>(e - a)), m); }, [&](std::uint32_t f) { return off(first, f); });
            } else {
                const float angle = std::min(0.5f, settings.position_error);
                const float cos_tol = 1.0f - angle * angle / 8.0f;  // |dot| of two unit quaternions an angle apart
                const Quat first = quant_rot(s.r[0]);
                keep = keep_or_constant([&](std::uint32_t a, std::uint32_t e, std::uint32_t m) { return std::abs(qdot(qnlerp(quant_rot(s.r[a]), quant_rot(s.r[e]), static_cast<float>(m - a) / static_cast<float>(e - a)), s.r[m])) < cos_tol; }, [&](std::uint32_t f) { return std::abs(qdot(first, s.r[f])) < cos_tol; });
            }
            c.tracks.push_back(rot_track(bone_index, s.r, keep));
            c.source_keys += c.frames;
        }
        if (s.has_s) {
            const float tol = std::max(0.0f, settings.scale_error - quant_step(s.s));
            std::vector<std::uint32_t> keep = keep_or_constant([&](std::uint32_t a, std::uint32_t e, std::uint32_t m) { return length(sub(lerp(s.s[a], s.s[e], static_cast<float>(m - a) / static_cast<float>(e - a)), s.s[m])) > tol; }, [&](std::uint32_t f) { return length(sub(s.s[f], s.s[0])) > tol; });
            c.tracks.push_back(vec_track(bone_index, 2, s.s, keep));
            c.source_keys += c.frames;
        }
    }
    for (const PropertyCurve& pc : src.properties) {
        PropertyTrack pt;
        pt.path = pc.path;
        std::vector<float> v;
        for (std::uint32_t f = 0; f < c.frames; ++f) v.push_back(pc.curve.evaluate(at(f)));
        const float tol = settings.property_error;
        const std::vector<std::uint32_t> keep = reduce(v, [&](float a, float b, float u, float m) { return std::abs(a + (b - a) * u - m) > tol; });
        for (const std::uint32_t f : keep) { pt.frames.push_back(static_cast<std::uint16_t>(f)); pt.values.push_back(v[f]); }
        c.properties.push_back(std::move(pt));
    }
    if (c.motion.empty()) c.motion.assign(c.frames, MotionFrame{});
    return c;
}

std::vector<std::uint8_t> serialize_clip(const Clip& c) {
    Out o;
    o.raw("JAGECLP1", 8);
    o.str(c.name);
    o.f32(c.duration); o.f32(c.sample_rate); o.u32(c.frames); o.u32(c.source_keys);
    o.u32(static_cast<std::uint32_t>(c.bones.size()));
    for (const std::string& b : c.bones) o.str(b);
    o.u32(static_cast<std::uint32_t>(c.tracks.size()));
    for (const Track& t : c.tracks) {
        o.raw(&t.bone, 2); o.raw(&t.kind, 1);
        o.vec(t.frames); o.vec(t.values);
        for (int k = 0; k < 3; ++k) { o.f32(t.lo[k]); o.f32(t.extent[k]); }
    }
    o.u32(static_cast<std::uint32_t>(c.properties.size()));
    for (const PropertyTrack& p : c.properties) { o.str(p.path); o.vec(p.frames); o.vec(p.values); }
    o.u32(static_cast<std::uint32_t>(c.events.size()));
    for (const ClipEvent& e : c.events) { o.f32(e.time); o.str(e.name); o.f32(e.float_value); o.raw(&e.int_value, 4); o.str(e.string_value); }
    o.u32(static_cast<std::uint32_t>(c.markers.size()));
    for (const ClipMarker& m : c.markers) { o.f32(m.time); o.str(m.name); }
    const std::uint32_t flags = (c.settings.loop ? 1u : 0u) | (c.settings.loop_pose ? 2u : 0u) | (c.settings.bake_rotation ? 4u : 0u) | (c.settings.bake_height ? 8u : 0u) | (c.settings.bake_xz ? 16u : 0u);
    o.u32(flags | (static_cast<std::uint32_t>(c.sample_rate_source) << 5)); o.f32(c.settings.cycle_offset); o.f32(c.settings.speed);
    o.str(c.root_bone);
    o.vec(c.motion);
    o.u32(static_cast<std::uint32_t>(c.warp.size()));
    for (const WarpWindow& w : c.warp) {
        o.str(w.target); o.f32(w.start); o.f32(w.end);
        for (int k = 0; k < 3; ++k) { o.f32(w.min_scale[k]); o.f32(w.max_scale[k]); o.f32(w.pin_offset[k]); }
        o.f32(w.max_offset); o.f32(w.max_turn);
        o.str(w.pin); o.f32(w.pin_start); o.f32(w.pin_end); o.f32(w.pin_blend);
    }
    return std::move(o.b);
}

bool deserialize_clip(std::span<const std::uint8_t> bytes, Clip& c) {
    In in{bytes};
    char magic[8];
    in.raw(magic, 8);
    if (!in.ok || std::memcmp(magic, "JAGECLP1", 8) != 0) return false;
    c = Clip{};
    c.name = in.str();
    c.duration = in.f32(); c.sample_rate = in.f32(); c.frames = in.u32(); c.source_keys = in.u32();
    const std::uint32_t nb = in.u32();
    for (std::uint32_t i = 0; i < nb && in.ok; ++i) c.bones.push_back(in.str());
    const std::uint32_t nt = in.u32();
    for (std::uint32_t i = 0; i < nt && in.ok; ++i) {
        Track t;
        in.raw(&t.bone, 2); in.raw(&t.kind, 1);
        in.vec(t.frames); in.vec(t.values);
        for (int k = 0; k < 3; ++k) { t.lo[k] = in.f32(); t.extent[k] = in.f32(); }
        if (t.values.size() != t.frames.size() * 3) return false;
        c.tracks.push_back(std::move(t));
    }
    const std::uint32_t np = in.u32();
    for (std::uint32_t i = 0; i < np && in.ok; ++i) { PropertyTrack p; p.path = in.str(); in.vec(p.frames); in.vec(p.values); c.properties.push_back(std::move(p)); }
    const std::uint32_t ne = in.u32();
    for (std::uint32_t i = 0; i < ne && in.ok; ++i) { ClipEvent e; e.time = in.f32(); e.name = in.str(); e.float_value = in.f32(); in.raw(&e.int_value, 4); e.string_value = in.str(); c.events.push_back(std::move(e)); }
    const std::uint32_t nm = in.u32();
    for (std::uint32_t i = 0; i < nm && in.ok; ++i) { ClipMarker m; m.time = in.f32(); m.name = in.str(); c.markers.push_back(std::move(m)); }
    const std::uint32_t flags = in.u32();
    const auto source = (flags >> 5) & 7u;
    if (source > static_cast<std::uint32_t>(SampleRateSource::FrameLimit)) return false;
    c.sample_rate_source = static_cast<SampleRateSource>(source);
    c.settings.loop = (flags & 1u) != 0; c.settings.loop_pose = (flags & 2u) != 0; c.settings.bake_rotation = (flags & 4u) != 0; c.settings.bake_height = (flags & 8u) != 0; c.settings.bake_xz = (flags & 16u) != 0;
    c.settings.cycle_offset = in.f32(); c.settings.speed = in.f32();
    c.root_bone = in.str();
    in.vec(c.motion);
    const std::uint32_t nw = in.u32();
    for (std::uint32_t i = 0; i < nw && in.ok; ++i) {
        WarpWindow w;
        w.target = in.str(); w.start = in.f32(); w.end = in.f32();
        for (int k = 0; k < 3; ++k) { w.min_scale[k] = in.f32(); w.max_scale[k] = in.f32(); w.pin_offset[k] = in.f32(); }
        w.max_offset = in.f32(); w.max_turn = in.f32();
        w.pin = in.str(); w.pin_start = in.f32(); w.pin_end = in.f32(); w.pin_blend = in.f32();
        c.warp.push_back(std::move(w));
    }
    return in.ok;
}

ClipBinding bind_clip(const Clip& clip, const Skeleton& skeleton) {
    ClipBinding b;
    b.bones = bind_names(skeleton, clip.bones);
    b.skeleton = skeleton.hash();
    return b;
}

namespace {
// the key pair around a fractional frame and the share between them
inline void locate(const std::vector<std::uint16_t>& frames, float f, std::size_t& k, float& u) {
    if (frames.size() <= 1 || f <= frames.front()) { k = 0; u = 0; return; }
    if (f >= frames.back()) { k = frames.size() - 1; u = 0; return; }
    std::size_t lo = 0, hi = frames.size() - 1;
    while (hi - lo > 1) { const std::size_t mid = (lo + hi) / 2; if (static_cast<float>(frames[mid]) <= f) lo = mid; else hi = mid; }
    k = lo;
    u = (f - static_cast<float>(frames[lo])) / static_cast<float>(frames[hi] - frames[lo]);
}
}  // namespace

float clip_time(const Clip& c, float time) noexcept { return c.settings.loop ? wrap_time(time, c.duration) : std::clamp(time, 0.0f, c.duration); }

void sample(const Clip& clip, const ClipBinding& binding, float time, Pose& pose) { sample_to_end(clip, binding, clip_time(clip, time), pose); }

void sample_to_end(const Clip& clip, const ClipBinding& binding, float time, Pose& pose) {
    const float t = clip.duration > 0 ? std::clamp(time, 0.0f, clip.duration) : 0.0f;
    const float f = clip.duration > 0 ? t / clip.duration * static_cast<float>(clip.frames - 1) : 0.0f;
    for (const Track& tr : clip.tracks) {
        const int bone = tr.bone < binding.bones.size() ? binding.bones[tr.bone] : -1;
        if (bone < 0 || static_cast<std::size_t>(bone) >= pose.size()) continue;
        std::size_t k;
        float u;
        locate(tr.frames, f, k, u);
        Bone& b = pose[static_cast<std::size_t>(bone)];
        const bool two = u > 0 && k + 1 < tr.frames.size();
        if (tr.kind == 1) {
            const Quat a = decode_rotation(&tr.values[k * 3]);
            b.r = two ? qnlerp(a, decode_rotation(&tr.values[(k + 1) * 3]), u) : a;
        } else {
            const Vec3 a = decode_vec(tr, k);
            const Vec3 v = two ? lerp(a, decode_vec(tr, k + 1), u) : a;
            if (tr.kind == 0) b.t = v; else b.s = v;
        }
    }
}

float sample_property(const Clip& clip, std::size_t property, float time) noexcept {
    if (property >= clip.properties.size()) return 0;
    const PropertyTrack& p = clip.properties[property];
    if (p.frames.empty()) return 0;
    const float t = clip_time(clip, time);
    const float f = clip.duration > 0 ? t / clip.duration * static_cast<float>(clip.frames - 1) : 0.0f;
    std::size_t k;
    float u;
    locate(p.frames, f, k, u);
    return u > 0 && k + 1 < p.values.size() ? p.values[k] + (p.values[k + 1] - p.values[k]) * u : p.values[k];
}

namespace {
MotionFrame motion_at(const Clip& c, float t) {
    if (c.motion.empty()) return {};
    const float f = c.duration > 0 ? std::clamp(t, 0.0f, c.duration) / c.duration * static_cast<float>(c.motion.size() - 1) : 0.0f;
    const std::size_t k = std::min(static_cast<std::size_t>(f), c.motion.size() - 1);
    const float u = f - static_cast<float>(k);
    if (k + 1 >= c.motion.size() || u <= 0) return c.motion[k];
    return {lerp(c.motion[k].position, c.motion[k + 1].position, u), qnlerp(c.motion[k].yaw, c.motion[k + 1].yaw, u)};
}
MotionFrame for_figure(const Clip& c, MotionFrame f) {
    const FigureShare figure = figure_share(c);
    const MotionFrame& start = c.motion.front();
    if (!figure.ground) { f.position.x = start.position.x; f.position.z = start.position.z; }
    if (!figure.height) f.position.y = start.position.y;
    if (!figure.turn) f.yaw = start.yaw;
    return f;
}
MotionFrame figure_at(const Clip& c, float t) { return c.motion.empty() ? MotionFrame{} : for_figure(c, motion_at(c, t)); }
void accumulate(RootDelta& d, const MotionFrame& a, const MotionFrame& b) {
    // the step in the frame of its start, then into the frame of the delta so far
    const Vec3 step = qrotate(qconj(a.yaw), sub(b.position, a.position));
    d.position = add(d.position, qrotate(d.rotation, step));
    d.rotation = qnormalize(qmul(d.rotation, qmul(qconj(a.yaw), b.yaw)));
}
}  // namespace

FigureShare figure_share(const Clip& clip) noexcept { return {!clip.settings.bake_xz, !clip.settings.bake_height, !clip.settings.bake_rotation}; }

MotionFrame figure_frame(const Clip& clip, std::size_t frame) noexcept { return for_figure(clip, clip.motion[frame]); }

void strip_root(const Clip& clip, const ClipBinding& binding, float time, Pose& pose) {
    if (clip.motion.empty() || clip.root_bone.empty()) return;
    int bone = -1;
    for (std::size_t i = 0; i < clip.bones.size() && i < binding.bones.size(); ++i) if (clip.bones[i] == clip.root_bone) bone = binding.bones[i];
    if (bone < 0 || static_cast<std::size_t>(bone) >= pose.size()) return;
    const FigureShare figure = figure_share(clip);
    const MotionFrame& start = clip.motion.front();
    // the time the sampler used, wrapped or clamped like it
    const Quat back = qmul(start.yaw, qconj(motion_at(clip, clip_time(clip, time)).yaw));
    Bone& r = pose[static_cast<std::size_t>(bone)];
    if (figure.ground) {
        r.t.x = start.position.x;
        r.t.z = start.position.z;
    } else if (figure.turn) {  // the figure's turn would swing a way that stays in the pose round
        const Vec3 way = qrotate(back, Vec3{r.t.x, 0, r.t.z});
        r.t.x = way.x;
        r.t.z = way.z;
    }
    if (figure.height) r.t.y = start.position.y;
    if (figure.turn) r.r = qnormalize(qmul(back, r.r));
}

RootDelta root_motion(const Clip& clip, float from, float to) {
    RootDelta d;
    if (clip.motion.empty() || clip.duration <= 0 || to == from) return d;
    if (!clip.settings.loop) { accumulate(d, figure_at(clip, from), figure_at(clip, to)); return d; }
    const MotionFrame last = for_figure(clip, clip.motion.back());
    float a = wrap_time(from, clip.duration);
    float remaining = to - from;
    int guard = 0;
    while (remaining > 1e-7f && guard++ < 1024) {
        const float span = std::min(remaining, clip.duration - a);
        accumulate(d, figure_at(clip, a), a + span >= clip.duration ? last : figure_at(clip, a + span));
        remaining -= span;
        a += span;
        if (a >= clip.duration - 1e-7f) a = 0;
    }
    return d;
}

float root_turn(const Clip& clip, float from, float to) {
    const auto facing = [&](float t) {
        const Quat q = figure_at(clip, t).yaw;
        return 2 * core::detmath::atan2f(q.y, q.w) / 0.01745329252f;
    };
    float degrees = 0, last = facing(from);
    for (int i = 1; i <= 8; ++i) {
        const float next = facing(from + (to - from) * (static_cast<float>(i) / 8));
        degrees += std::remainder(next - last, 360.0f);
        last = next;
    }
    return degrees;
}

void events_between(const Clip& clip, float from, float to, std::vector<const ClipEvent*>& out, bool at_entry) {
    if (clip.events.empty() || to <= from) return;
    const auto inside = [&](float t) { return (t > from || (at_entry && t >= from)) && t <= to; };
    if (!clip.settings.loop || clip.duration <= 0) {
        for (const ClipEvent& e : clip.events) if (inside(e.time)) out.push_back(&e);
        return;
    }
    float base = std::floor(from / clip.duration) * clip.duration;
    int guard = 0;
    while (base <= to && guard++ < 64) {
        for (const ClipEvent& e : clip.events) if (inside(base + e.time)) out.push_back(&e);
        base += clip.duration;
    }
}


}  // namespace jage::animation
