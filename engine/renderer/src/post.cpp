// source: own, manual 15 "Post-processing volume stack"
#include "jage/renderer/post.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>

#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/post_parameters.hpp"
#include "jage/scene/components.hpp"
#include "jage/weather/regions.hpp"

// the schema macros specialise jage::schema traits, so they live at global scope on aliases
using Volume = jage::renderer::Volume;
JAGE_COMPONENT_IMPL(Volume, 1) {
    JAGE_FIELD(global).doc("applies everywhere; otherwise inside the box");
    JAGE_FIELD(weight).range(0, 1).doc("how much of the profile applies");
    JAGE_FIELD(priority).doc("higher priorities blend later and win");
    JAGE_FIELD(blend_distance).min(0).doc("metres outside the box over which a local volume fades");
    JAGE_FIELD(extents).doc("half size of a local volume's box");
    JAGE_FIELD(profile).doc("the volume profile asset (volumes/<name>.volume.json)");
}

namespace jage::renderer {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

// exact at both ends
float lerpf(float a, float b, float t) { return t >= 1 ? b : a + (b - a) * t; }
bool is_number(const Value& v) { return v.type() == core::json::Type::Int || v.type() == core::json::Type::Double; }

// value <-> json per parameter type
Value to_value(float v) { return Value(static_cast<double>(v)); }
Value to_value(int v) { return Value(static_cast<std::int64_t>(v)); }
Value to_value(bool v) { return Value(v); }
Value to_value(const std::string& v) { return Value(v); }
Value to_value(const schema::Color& c) { Array a; a.emplace_back(static_cast<double>(c.r)); a.emplace_back(static_cast<double>(c.g)); a.emplace_back(static_cast<double>(c.b)); a.emplace_back(static_cast<double>(c.a)); return Value(std::move(a)); }
Value to_value(const schema::Vec2& c) { Array a; a.emplace_back(static_cast<double>(c.x)); a.emplace_back(static_cast<double>(c.y)); return Value(std::move(a)); }
Value to_value(const schema::Vec4& c) { Array a; a.emplace_back(static_cast<double>(c.x)); a.emplace_back(static_cast<double>(c.y)); a.emplace_back(static_cast<double>(c.z)); a.emplace_back(static_cast<double>(c.w)); return Value(std::move(a)); }
template <typename E> Value to_value(E e) requires std::is_enum_v<E> { return Value(static_cast<std::int64_t>(e)); }
bool from_value(const Value& v, float& out) { if (!is_number(v)) return false; out = static_cast<float>(v.as_double()); return true; }
bool from_value(const Value& v, int& out) { if (!is_number(v)) return false; out = core::saturate_cast<int>(v.as_double()); return true; }
bool from_value(const Value& v, std::string& out) { if (v.type() != core::json::Type::String) return false; out = v.as_string(); return true; }
bool from_value(const Value& v, bool& out) { if (v.type() == core::json::Type::Bool) { out = v.as_bool(); return true; } if (is_number(v)) { out = v.as_double() != 0; return true; } return false; }
bool from_value(const Value& v, schema::Color& out) { if (v.type() != core::json::Type::Array || v.as_array().size() < 3) return false; const Array& a = v.as_array(); out.r = static_cast<float>(a[0].as_double()); out.g = static_cast<float>(a[1].as_double()); out.b = static_cast<float>(a[2].as_double()); out.a = a.size() > 3 ? static_cast<float>(a[3].as_double()) : 1; return true; }
bool from_value(const Value& v, schema::Vec2& out) { if (v.type() != core::json::Type::Array || v.as_array().size() < 2) return false; const Array& a = v.as_array(); out.x = static_cast<float>(a[0].as_double()); out.y = static_cast<float>(a[1].as_double()); return true; }
bool from_value(const Value& v, schema::Vec4& out) { if (v.type() != core::json::Type::Array || v.as_array().size() < 4) return false; const Array& a = v.as_array(); out.x = static_cast<float>(a[0].as_double()); out.y = static_cast<float>(a[1].as_double()); out.z = static_cast<float>(a[2].as_double()); out.w = static_cast<float>(a[3].as_double()); return true; }
template <typename E> bool from_value(const Value& v, E& out) requires std::is_enum_v<E> { if (!is_number(v)) return false; out = static_cast<E>(core::saturate_cast<int>(v.as_double())); return true; }

// blending per type: interpolable types lerp, the others switch once the weight is above zero
void blend(float& a, float b, float t) { a = lerpf(a, b, t); }
void blend(schema::Color& a, const schema::Color& b, float t) { a.r = lerpf(a.r, b.r, t); a.g = lerpf(a.g, b.g, t); a.b = lerpf(a.b, b.b, t); a.a = lerpf(a.a, b.a, t); }
void blend(schema::Vec2& a, const schema::Vec2& b, float t) { a.x = lerpf(a.x, b.x, t); a.y = lerpf(a.y, b.y, t); }
void blend(schema::Vec4& a, const schema::Vec4& b, float t) { a.x = lerpf(a.x, b.x, t); a.y = lerpf(a.y, b.y, t); a.z = lerpf(a.z, b.z, t); a.w = lerpf(a.w, b.w, t); }
void blend(int& a, int b, float t) { a = t > 0 ? b : a; }
void blend(bool& a, bool b, float t) { a = t > 0 ? b : a; }
void blend(std::string& a, const std::string& b, float t) { if (t > 0) a = b; }
template <typename E> void blend(E& a, E b, float t) requires std::is_enum_v<E> { a = t > 0 ? b : a; }

Value curve_to_json(const Curve& c) {
    Object o;
    o.emplace_back("override", Value(c.override));
    Array keys;
    for (const CurveKey& k : c.keys) { Array e; e.emplace_back(static_cast<double>(k.time)); e.emplace_back(static_cast<double>(k.value)); e.emplace_back(static_cast<double>(k.in_tangent)); e.emplace_back(static_cast<double>(k.out_tangent)); keys.emplace_back(std::move(e)); }
    o.emplace_back("keys", Value(std::move(keys)));
    return Value(std::move(o));
}
bool curve_from_json(const Value& v, Curve& c) {
    if (v.type() != core::json::Type::Object) return false;
    if (const Value* o = v.find("override")) c.override = o->as_bool();
    c.keys.clear();
    if (const Value* keys = v.find("keys")) for (const Value& e : keys->as_array()) { const Array& a = e.as_array(); if (a.size() < 2) continue; CurveKey k; k.time = static_cast<float>(a[0].as_double()); k.value = static_cast<float>(a[1].as_double()); if (a.size() > 2) k.in_tangent = static_cast<float>(a[2].as_double()); if (a.size() > 3) k.out_tangent = static_cast<float>(a[3].as_double()); c.keys.push_back(k); }
    return true;
}
}  // namespace

float Curve::evaluate(float t) const noexcept {
    if (keys.empty()) return t;  // identity
    if (keys.size() == 1 || t <= keys.front().time) return keys.front().value;
    if (t >= keys.back().time) return keys.back().value;
    std::size_t i = 0;
    while (i + 1 < keys.size() && keys[i + 1].time < t) ++i;
    const CurveKey& a = keys[i];
    const CurveKey& b = keys[i + 1];
    const float dt = b.time - a.time;
    if (dt <= 0) return a.value;
    const float u = (t - a.time) / dt;
    const float u2 = u * u, u3 = u2 * u;
    const float h00 = 2 * u3 - 3 * u2 + 1, h10 = u3 - 2 * u2 + u, h01 = -2 * u3 + 3 * u2, h11 = u3 - u2;
    return h00 * a.value + h10 * dt * a.out_tangent + h01 * b.value + h11 * dt * b.in_tangent;
}

bool PostSettings::grading_active() const noexcept {
    if (tonemapping.mode.value != TonemappingMode::None) return true;
    bool any = false;
    PostSettings& self = const_cast<PostSettings&>(*this);
    visit_post_parameters(self, [&](const char* effect, const char*, auto& param) {
        const std::string_view e(effect);
        if (e == "ColorAdjustments" || e == "WhiteBalance" || e == "ShadowsMidtonesHighlights" || e == "LiftGammaGain" || e == "SplitToning" || e == "ChannelMixer") any = any || param.override;
    });
    visit_post_curves(self, [&](const char*, Curve& c) { any = any || c.override; });
    return any;
}
bool PostSettings::uber_active() const noexcept {
    return grading_active() || bloom_active() || vignette.intensity.value > 0 || chromatic_aberration.intensity.value > 0 || film_grain.intensity.value > 0 || lens_distortion.intensity.value != 0 || color_lookup.contribution.value > 0;  // Panini is its own pass
}

Value VolumeProfile::to_json() const {
    Object o;
    o.emplace_back("format", Value("jage-volume-profile"));
    o.emplace_back("version", Value(1));
    o.emplace_back("name", Value(name));
    Object effects;
    PostSettings& s = const_cast<PostSettings&>(settings);
    std::string current;
    std::optional<Object> current_obj;
    visit_post_parameters(s, [&](const char* effect, const char* param, auto& p) {
        if (current != effect) { if (current_obj) effects.emplace_back(current, Value(std::move(*current_obj))); current = effect; current_obj.emplace(); }
        Object pv;
        pv.emplace_back("value", to_value(p.value));
        pv.emplace_back("override", Value(p.override));
        current_obj->emplace_back(param, Value(std::move(pv)));
    });
    if (current_obj) effects.emplace_back(current, Value(std::move(*current_obj)));
    Object curves;
    visit_post_curves(s, [&](const char* name, Curve& c) { curves.emplace_back(name, curve_to_json(c)); });
    effects.emplace_back("ColorCurves", Value(std::move(curves)));
    o.emplace_back("effects", Value(std::move(effects)));
    return Value(std::move(o));
}

bool VolumeProfile::from_json(const Value& v, std::string& error) {
    const Value* f = v.find("format");
    if (f == nullptr || f->as_string() != "jage-volume-profile") { error = "not a jage-volume-profile"; return false; }
    if (core::newer_format(v, "jage-volume-profile", error)) return false;
    if (const Value* n = v.find("name")) name = n->as_string();
    settings = PostSettings{};
    const Value* effects = v.find("effects");
    if (effects == nullptr) return true;
    visit_post_parameters(settings, [&](const char* effect, const char* param, auto& p) {
        const Value* e = effects->find(effect);
        if (e == nullptr) return;
        const Value* pv = e->find(param);
        if (pv == nullptr) return;
        if (const Value* val = pv->find("value")) (void)from_value(*val, p.value);
        if (const Value* ov = pv->find("override")) p.override = ov->as_bool();
    });
    if (const Value* curves = effects->find("ColorCurves")) visit_post_curves(settings, [&](const char* cname, Curve& c) { if (const Value* cv = curves->find(cname)) (void)curve_from_json(*cv, c); });
    return true;
}

namespace {
void apply_profile(PostSettings& stack, const VolumeProfile& profile, float weight, PostSettings* world) {
    weight = std::clamp(weight, 0.0f, 1.0f);
    if (weight <= 0) return;
    PostSettings& from = const_cast<PostSettings&>(profile.settings);
    // walk both in lock step: the visitor order is fixed
    std::vector<void*> targets, defaults;
    if (world) visit_post_parameters(*world, [&](const char*, const char*, auto& p) { defaults.push_back(&p); });
    visit_post_parameters(stack, [&](const char*, const char*, auto& p) { targets.push_back(&p); });
    std::size_t i = 0;
    visit_post_parameters(from, [&](const char*, const char*, auto& p) {
        using P = std::remove_reference_t<decltype(p)>;
        P& target = *static_cast<P*>(targets[i++]);
        if (p.override) { blend(target.value, p.value, weight); target.override = true; }
        else if (world && target.override) {
            // A family without this continuous override contributes the ordinary stack's value.
            using T = decltype(p.value);
            if constexpr (std::is_same_v<T, float> || std::is_same_v<T, schema::Color> || std::is_same_v<T, schema::Vec2> || std::is_same_v<T, schema::Vec4>)
                blend(target.value, static_cast<const P*>(defaults[i - 1])->value, weight);
        }
    });
    std::vector<Curve*> curve_targets;
    visit_post_curves(stack, [&](const char*, Curve& c) { curve_targets.push_back(&c); });
    i = 0;
    visit_post_curves(from, [&](const char*, Curve& c) { Curve& t = *curve_targets[i++]; if (c.override) { if (weight >= 1 || t.keys.empty()) t.keys = c.keys; else if (t.keys.size() == c.keys.size()) for (std::size_t k = 0; k < t.keys.size(); ++k) { t.keys[k].value = lerpf(t.keys[k].value, c.keys[k].value, weight); t.keys[k].in_tangent = lerpf(t.keys[k].in_tangent, c.keys[k].in_tangent, weight); t.keys[k].out_tangent = lerpf(t.keys[k].out_tangent, c.keys[k].out_tangent, weight); } else if (weight > 0.5f) t.keys = c.keys; t.override = true; } });
}

}  // namespace

void blend_profile(PostSettings& stack, const VolumeProfile& profile, float weight) {
    apply_profile(stack, profile, weight, nullptr);
}

float volume_weight(const Volume& volume, const Mat4& volume_world, const schema::Vec3& position) {
    if (volume.global) return std::clamp(volume.weight, 0.0f, 1.0f);
    const schema::Vec3 local = volume_world.inverse().transform_point(position);
    const float dx = std::max(0.0f, std::fabs(local.x) - volume.extents.x), dy = std::max(0.0f, std::fabs(local.y) - volume.extents.y), dz = std::max(0.0f, std::fabs(local.z) - volume.extents.z);
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (dist <= 0) return std::clamp(volume.weight, 0.0f, 1.0f);
    if (volume.blend_distance <= 0 || dist >= volume.blend_distance) return 0;
    return std::clamp(volume.weight, 0.0f, 1.0f) * (1 - dist / volume.blend_distance);
}

void VolumeStack::warn_unbound(std::uint64_t asset_id) const {
    if (asset_id == 0 || !missing_warned_.insert(asset_id).second) return;
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(asset_id));
    core::emit(core::Severity::Warning, "renderer", std::string("Volume profile ") + hex + " is not bound: the volume applies nothing");
}

PostSettings VolumeStack::evaluate(ecs::World& world, const schema::Vec3& camera_position, VolumeStackStats* stats,
                                   const std::function<bool(std::uint64_t)>& loading, std::vector<std::uint64_t>* unbound) const {
    struct Entry { float priority; float weight; const VolumeProfile* profile; std::uint32_t order; };
    std::vector<Entry> entries;
    const auto bound = [&](std::uint64_t id, ecs::Entity entity) {
        const auto* p = profile(id);
        if (!p && id && !(loading && loading(entity.id()))) {
            if (unbound) unbound->push_back(id);
            else warn_unbound(id);
        }
        return p;
    };
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Volume>()}, {}, {}, {}, false});
    std::uint32_t order = 0;
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        const std::span<const Volume> vols = v.get_read<Volume>();
        for (std::uint32_t row = 0; row < v.count; ++row, ++order) {
            if (!v.enabled(row)) continue;
            const auto* p = bound(vols[row].profile.id, ents[row]);
            if (!p) continue;
            const Mat4 w = Extractor::world_matrix(world, ents[row]);
            const float weight = volume_weight(vols[row], w, camera_position);
            if (weight <= 0) continue;
            entries.push_back({vols[row].priority, weight, p, order});
        }
    }
    if (stats != nullptr) { stats->volumes = order; stats->applied = static_cast<std::uint32_t>(entries.size()); }
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.priority < b.priority || (a.priority == b.priority && a.order < b.order); });
    PostSettings result;
    for (const Entry& e : entries) blend_profile(result, *e.profile, e.weight);
    const auto regions = weather::regions_at(world, camera_position);
    // Each family contributes its final share over the ordinary volume stack.
    struct Family { const VolumeProfile* profile; double share; };
    std::vector<Family> families;
    double base = 1 - regions.coverage;
    for (const auto& layer : regions.layers) {
        if (layer.weight <= 0) continue;
        const auto* p = layer.look.profile.id ? bound(layer.look.profile.id, layer.entity) : nullptr;
        if (!p) { base += layer.weight; continue; }
        auto it = std::find_if(families.begin(), families.end(), [p](const Family& f) { return f.profile == p; });
        if (it == families.end()) families.push_back({p, layer.weight});
        else it->share += layer.weight;
    }
    std::optional<PostSettings> ordinary;
    if (families.size() > 1) ordinary = result;
    for (const auto& family : families) {
        base += family.share;
        apply_profile(result, *family.profile, static_cast<float>(family.share / base), ordinary ? &*ordinary : nullptr);
    }
    if (regions.exposure != 0) {
        auto& exposure = result.color_adjustments.post_exposure;
        exposure.value += regions.exposure;
        exposure.override = true;
    }
    return result;
}

void link_post_components() noexcept {}

}  // namespace jage::renderer
