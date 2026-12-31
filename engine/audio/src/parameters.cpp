// Audio parameters (manual chapter 30, "Parameters"): the registry, the curves over them, the commands that move them in the mixer.
#include <algorithm>
#include <cmath>

#include "director.hpp"
#include "jage/core/diagnostics.hpp"

namespace jage::audio {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

// the weather's parameters: ranges the weather can reach, defaults a listener without weather or sea hears
const ParameterDesc kWeather[] = {
    {kWeatherRain, 0, 1, 0},          // Weather.rain
    {kWeatherWind, 0, 120, 0},        // m/s at the listener with the gusts: up to twice the 60 m/s a Weather holds
    {kWeatherGust, 0, 1, 0},          // gustiness times the gust envelope
    {kWeatherFog, 0, 0.1f, 0},        // the haze's and the fog layer's extinction per metre at the listener (weather::fog_extinction_at)
    {kSeaWaveHeight, 0, 20, 0},       // m, the growth law's Hs (19.9 m at 60 m/s)
    {kSeaSurface, -10, 50, 50},       // m of the listener over the sea's surface; no sea: the top
    {kSeaBreaking, 0, 1, 0},          // Monahan's whitecap share
};

float clamp_to(const ParameterDesc& d, float v) { return std::clamp(v, d.min, d.max); }
}  // namespace

std::span<const ParameterDesc> weather_parameters() noexcept { return kWeather; }

float ParameterCurve::evaluate(float v) const noexcept {
    if (points.empty()) return 1;
    if (!(v > points.front().x)) return points.front().y;
    if (v >= points.back().x) return points.back().y;
    for (std::size_t i = 0; i + 1 < points.size(); ++i) {
        const CurveKey& a = points[i];
        const CurveKey& b = points[i + 1];
        if (v >= b.x) continue;
        const float w = b.x - a.x;
        return w > 0 ? a.y + (b.y - a.y) * ((v - a.x) / w) : b.y;
    }
    return points.back().y;
}

bool curve_from_json(const Value& doc, ParameterCurve& out, std::string& error) {
    out = ParameterCurve{};
    if (doc.type() != core::json::Type::Object) { error = "a parameter curve is an object with \"parameter\" and \"points\""; return false; }
    const Value* name = doc.find("parameter");
    const Value* points = doc.find("points");
    if (name == nullptr || name->type() != core::json::Type::String || name->as_string().empty()) { error = "a parameter curve names no parameter"; return false; }
    if (points == nullptr || points->type() != core::json::Type::Array || points->as_array().empty()) { error = "parameter curve " + name->as_string() + ": no points"; return false; }
    if (points->as_array().size() > kMaxCurvePoints) { error = "parameter curve " + name->as_string() + ": more than " + std::to_string(kMaxCurvePoints) + " points"; return false; }
    for (const Value& p : points->as_array()) {
        if (p.type() != core::json::Type::Array || p.as_array().size() != 2 || !p.as_array()[0].is_number() || !p.as_array()[1].is_number()) {
            error = "parameter curve " + name->as_string() + ": a point is not [x, y]";
            return false;
        }
        const CurveKey k{static_cast<float>(p.as_array()[0].as_double()), static_cast<float>(p.as_array()[1].as_double())};
        if (!std::isfinite(k.x) || !std::isfinite(k.y)) { error = "parameter curve " + name->as_string() + ": a point is not finite"; return false; }
        if (!out.points.empty() && k.x < out.points.back().x) { error = "parameter curve " + name->as_string() + ": the points are not in order of x"; return false; }
        out.points.push_back(k);
    }
    out.parameter = name->as_string();
    return true;
}

Value curve_to_json(const ParameterCurve& c) {
    Object o;
    o.emplace_back("parameter", c.parameter);
    Array points;
    for (const CurveKey& k : c.points) points.emplace_back(Array{Value(static_cast<double>(k.x)), Value(static_cast<double>(k.y))});
    o.emplace_back("points", std::move(points));
    return Value(std::move(o));
}

void Engine::Impl::define_weather_parameters() {
    for (const ParameterDesc& d : kWeather) {
        if (std::any_of(param_recs.begin(), param_recs.end(), [&](const ParamRec& p) { return p.desc.name == d.name; })) continue;
        param_recs.push_back(ParamRec{d, d.value, true});
    }
}

void Engine::Impl::push_param(std::uint32_t index, bool jump, double seconds) {
    if (index >= kMaxParameters) return;
    Command c;
    c.type = CommandType::Param;
    c.param.index = static_cast<std::uint8_t>(index);
    c.param.jump = jump;
    c.param.value = index < param_recs.size() ? param_recs[index].value : 0.0f;
    c.at = !jump && seconds > 0 ? frame_at(seconds) : 0;
    push(c);
}

VoiceCurve Engine::Impl::voice_curve(const ParameterCurve& curve) {
    VoiceCurve out = VoiceCurve::none();
    if (!curve.bound()) return out;
    std::uint32_t id = 0;
    while (id < param_recs.size() && param_recs[id].desc.name != curve.parameter) ++id;
    if (id == param_recs.size()) {
        // a curve over a parameter nobody defined yet defines it over the curve's x range, its first point the default
        if (param_recs.size() >= kMaxParameters) {
            core::emit(core::Severity::Error, "audio", "parameter " + curve.parameter + ": at most " + std::to_string(kMaxParameters) + " parameters, the curve is not bound");
            return out;
        }
        ParameterDesc d{curve.parameter, curve.points.front().x, curve.points.back().x, curve.points.front().x};
        param_recs.push_back(ParamRec{d, d.value, false});
        push_param(id, true, 0);
    }
    out.param = static_cast<std::int8_t>(id);
    out.count = static_cast<std::uint8_t>(std::min<std::size_t>(curve.points.size(), kMaxCurvePoints));
    for (std::uint32_t i = 0; i < out.count; ++i) { out.x[i] = curve.points[i].x; out.y[i] = curve.points[i].y; }
    return out;
}

float Engine::Impl::curve_value(const VoiceCurve& c) const noexcept {
    if (!c.bound() || static_cast<std::size_t>(c.param) >= param_recs.size()) return 1;
    return std::max(0.0f, c.evaluate(param_recs[static_cast<std::size_t>(c.param)].value));
}

float Engine::Impl::parameter_value(std::string_view name) const noexcept {
    for (const ParamRec& p : param_recs) if (p.desc.name == name) return p.value;
    return 0;
}

void Engine::Impl::drain_trace() {
    if (mixer == nullptr) return;
    const std::uint64_t w = mixer->trace_written.load(std::memory_order_acquire);
    std::uint64_t r = mixer->trace_read.load(std::memory_order_relaxed);
    for (; r < w; ++r) trace.push_back(mixer->trace_ring[r % mixer->trace_ring.size()]);
    mixer->trace_read.store(r, std::memory_order_release);
}

ParamId Engine::define_parameter(const ParameterDesc& desc) {
    Impl& m = *impl_;
    if (desc.name.empty() || !std::isfinite(desc.min) || !std::isfinite(desc.max) || !std::isfinite(desc.value)) {
        core::emit(core::Severity::Error, "audio", "parameter " + desc.name + ": a name and finite range and default");
        return kNoParameter;
    }
    ParameterDesc d = desc;
    if (d.max < d.min) std::swap(d.min, d.max);
    d.value = clamp_to(d, d.value);
    const ParamId id = find_parameter(d.name);
    if (id != kNoParameter) {
        Impl::ParamRec& p = m.param_recs[id];
        if (p.weather) {
            if (d.min != p.desc.min || d.max != p.desc.max || d.value != p.desc.value) core::emit(core::Severity::Warning, "audio", "parameter " + d.name + " is the weather's: its range stays the engine's");
            return id;
        }
        p.desc = d;
        p.value = clamp_to(d, p.value);
        m.push_param(id, true, 0);
        return id;
    }
    if (m.param_recs.size() >= kMaxParameters) {
        core::emit(core::Severity::Error, "audio", "parameter " + d.name + ": at most " + std::to_string(kMaxParameters) + " parameters");
        return kNoParameter;
    }
    m.param_recs.push_back(Impl::ParamRec{d, d.value, false});
    const ParamId added = static_cast<ParamId>(m.param_recs.size() - 1);
    m.push_param(added, true, 0);
    return added;
}

ParamId Engine::find_parameter(std::string_view name) const noexcept {
    const auto& ps = impl_->param_recs;
    for (std::size_t i = 0; i < ps.size(); ++i) if (ps[i].desc.name == name) return static_cast<ParamId>(i);
    return kNoParameter;
}

bool Engine::set_parameter(ParamId id, float value, double seconds) {
    Impl& m = *impl_;
    if (id >= m.param_recs.size() || !std::isfinite(value)) return false;
    Impl::ParamRec& p = m.param_recs[id];
    p.value = clamp_to(p.desc, value);
    m.push_param(id, false, std::max(0.0, seconds));
    return true;
}

bool Engine::set_parameter(std::string_view name, float value, double seconds) { return set_parameter(find_parameter(name), value, seconds); }

float Engine::parameter(ParamId id) const noexcept { return id < impl_->param_recs.size() ? impl_->param_recs[id].value : 0.0f; }

std::vector<ParameterState> Engine::parameters() const {
    std::vector<ParameterState> out;
    for (std::size_t i = 0; i < impl_->param_recs.size(); ++i) out.push_back(parameter_state(static_cast<ParamId>(i)));
    return out;
}

ParameterState Engine::parameter_state(ParamId id) const {
    const Impl& m = *impl_;
    ParameterState s;
    if (id >= m.param_recs.size()) return s;
    const Impl::ParamRec& p = m.param_recs[id];
    s.name = p.desc.name;
    s.min = p.desc.min;
    s.max = p.desc.max;
    s.default_value = p.desc.value;
    s.value = p.value;
    s.mixer = m.mixer != nullptr ? m.mixer->param_fb[id].load(std::memory_order_relaxed) : p.value;
    s.weather = p.weather;
    return s;
}

void Engine::trace_parameters(bool on) {
    Impl& m = *impl_;
    if (m.mixer == nullptr) return;
    if (on) {
        m.mixer->trace_read.store(m.mixer->trace_written.load(std::memory_order_acquire), std::memory_order_release);
        m.trace.clear();
    } else {
        m.drain_trace();
    }
    m.mixer->trace_on.store(on, std::memory_order_release);
}

std::vector<Engine::ParameterBlock> Engine::take_parameter_trace() {
    Impl& m = *impl_;
    m.drain_trace();
    std::vector<ParameterBlock> out;
    out.swap(m.trace);
    return out;
}

}  // namespace jage::audio
