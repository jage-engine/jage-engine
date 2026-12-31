// source: w3c2026, own, manual 21 "Graph materials"

// Shader graph materials (manual chapter 21, "Graph materials"): runtime schema type, surface options and values.
#include "jage/shadergraph/material.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>

#include "jage/core/hash.hpp"
#include "jage/core/saturate.hpp"

namespace jage::shadergraph {
namespace {
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr schema::EnumEntry kSurface[] = {{"opaque", 0}, {"transparent", 1}};
constexpr schema::EnumEntry kBlend[] = {{"alpha", 0}, {"premultiply", 1}, {"additive", 2}, {"multiply", 3}};
constexpr schema::EnumEntry kFace[] = {{"both", 0}, {"back", 1}, {"front", 2}};
constexpr schema::EnumEntry kWorkflow[] = {{"specular", 0}, {"metallic", 1}};
constexpr schema::EnumEntry kZWrite[] = {{"auto", 0}, {"force_enabled", 1}, {"force_disabled", 2}};
constexpr schema::EnumEntry kZTest[] = {{"disabled", 0}, {"never", 1}, {"less", 2}, {"equal", 3}, {"less_equal", 4}, {"greater", 5}, {"not_equal", 6}, {"greater_equal", 7}, {"always", 8}};
constexpr schema::EnumEntry kStencilOp[] = {{"keep", 0}, {"zero", 1}, {"replace", 2}, {"inc_clamp", 3}, {"dec_clamp", 4}, {"invert", 5}, {"inc_wrap", 6}, {"dec_wrap", 7}};

std::mutex& registry_mutex() { static std::mutex m; return m; }
// names, docs and default bytes of runtime types live as long as the process (the registry keeps views)
std::deque<std::string>& arena() { static std::deque<std::string> a; return a; }
std::deque<std::vector<std::uint8_t>>& defaults_arena() { static std::deque<std::vector<std::uint8_t>> a; return a; }
std::string_view keep(std::string s) { arena().push_back(std::move(s)); return arena().back(); }

void register_enums() {
    static const bool once = [] {
        schema::register_enum("ShaderGraphSurfaceType", kSurface);
        schema::register_enum("ShaderGraphBlendMode", kBlend);
        schema::register_enum("ShaderGraphRenderFace", kFace);
        schema::register_enum("ShaderGraphWorkflow", kWorkflow);
        schema::register_enum("ShaderGraphZWrite", kZWrite);
        schema::register_enum("ShaderGraphZTest", kZTest);
        schema::register_enum("ShaderGraphStencilOp", kStencilOp);
        return true;
    }();
    (void)once;
}

const Value* prop(const Value& properties, std::string_view key) { return properties.type() == Type::Object ? properties.find(key) : nullptr; }
int enum_value(const Value* v, std::span<const schema::EnumEntry> entries, int fallback) {
    if (v == nullptr) return fallback;
    if (v->is_number()) return core::saturate_cast<int>(v->as_double());
    if (v->type() == Type::String) for (const schema::EnumEntry& e : entries) if (e.name == v->as_string()) return static_cast<int>(e.value);
    if (v->type() == Type::Bool) return v->as_bool() ? 1 : 0;
    return fallback;
}
bool bool_value(const Value* v, bool fallback) {
    if (v == nullptr) return fallback;
    if (v->type() == Type::Bool) return v->as_bool();
    if (v->is_number()) return v->as_double() != 0;
    return fallback;
}
}  // namespace

float srgb_to_linear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

std::string material_schema_name(std::string_view graph_reference) { return "ShaderGraph:" + std::string(graph_reference); }

std::array<float, 16> material_property_value(const Property& p, const Value& properties) {
    std::array<float, 16> v = p.value;
    if (p.type == PropertyType::Color && !p.hdr) for (int i = 0; i < 3; ++i) v[static_cast<std::size_t>(i)] = srgb_to_linear(v[static_cast<std::size_t>(i)]);
    const Value* m = prop(properties, p.reference);
    if (m == nullptr) return v;
    if (m->is_number()) v[0] = static_cast<float>(m->as_double());
    else if (m->type() == Type::Bool) v[0] = m->as_bool() ? 1.0f : 0.0f;
    else if (m->type() == Type::Array) for (std::size_t i = 0; i < m->as_array().size() && i < 16; ++i) if (m->as_array()[i].is_number()) v[i] = static_cast<float>(m->as_array()[i].as_double());
    return v;
}

namespace {
// `prop` answers a property of the material by name; the names it is asked for are the options' names.
template <typename Lookup>
MaterialOptions read_material_options(const Graph& g, const Lookup& prop) {
    const Target& t = g.target;
    MaterialOptions o;
    o.material = t.material;
    o.workflow = t.workflow;
    o.surface = t.surface;
    o.blend = t.alpha_mode;
    o.alpha_clip = t.alpha_clip;
    o.face = t.render_face;
    o.receive_shadows = t.receive_shadows;
    o.cast_shadows = t.cast_shadows;
    o.depth_normals = t.depth_normals;
    o.zwrite = t.zwrite;
    o.ztest = t.ztest;
    o.preserve_specular = t.preserve_specular;
    o.alpha_to_mask = t.alpha_to_mask;
    o.clear_coat = t.material == TargetMaterial::Lit && t.clear_coat;
    o.stencil_compare = t.stencil_compare;
    o.stencil_ref = t.stencil_ref;
    o.stencil_read_mask = t.stencil_read_mask;
    o.stencil_write_mask = t.stencil_write_mask;
    o.stencil_pass = t.stencil_pass;
    o.stencil_fail = t.stencil_fail;
    o.stencil_depth_fail = t.stencil_depth_fail;
    o.gi_albedo = t.gi_albedo;
    if (const Value* a = prop("gi_albedo"); a && a->is_number() && std::isfinite(a->as_double()))
        o.gi_albedo = static_cast<float>(std::clamp(a->as_double(), 0.0, 1.0));
    o.fog_max = (t.material == TargetMaterial::Lit) ? std::clamp(t.fog_max, 0.0f, 1.0f) : 1.0f;
    o.subsurface = (t.material == TargetMaterial::Lit) ? t.subsurface : SubsurfaceMode::None;
    auto pick = [&](std::string_view a, std::string_view b = {}, std::string_view c = {}) -> const Value* {
        if (const Value* v = prop(a)) return v;
        if (!b.empty()) if (const Value* v = prop(b)) return v;
        if (!c.empty()) if (const Value* v = prop(c)) return v;
        return nullptr;
    };
    auto u8_value = [](const Value* v, std::uint8_t fallback) -> std::uint8_t {
        if (v == nullptr || !v->is_number()) return fallback;
        return static_cast<std::uint8_t>(std::clamp(core::saturate_cast<int>(v->as_double()), 0, 255));
    };
    // stencil overrides apply even when allow_material_override is false so materials sharing one graph can mark or test stencil
    o.stencil_compare = static_cast<StencilCompare>(std::clamp(enum_value(pick("stencil_compare", "_StencilComp"), kZTest, static_cast<int>(o.stencil_compare)), 0, 8));
    o.stencil_ref = u8_value(pick("stencil_ref", "_StencilRef", "_Stencil"), o.stencil_ref);
    o.stencil_read_mask = u8_value(pick("stencil_read_mask", "_StencilReadMask"), o.stencil_read_mask);
    o.stencil_write_mask = u8_value(pick("stencil_write_mask", "_StencilWriteMask"), o.stencil_write_mask);
    o.stencil_pass = static_cast<StencilOp>(std::clamp(enum_value(pick("stencil_pass", "_StencilPass", "_StencilOp"), kStencilOp, static_cast<int>(o.stencil_pass)), 0, 7));
    o.stencil_fail = static_cast<StencilOp>(std::clamp(enum_value(pick("stencil_fail", "_StencilFail"), kStencilOp, static_cast<int>(o.stencil_fail)), 0, 7));
    o.stencil_depth_fail = static_cast<StencilOp>(std::clamp(enum_value(pick("stencil_depth_fail", "_StencilZFail"), kStencilOp, static_cast<int>(o.stencil_depth_fail)), 0, 7));
    if (t.material == TargetMaterial::Lit) {
        if (const Value* fm = prop("fog_max"); fm != nullptr && fm->is_number() && std::isfinite(fm->as_double())) {
            o.fog_max = std::clamp(static_cast<float>(fm->as_double()), 0.0f, 1.0f);
        }
        if (t.subsurface == SubsurfaceMode::Skin || t.subsurface == SubsurfaceMode::Transmission) {
            if (const Value* dp = prop("diffusion_profile"); dp != nullptr && dp->type() == Type::String) o.diffusion_profile = dp->as_string();
            if (t.subsurface == SubsurfaceMode::Skin) {
                if (const Value* ls = prop("skin_lobe_sharp"); ls != nullptr && ls->is_number() && std::isfinite(ls->as_double()))
                    o.skin_lobe_sharp = std::clamp(static_cast<float>(ls->as_double()), 0.1f, 2.0f);
                if (const Value* lb = prop("skin_lobe_broad"); lb != nullptr && lb->is_number() && std::isfinite(lb->as_double()))
                    o.skin_lobe_broad = std::clamp(static_cast<float>(lb->as_double()), 0.1f, 2.0f);
                if (const Value* lm = prop("skin_lobe_mix"); lm != nullptr && lm->is_number() && std::isfinite(lm->as_double()))
                    o.skin_lobe_mix = std::clamp(static_cast<float>(lm->as_double()), 0.0f, 1.0f);
            }
        }
    }
    if (!t.allow_material_override) return o;
    o.workflow = static_cast<Workflow>(enum_value(prop("_WorkflowMode"), kWorkflow, static_cast<int>(o.workflow)));
    o.surface = static_cast<SurfaceType>(enum_value(prop("_Surface"), kSurface, static_cast<int>(o.surface)));
    o.blend = static_cast<AlphaMode>(enum_value(prop("_Blend"), kBlend, static_cast<int>(o.blend)));
    o.alpha_clip = bool_value(prop("_AlphaClip"), o.alpha_clip);
    o.face = static_cast<RenderFace>(enum_value(prop("_Cull"), kFace, static_cast<int>(o.face)));
    o.receive_shadows = bool_value(prop("_ReceiveShadows"), o.receive_shadows);
    o.cast_shadows = bool_value(prop("_CastShadows"), o.cast_shadows);
    o.zwrite = static_cast<ZWriteControl>(enum_value(prop("_ZWriteControl"), kZWrite, static_cast<int>(o.zwrite)));
    o.ztest = static_cast<ZTest>(enum_value(prop("_ZTest"), kZTest, static_cast<int>(o.ztest)));
    o.preserve_specular = bool_value(prop("_BlendModePreserveSpecular"), o.preserve_specular);
    o.alpha_to_mask = bool_value(prop("_AlphaToMask"), o.alpha_to_mask);
    return o;
}
}  // namespace

MaterialOptions material_options(const Graph& g, const Value& properties) {
    return read_material_options(g, [&](std::string_view key) { return prop(properties, key); });
}

std::vector<std::string_view> material_option_names() {
    std::vector<std::string_view> names;
    Graph every;  // a target whose material may set every option
    every.target.material = TargetMaterial::Lit;
    every.target.subsurface = SubsurfaceMode::Skin;
    every.target.allow_material_override = true;
    (void)read_material_options(every, [&](std::string_view key) -> const Value* { names.push_back(key); return nullptr; });
    return names;
}

std::map<std::string, int> material_keywords(const Graph& g, const Value& properties) {
    std::map<std::string, int> out;
    for (const Keyword& k : g.keywords) {
        const Value* v = prop(properties, k.reference);
        int value = k.value;
        if (v != nullptr && v->type() == Type::Bool) value = v->as_bool() ? 1 : 0;
        else if (v != nullptr && v->is_number()) value = core::saturate_cast<int>(v->as_double());
        else if (v != nullptr && v->type() == Type::String) for (std::size_t i = 0; i < k.entries.size(); ++i) if (k.entries[i].reference == v->as_string() || k.entries[i].name == v->as_string()) value = static_cast<int>(i);
        if (k.kind == KeywordKind::Boolean) value = value != 0 ? 1 : 0;
        else value = std::max(0, std::min(value, static_cast<int>(k.entries.size()) - 1));
        out[k.reference] = value;
    }
    return out;
}

const schema::Type* register_material_schema(const Graph& g, std::string_view graph_reference) {
    register_enums();
    std::lock_guard lock(registry_mutex());
    schema::Type t;
    t.name = keep(material_schema_name(graph_reference));
    t.hash = core::fnv1a64(t.name);
    t.version = 1;
    t.align = 4;
    t.is_component = false;
    std::vector<std::uint8_t> bytes;
    auto field = [&](std::string_view name, schema::Kind kind, std::uint32_t size, std::string_view doc) -> schema::Field& {
        const std::uint32_t offset = static_cast<std::uint32_t>((bytes.size() + 3) / 4 * 4);
        bytes.resize(offset + std::max(size, 4u), 0);
        schema::Field f;
        f.name = keep(std::string(name));
        f.kind = kind;
        f.offset = offset;
        f.size = size;
        f.doc = keep(std::string(doc));
        t.fields.push_back(f);
        return t.fields.back();
    };
    auto put = [&](const schema::Field& f, const float* v, std::size_t n) { std::memcpy(bytes.data() + f.offset, v, n * sizeof(float)); };
    for (const Property& p : g.properties) {
        if (!p.exposed || p.declaration == Declaration::Global) continue;  // Global properties are the renderer's (set_global_*), not the material's
        const std::array<float, 16> v = material_property_value(p, Value(Object{}));
        switch (p.type) {
            case PropertyType::Float: {
                schema::Field& f = field(p.reference, schema::Kind::F32, 4, p.name);
                if (p.float_mode == FloatMode::Slider) { f.min = static_cast<double>(p.range_min); f.max = static_cast<double>(p.range_max); f.has_min = f.has_max = true; }
                put(f, v.data(), 1);
                break;
            }
            case PropertyType::Vector2: { const schema::Field& f = field(p.reference, schema::Kind::Vec2, 8, p.name); put(f, v.data(), 2); break; }
            case PropertyType::Vector3: { const schema::Field& f = field(p.reference, schema::Kind::Vec3, 12, p.name); put(f, v.data(), 3); break; }
            case PropertyType::Vector4: { const schema::Field& f = field(p.reference, schema::Kind::Vec4, 16, p.name); put(f, v.data(), 4); break; }
            case PropertyType::Color: { const schema::Field& f = field(p.reference, schema::Kind::Color, 16, p.name + (p.hdr ? " (HDR, linear)" : " (linear)")); put(f, v.data(), 4); break; }
            case PropertyType::Boolean: { const schema::Field& f = field(p.reference, schema::Kind::Bool, 1, p.name); bytes[f.offset] = v[0] != 0 ? 1 : 0; break; }
            case PropertyType::Texture2D: case PropertyType::Texture2DArray: case PropertyType::Texture3D: case PropertyType::Cubemap:
                if (p.use_tiling_offset) { const float st[4] = {1, 1, 0, 0}; const schema::Field& f = field(p.reference + "_ST", schema::Kind::Vec4, 16, p.name + ": tiling (xy) and offset (zw)"); put(f, st, 4); }
                break;
            default: break;
        }
    }
    {
        schema::Field& f = field("gi_albedo", schema::Kind::F32, 4, "clipmap diffuse reflectance without a base colour (0..1)");
        f.min = 0; f.max = 1; f.has_min = f.has_max = true;
        put(f, &g.target.gi_albedo, 1);
    }
    if (g.target.material == TargetMaterial::Lit) {
        schema::Field& f = field("fog_max", schema::Kind::F32, 4, "maximum fog opacity applied in sg_forward_lit (0..1; 1 = uncapped)");
        f.min = 0.0; f.max = 1.0; f.has_min = f.has_max = true;
        const float fm = std::clamp(g.target.fog_max, 0.0f, 1.0f);
        put(f, &fm, 1);
    }
    if (g.target.material == TargetMaterial::Lit && (g.target.subsurface == SubsurfaceMode::Skin || g.target.subsurface == SubsurfaceMode::Transmission)) {
        (void)field("diffusion_profile", schema::Kind::StringId, static_cast<std::uint32_t>(sizeof(schema::StringId)), "diffusion profile asset path (profiles/<name>.diffusion.json)");
        if (g.target.subsurface == SubsurfaceMode::Skin) {
            schema::Field& fs = field("skin_lobe_sharp", schema::Kind::F32, 4, "sharp skin specular roughness multiplier (0.1 to 2)");
            fs.min = 0.1; fs.max = 2.0; fs.has_min = fs.has_max = true;
            const float sharp = 0.75f; put(fs, &sharp, 1);
            schema::Field& fb = field("skin_lobe_broad", schema::Kind::F32, 4, "broad skin specular roughness multiplier (0.1 to 2)");
            fb.min = 0.1; fb.max = 2.0; fb.has_min = fb.has_max = true;
            const float broad = 1.25f; put(fb, &broad, 1);
            schema::Field& fm = field("skin_lobe_mix", schema::Kind::F32, 4, "blend weight toward the sharp skin specular lobe (0 to 1)");
            fm.min = 0.0; fm.max = 1.0; fm.has_min = fm.has_max = true;
            const float mix = 0.15f; put(fm, &mix, 1);
        }
    }
    for (const Keyword& k : g.keywords) {
        if (!k.exposed || k.scope == KeywordScope::Global || k.definition == KeywordDefinition::Predefined || k.reference == "gi_albedo" || k.reference == "fog_max") continue;  // global and predefined keywords are the renderer's
        if (k.kind == KeywordKind::Boolean) { const schema::Field& f = field(k.reference, schema::Kind::Bool, 1, k.name + " (keyword)"); bytes[f.offset] = k.value != 0 ? 1 : 0; }
        else {
            schema::Field& f = field(k.reference, schema::Kind::U32, 4, k.name + " (keyword: the entry index)");
            f.min = 0; f.max = static_cast<double>(std::max<std::size_t>(1, k.entries.size()) - 1); f.has_min = f.has_max = true;
            const std::uint32_t value = static_cast<std::uint32_t>(std::max(0, k.value));
            std::memcpy(bytes.data() + f.offset, &value, 4);
        }
    }
    if (g.target.allow_material_override) {
        const Target& tg = g.target;
        auto en = [&](std::string_view name, std::string_view type, int value, std::string_view doc) {
            schema::Field& f = field(name, schema::Kind::Enum, 1, doc);
            f.type = core::fnv1a64(type);
            bytes[f.offset] = static_cast<std::uint8_t>(value);
        };
        auto bo = [&](std::string_view name, bool value, std::string_view doc) { const schema::Field& f = field(name, schema::Kind::Bool, 1, doc); bytes[f.offset] = value ? 1 : 0; };
        if (tg.material == TargetMaterial::Lit) en("_WorkflowMode", "ShaderGraphWorkflow", static_cast<int>(tg.workflow), "Lit: metallic or specular workflow");
        en("_Surface", "ShaderGraphSurfaceType", static_cast<int>(tg.surface), "opaque or transparent");
        en("_Blend", "ShaderGraphBlendMode", static_cast<int>(tg.alpha_mode), "transparent blending");
        bo("_AlphaClip", tg.alpha_clip, "alpha clipping against the Alpha Clip Threshold block");
        en("_Cull", "ShaderGraphRenderFace", static_cast<int>(tg.render_face), "render face");
        if (tg.material == TargetMaterial::Lit) bo("_ReceiveShadows", tg.receive_shadows, "receives shadows");
        bo("_CastShadows", tg.cast_shadows, "casts shadows");
        en("_ZWriteControl", "ShaderGraphZWrite", static_cast<int>(tg.zwrite), "depth write: auto (opaque writes), forced on or off");
        en("_ZTest", "ShaderGraphZTest", static_cast<int>(tg.ztest), "depth test");
        if (tg.material == TargetMaterial::Lit) bo("_BlendModePreserveSpecular", tg.preserve_specular, "transparent alpha and additive keep the specular unfaded by alpha");
        bo("_AlphaToMask", tg.alpha_to_mask, "alpha to coverage with MSAA");
        en("stencil_compare", "ShaderGraphZTest", static_cast<int>(tg.stencil_compare), "stencil comparison function; disabled turns stencil off");
        auto byte_f = [&](std::string_view name, std::uint8_t value, std::string_view doc) {
            schema::Field& f = field(name, schema::Kind::U8, 1, doc);
            f.min = 0; f.max = 255; f.has_min = f.has_max = true;
            bytes[f.offset] = value;
        };
        byte_f("stencil_ref", tg.stencil_ref, "stencil reference value (0 to 255)");
        byte_f("stencil_read_mask", tg.stencil_read_mask, "stencil read mask (0 to 255)");
        byte_f("stencil_write_mask", tg.stencil_write_mask, "stencil write mask (0 to 255)");
        en("stencil_pass", "ShaderGraphStencilOp", static_cast<int>(tg.stencil_pass), "stencil operation when stencil and depth pass");
        en("stencil_fail", "ShaderGraphStencilOp", static_cast<int>(tg.stencil_fail), "stencil operation when stencil fails");
        en("stencil_depth_fail", "ShaderGraphStencilOp", static_cast<int>(tg.stencil_depth_fail), "stencil operation when stencil passes and depth fails");
    }
    t.size = static_cast<std::uint32_t>(std::max<std::size_t>(4, (bytes.size() + 3) / 4 * 4));
    bytes.resize(t.size, 0);
    defaults_arena().push_back(std::move(bytes));
    t.defaults = defaults_arena().back().data();
    t.trivial = true;
    schema::register_type(std::move(t));
    return schema::find_type(material_schema_name(graph_reference));
}

Value default_material(const Graph& g, std::string_view graph_reference, std::string_view name) {
    const schema::Type* t = register_material_schema(g, graph_reference);
    Object o;
    o.emplace_back("format", Value("jage-material"));
    o.emplace_back("version", Value(2));
    o.emplace_back("name", Value(std::string(name)));
    o.emplace_back("shader", Value("ShaderGraph"));
    o.emplace_back("graph", Value(std::string(graph_reference)));
    o.emplace_back("schema", Value(material_schema_name(graph_reference)));
    Value props = t != nullptr ? schema::to_json(*t, t->defaults) : Value(Object{});
    if (props.type() == Type::Object) {
        const bool omit_stencil = g.target.stencil_compare == StencilCompare::Disabled && g.target.stencil_pass == StencilOp::Keep && g.target.stencil_fail == StencilOp::Keep && g.target.stencil_depth_fail == StencilOp::Keep;
        const bool omit_fog_max = g.target.fog_max == 1.0f;
        if (omit_stencil || omit_fog_max || g.target.gi_albedo == 0.5f) {
            Object filtered;
            for (auto& [k, v] : props.as_object()) {
                if (omit_stencil && (k == "stencil_compare" || k == "stencil_ref" || k == "stencil_read_mask" || k == "stencil_write_mask" || k == "stencil_pass" || k == "stencil_fail" || k == "stencil_depth_fail")) continue;
                if (g.target.gi_albedo == 0.5f && k == "gi_albedo") continue;
                if (omit_fog_max && k == "fog_max") continue;
                filtered.emplace_back(std::move(k), std::move(v));
            }
            props = Value(std::move(filtered));
        }
    }
    o.emplace_back("properties", std::move(props));
    o.emplace_back("textures", Value(Object{}));
    return Value(std::move(o));
}

}  // namespace jage::shadergraph
