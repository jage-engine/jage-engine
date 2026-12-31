// source: own, manual 15 "Decals"

// Decals, the CPU half.

#include "jage/renderer/decals.hpp"
#include "jage/renderer/derived_textures.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <numbers>
#include <numeric>

#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/shaders/compiler.hpp"

#include "material_slots.hpp"

namespace jage::renderer {
using core::json::Object;
using core::json::Value;

namespace {
template <typename E>
bool read_enum(const Value* v, std::initializer_list<const char*> names, E& out) {
    if (v == nullptr) return true;
    if (v->type() == core::json::Type::String) {
        int i = 0;
        for (const char* n : names) { if (v->as_string() == n) { out = static_cast<E>(i); return true; } ++i; }
        return false;
    }
    if (!v->is_number()) return false;
    const int i = core::saturate_cast<int>(v->as_double());
    if (i < 0 || i >= static_cast<int>(names.size())) return false;
    out = static_cast<E>(i);
    return true;
}
bool read_bool(const Value* v, bool& out) {
    if (v == nullptr) return true;
    if (v->type() == core::json::Type::Bool) { out = v->as_bool(); return true; }
    if (v->is_number()) { out = v->as_double() != 0; return true; }
    return false;
}
float column_length(const Mat4& m, int col) noexcept { return std::sqrt(m.at(0, col) * m.at(0, col) + m.at(1, col) * m.at(1, col) + m.at(2, col) * m.at(2, col)); }
}  // namespace

DecalTechnique decal_technique(const DecalSettings& s, bool low_profile) noexcept {
    if (s.technique == DecalSettings::Technique::DBuffer) return DecalTechnique::DBuffer;
    if (s.technique == DecalSettings::Technique::ScreenSpace) return DecalTechnique::ScreenSpace;
    return low_profile ? DecalTechnique::ScreenSpace : DecalTechnique::DBuffer;
}

bool decal_settings_from_json(const Value& v, DecalSettings& s, std::string& error) {
    if (v.type() != core::json::Type::Object) { error = "settings are not an object"; return false; }
    if (!read_enum(v.find("technique"), {"Automatic", "DBuffer", "ScreenSpace"}, s.technique)) { error = "technique"; return false; }
    if (!read_enum(v.find("surfaceData"), {"Albedo", "AlbedoNormal", "AlbedoNormalMAOS"}, s.surface_data)) { error = "surfaceData"; return false; }
    if (!read_enum(v.find("normalBlend"), {"Low", "Medium", "High"}, s.normal_blend)) { error = "normalBlend"; return false; }
    if (!read_bool(v.find("decalLayers"), s.decal_layers)) { error = "decalLayers"; return false; }
    if (const Value* x = v.find("maxDrawDistance")) { if (!x->is_number()) { error = "maxDrawDistance"; return false; } s.max_draw_distance = static_cast<float>(x->as_double()); }
    for (const auto& [key, value] : v.as_object()) {
        (void)value;
        if (key != "technique" && key != "surfaceData" && key != "normalBlend" && key != "decalLayers" && key != "maxDrawDistance") { error = "unknown setting " + key; return false; }
    }
    return true;
}

Value decal_settings_to_json(const DecalSettings& s) {
    static const char* const techniques[] = {"Automatic", "DBuffer", "ScreenSpace"};
    static const char* const surface[] = {"Albedo", "AlbedoNormal", "AlbedoNormalMAOS"};
    static const char* const blend[] = {"Low", "Medium", "High"};
    Object o;
    o.emplace_back("technique", Value(techniques[static_cast<int>(s.technique)]));
    o.emplace_back("maxDrawDistance", Value(static_cast<double>(s.max_draw_distance)));
    o.emplace_back("decalLayers", Value(s.decal_layers));
    o.emplace_back("surfaceData", Value(surface[static_cast<int>(s.surface_data)]));
    o.emplace_back("normalBlend", Value(blend[static_cast<int>(s.normal_blend)]));
    return Value(std::move(o));
}

DecalFeature::DecalFeature(DecalSettings s) : settings_(s), low_forms_(shaders::profile_rules(shaders::default_profile()).low_variant) {}
DecalTechnique DecalFeature::technique() const noexcept { return decal_technique(settings_, low_forms_); }
RenderPassEvent DecalFeature::event() const noexcept { return technique() == DecalTechnique::DBuffer ? RenderPassEvent::AfterRenderingPrePasses : RenderPassEvent::AfterRenderingOpaques; }
bool DecalFeature::requires_depth_normals() const noexcept { return technique() == DecalTechnique::DBuffer || settings_.decal_layers; }
bool DecalFeature::writes_camera_color() const noexcept { return technique() == DecalTechnique::ScreenSpace; }
void DecalFeature::prepare(Renderer& renderer, const RenderSettings& settings) {
    low_forms_ = renderer.low_forms(settings);
    renderer.prepare_decals(settings_, technique(), settings);
    meshes_ = renderer.stats().decal_meshes > 0;
    screen_space_ = renderer.decal_screen_space_frame();
}
void DecalFeature::record(FeatureFrame& frame) { frame.renderer.record_decals(frame); }
void QueuedDecalFeature::prepare(Renderer& renderer, const RenderSettings& settings) {
    renderer.prepare_queued_decals(settings);
    drawing_ = renderer.queued_decals_frame();
}
void QueuedDecalFeature::record(FeatureFrame& frame) { frame.renderer.record_queued_decals(frame); }
std::uint32_t Renderer::bound_decal_material(std::uint64_t asset_id) const noexcept {
    const auto it = decal_material_binding_.find(asset_id);
    return it == decal_material_binding_.end() ? 0xFFFFFFFFu : it->second;
}
std::uint32_t decal_screen_space_variant(const RenderSettings& settings) noexcept { return (settings.shadow_filter == 0 ? 1u : settings.shadow_filter == 1 ? 2u : 0u) | (settings.reflection_probe_blending ? 4u : 0u) | (settings.shadow_straight_edges && settings.shadow_filter > 1 ? kDecalStraightEdges : 0u); }
void DecalFeature::census(Renderer& renderer, const RenderSettings& settings, FeatureCensus& scene) {
    low_forms_ = renderer.low_forms(settings);
    scene.rendering_layers = scene.rendering_layers || settings_.decal_layers;
    const DecalTechnique tech = technique();
    // the decal buffer stages exist from the start; the opaques then read the buffers in entries of their own
    if (tech == DecalTechnique::DBuffer) {
        scene.decal_buffers = true;
    } else {
        renderer.ask_screen_space_decals(settings, true);
    }
    renderer.flush_census_shaders();
    renderer.census_decals(settings_, tech, settings);
}

DecalBox decal_box(const DecalProjector& p, const Mat4& world) noexcept {
    // the entity's frame: rotation and translation, with the transform's scale only for InheritFromHierarchy
    Mat4 frame = world;
    if (p.scale_mode == DecalScaleMode::ScaleInvariant) {
        for (int col = 0; col < 3; ++col) {
            const float l = column_length(world, col);
            for (int row = 0; row < 3; ++row) frame.at(row, col) = l > 0 ? world.at(row, col) / l : (row == col ? 1.0f : 0.0f);
        }
    }
    DecalBox b;
    b.box_to_world = frame * Mat4::translation(p.pivot.x, p.pivot.y, p.pivot.z) * Mat4::scale(p.size.x, p.size.y, p.size.z);
    b.world_to_box = b.box_to_world.inverse();
    b.centre = b.box_to_world.transform_point({0, 0, 0});
    const float sx = column_length(b.box_to_world, 0), sy = column_length(b.box_to_world, 1), sz = column_length(b.box_to_world, 2);
    b.radius = 0.5f * std::sqrt(sx * sx + sy * sy + sz * sz);
    return b;
}

float decal_distance_fade(float camera_distance, const DecalProjector& p, float max_draw_distance) noexcept {
    const float end = std::min(p.draw_distance, max_draw_distance);
    if (end <= 0 || camera_distance >= end) return 0;
    const float start = end * std::clamp(p.start_fade, 0.0f, 1.0f);
    if (camera_distance <= start) return 1;
    return (end - camera_distance) / (end - start);
}

float decal_distance_fade(const DecalProjector& p, float, float camera_distance, float max_draw_distance) noexcept {
    return decal_distance_fade(camera_distance, p, max_draw_distance);
}

DecalAngleFade decal_angle_fade(float start_degrees, float end_degrees) noexcept {
    constexpr float radians = std::numbers::pi_v<float> / 180.0f;
    const float start = std::clamp(start_degrees, 0.0f, 180.0f);
    const float end = std::clamp(end_degrees, 0.0f, 180.0f);
    if (end <= start) return {};
    const float width = std::max((end - start) * radians, std::numeric_limits<float>::min());
    return {std::max(end * radians, width), 1.0f / width};
}

float decal_angle_fade_factor(const DecalAngleFade& f, float cos_theta) noexcept {
    if (f.inverse_range == 0) return 1;
    const float theta = std::acos(std::clamp(cos_theta, -1.0f, 1.0f));
    const float t = std::clamp((f.end_radians - theta) * f.inverse_range, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

GpuDecalMaterial decal_material_record(const DecalMaterialProperties& p) noexcept {
    GpuDecalMaterial m;
    m.base_color[0] = p.base_color.r; m.base_color[1] = p.base_color.g; m.base_color[2] = p.base_color.b; m.base_color[3] = p.base_color.a;
    m.emission[0] = p.emission_color.r; m.emission[1] = p.emission_color.g; m.emission[2] = p.emission_color.b; m.emission[3] = 0;
    m.normal_blend = std::clamp(p.normal_blend, 0.0f, 1.0f);
    m.normal_scale = p.normal_scale;
    m.metallic = p.metallic; m.occlusion = p.ambient_occlusion; m.smoothness = p.smoothness;
    m.maos_opacity = std::clamp(p.maos_opacity, 0.0f, 1.0f);
    m.depth_bias = p.mesh_depth_bias; m.view_bias = p.mesh_view_bias;
    m.draw_order = p.draw_order;
    if (p.affects_albedo) m.flags |= kDecalAlbedo;
    if (p.affects_normal) m.flags |= kDecalNormal;
    if (p.affects_normal_blend) m.flags |= kDecalNormalBlend;
    if (p.affects_maos) m.flags |= kDecalMAOS;
    if (p.affects_emission) m.flags |= kDecalEmission;
    if (p.angle_fade) m.flags |= kDecalAngleFade;
    if (p.mesh_bias_type == DecalMeshBiasType::ViewBias) m.flags |= kDecalViewBias;
    return m;
}

DecalMaterialStore::~DecalMaterialStore() { if (buffer_.valid()) device_.destroy(buffer_); }

std::uint32_t DecalMaterialStore::find(std::string_view key) const noexcept {
    if (key.empty()) return kNoMaterial;
    for (std::size_t i = 0; i < keys_.size(); ++i) if (keys_[i] == key) return handle_at(static_cast<std::uint32_t>(i));
    return kNoMaterial;
}

bool DecalMaterialStore::remove(std::string_view key) {
    const std::uint32_t index = live_slot(find(key));
    if (index == kNoMaterial) return false;
    keys_[index].clear();
    records_[index] = GpuDecalMaterial{};
    windows_[index] = 0;
    if (index < held_.size() && held_[index] != WindowRegistry::kAnyWindow) { registry_->drop(held_[index]); held_[index] = WindowRegistry::kAnyWindow; }
    if (index < texture_refs_.size()) texture_refs_[index] = TextureRefs{};
    dirty_ = true;
    // a new generation makes the old handles stale; a slot whose generations ran out is never taken again
    if (static_cast<std::uint32_t>(++generations_[index]) >= kGenerations) ++retired_;
    return true;
}

std::size_t DecalMaterialStore::live_count() const noexcept {
    return static_cast<std::size_t>(std::count_if(keys_.begin(), keys_.end(), [](const std::string& k) { return !k.empty(); }));
}

std::uint32_t DecalMaterialStore::add(std::string_view key, const GpuDecalMaterial& record_in) {
    GpuDecalMaterial record = record_in;
    // the material's textures in one bindless window through the registry (manual 15, "Texture windows")
    std::uint32_t* fields[] = {&record.base_map, &record.normal_map, &record.mask_map, &record.emission_map};
    std::uint32_t held = WindowRegistry::kAnyWindow;
    const std::uint32_t window = registry_->place(fields, WindowRegistry::Holder::Decal, WindowRegistry::kAnyWindow, &held);
    std::uint32_t existing = live_slot(find(key));
    if (existing == kNoMaterial) {
        for (std::size_t i = 0; i < keys_.size(); ++i)
            if (keys_[i].empty() && static_cast<std::uint32_t>(generations_[i]) < kGenerations) { existing = static_cast<std::uint32_t>(i); keys_[existing] = std::string(key); break; }
    }
    if (existing == kNoMaterial && records_.size() >= kSlotMask) {
        if (held != WindowRegistry::kAnyWindow) registry_->drop(held);
        core::emit(core::Severity::Error, "renderer", "decal material " + std::string(key) + " is not added: the decal material store holds " + std::to_string(kSlotMask) + " slots");
        return kNoMaterial;
    }
    const std::uint32_t index = existing != kNoMaterial ? existing : static_cast<std::uint32_t>(records_.size());
    if (existing == kNoMaterial) { records_.push_back(record); generations_.push_back(0); windows_.push_back(window); keys_.emplace_back(key); texture_refs_.emplace_back(); }
    else { records_[index] = record; windows_[index] = window; }
    if (held_.size() < records_.size()) held_.resize(records_.size(), WindowRegistry::kAnyWindow);
    const std::uint32_t old = held_[index];
    held_[index] = held;
    if (old != WindowRegistry::kAnyWindow) registry_->drop(old);
    dirty_ = true;
    return handle_at(index);
}

void DecalMaterialStore::set_texture_refs(std::uint32_t handle, TextureRefs refs) {
    const std::uint32_t index = slot_of(handle);
    if (index >= records_.size()) return;
    if (texture_refs_.size() < records_.size()) texture_refs_.resize(records_.size());
    texture_refs_[index] = std::move(refs);
}

void DecalMaterialStore::refresh_texture(std::string_view key, TextureStore& textures) {
    if (key.empty()) return;
    const std::uint32_t found = textures.find(key);
    const bool premul = found != 0 && textures.premultiplied(key);
    const bool has_sampler = found != 0 && textures.has_sampler_settings(key);
    const std::uint32_t sampler_idx = has_sampler ? textures.material_sampler(textures.sampler_settings(key), key) : 0u;
    for (std::size_t i = 0; i < records_.size() && i < texture_refs_.size(); ++i) {
        if (keys_[i].empty()) continue;
        const TextureRefs& refs = texture_refs_[i];
        if (refs.base != key && refs.normal != key && refs.mask != key && refs.emission != key) continue;
        GpuDecalMaterial rec = records_[i];
        if (refs.base == key) {
            rec.base_map = found;
            if (has_sampler) rec.base_sampler = sampler_idx;
            if (premul) rec.flags |= kDecalBaseMapPremultiplied;
            else rec.flags &= ~kDecalBaseMapPremultiplied;
        }
        if (refs.normal == key) { rec.normal_map = found; if (has_sampler) rec.normal_sampler = sampler_idx; }
        if (refs.mask == key) { rec.mask_map = found; if (has_sampler) rec.mask_sampler = sampler_idx; }
        if (refs.emission == key) {
            rec.emission_map = found;
            if (has_sampler) rec.emission_sampler = sampler_idx;
            if (premul) rec.flags |= kDecalEmissionMapPremultiplied;
            else rec.flags &= ~kDecalEmissionMapPremultiplied;
        }
        const std::string mat_key = keys_[i];
        (void)add(mat_key, rec);
    }
}

std::vector<std::uint32_t> DecalMaterialStore::sampler_indices() const {
    std::vector<std::uint32_t> out;
    for (const GpuDecalMaterial& r : records_) for (const std::uint32_t s : {r.base_sampler, r.normal_sampler, r.mask_sampler, r.emission_sampler}) out.push_back(s);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void DecalMaterialStore::remap_samplers(std::span<const std::array<std::uint32_t, 2>> remap) {
    if (remap.empty()) return;
    for (GpuDecalMaterial& r : records_)
        for (std::uint32_t* f : {&r.base_sampler, &r.normal_sampler, &r.mask_sampler, &r.emission_sampler})
            for (const auto& [from, to] : remap) if (*f == from) { *f = to; break; }
    dirty_ = true;
}

rhi::BufferHandle DecalMaterialStore::constant_buffer() {
    if (!dirty_ && buffer_.valid()) return buffer_;
    if (buffer_.valid()) device_.destroy(buffer_);
    static_assert(sizeof(GpuDecalMaterial) <= kStride, "a decal material fits its constant-buffer slot");
    std::vector<std::uint8_t> bytes(std::max<std::size_t>(1, records_.size()) * kStride, 0);
    for (std::size_t i = 0; i < records_.size(); ++i) std::memcpy(bytes.data() + i * kStride, &records_[i], sizeof(GpuDecalMaterial));
    rhi::BufferDesc bd;
    bd.size = bytes.size();
    bd.usage = rhi::BufferUsage::Constant;
    bd.memory = rhi::MemoryKind::Upload;
    bd.name = "decal-materials";
    buffer_ = device_.create_buffer(bd, bytes);
    dirty_ = false;
    return buffer_;
}

std::uint32_t add_decal_material_asset(DecalMaterialStore& materials, TextureStore& textures, std::string_view key, const MaterialAsset& asset, const MaterialTextureLoader& load, std::vector<std::string>& issues, const MaterialTextureImportLoader& load_import, const MaterialAssetMissing& on_missing) {
    GpuDecalMaterial record = decal_material_record(asset.decal);
    if (!asset.lying_snow) record.flags |= kDecalNoSnow;
    // Each map uses its texture's sampler or the default import settings.
    auto sampler = [&](const MaterialTextureSlot& slot) -> std::uint32_t {
        const std::string property(slot.name);
        const auto it = asset.textures.find(property);
        MaterialTextureImport imp;
        if (it != asset.textures.end() && !it->second.empty() && load_import) (void)load_import(it->second, imp);
        return textures.material_sampler(imp.sampler, it != asset.textures.end() && !it->second.empty() ? std::string_view(it->second) : std::string_view(property));
    };
    // the texture of a slot: sRGB colour (Base_Map, Emission_Map), linear data, the mip chain of its import settings
    auto texture = [&](const MaterialTextureSlot& slot) -> std::uint32_t {
        const std::string property(slot.name);
        const auto it = asset.textures.find(property);
        if (it == asset.textures.end() || it->second.empty()) return 0;
        std::string store_key;
        if (const std::uint32_t existing = find_material_texture(textures, it->second, 4, store_key)) return existing;
        MaterialTextureImport imp;
        const bool has_imp = load_import && load_import(it->second, imp);
        const MaterialTextureSpec spec = resolve_material_texture_spec(MaterialFamily::Decal, property, has_imp ? &imp : nullptr);
        const bool is_normal = spec.role == assets::TextureRole::Normal;
        bool pack_error = false;
        std::string derr;
        const TextureBinding bind = texture_binding(spec);
        if (const std::uint32_t derived = add_derived_texture(textures, it->second, spec.srgb, bind.role == assets::TextureRole::Normal, bind.rgb_normal, true, pack_error, derr, bind.role == assets::TextureRole::Height, store_key)) return derived;
        if (pack_error) { issues.push_back(property + ": " + derr); return 0; }
        assets::Image img;
        std::string why;
        if (!load || !load(it->second, img)) { if (on_missing) on_missing(property, it->second); issues.push_back(property + ": texture " + it->second + " did not load"); return 0; }
        if (!prepare_material_image(img, spec.srgb, spec.role, imp.compression, property, it->second, why, is_normal)) { issues.push_back(std::move(why)); return 0; }
        imp.mips.edge_u = imp.sampler.wrap_u; imp.mips.edge_v = imp.sampler.wrap_v;  // the filter's edges are the wrap modes
        const assets::MipBuildScope mip_scope(assets::MipBuildCause::AssetBind);
        const std::vector<assets::Image> chain = assets::build_mips(img, is_normal ? assets::TextureRole::Normal : assets::TextureRole::Color, imp.max_size, imp.mips);
        return textures.add_mips(store_key, chain);
    };
    static constexpr const MaterialTextureSlot& kBase = texture_slot("Base_Map", MaterialFamily::Decal);
    static constexpr const MaterialTextureSlot& kNormal = texture_slot("Normal_Map", MaterialFamily::Decal);
    static constexpr const MaterialTextureSlot& kMask = texture_slot("Mask_Map", MaterialFamily::Decal);
    static constexpr const MaterialTextureSlot& kEmission = texture_slot("Emission_Map", MaterialFamily::Decal);
    record.base_map = texture(kBase);
    record.normal_map = texture(kNormal);
    record.mask_map = texture(kMask);
    record.emission_map = texture(kEmission);
    auto ref_of = [&](const MaterialTextureSlot& slot) -> std::string {
        const auto it = asset.textures.find(std::string(slot.name));
        return it != asset.textures.end() ? it->second : std::string();
    };
    DecalMaterialStore::TextureRefs refs{ref_of(kBase), ref_of(kNormal), ref_of(kMask), ref_of(kEmission)};
    if (record.base_map != 0 && !refs.base.empty() && textures.premultiplied(refs.base)) record.flags |= kDecalBaseMapPremultiplied;
    if (record.emission_map != 0 && !refs.emission.empty() && textures.premultiplied(refs.emission)) record.flags |= kDecalEmissionMapPremultiplied;
    record.base_sampler = sampler(kBase);
    record.normal_sampler = sampler(kNormal);
    record.mask_sampler = sampler(kMask);
    record.emission_sampler = sampler(kEmission);
    for (const auto& [property, reference] : asset.textures)
        if (find_texture_slot(MaterialFamily::Decal, property) == nullptr) issues.push_back(property + ": not a texture of the Decal shader");
    const std::uint32_t index = materials.add(key, record);
    materials.set_texture_refs(index, std::move(refs));
    return index;
}

std::vector<std::uint32_t> decal_draw_order(std::span<const DecalSortKey> keys) {
    std::vector<std::uint32_t> order(keys.size());
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
        const DecalSortKey& x = keys[a];
        const DecalSortKey& y = keys[b];
        if (x.draw_order != y.draw_order) return x.draw_order < y.draw_order;
        if (x.material != y.material) return x.material < y.material;
        return x.entity < y.entity;
    });
    return order;
}

Value decal_projector_to_json(const DecalProjector& p) {
    const schema::Type* t = schema::find_type("DecalProjector");
    return t != nullptr ? schema::to_json(*t, &p) : Value(Object{});
}

namespace {
const FeatureRegistration kDecal{"Decal", [](const Value& d, std::string_view, std::string& error) -> std::unique_ptr<RendererFeature> {
    DecalSettings s;
    const Value* settings = d.find("settings");
    if (settings != nullptr && !decal_settings_from_json(*settings, s, error)) { error = "Decal: bad " + error; return nullptr; }
    return std::make_unique<DecalFeature>(s);
}};
}  // namespace

}  // namespace jage::renderer
