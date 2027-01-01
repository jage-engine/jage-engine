#include "impostor_source.hpp"
// source: brucks2018, reed2013, own, manual 15 "Impostors"

// Impostors: upload of a bake, bake inputs, derived Impostor components, `jage impostor`, the scene and probes.
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/derived_textures.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "jage/assets/model_material.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/progress.hpp"
#include "jage/core/work.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/group_impostor.hpp"
#include "jage/renderer/impostor_preview.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"
#include "jage/shaders/compiler.hpp"
#include "material_slots.hpp"

namespace jage::renderer {

constinit core::Registry<ImpostorSource> impostor_sources{"impostor sources", "renderer", [](const ImpostorSource& source) noexcept { return source.name; }};

// ---- the renderer's side ----------------------------------------------------------------

std::uint32_t Renderer::add_impostor(std::string_view key, const assets::ImpostorBlob& blob, const GpuMaterial* source) {
    assets::ImpostorTextures textures;
    std::string error;
    if (!assets::encode_impostor_textures(blob, shaders::default_profile(), textures, error)) { core::emit(core::Severity::Error, "renderer", "impostor " + std::string(key) + ": " + error); return 0xFFFFFFFFu; }
    return add_impostor(key, blob, textures, source);
}

void Renderer::bind_impostor(std::uint64_t impostor_key, std::uint32_t material) {
    impostor_binding_[impostor_key] = material;
    if (const GpuMaterial* m = materials_->record(material); m != nullptr) impostor_spheres_[impostor_key] = {m->tiling_offset[0], m->tiling_offset[1], m->tiling_offset[2], m->tiling_offset[3]};
    ++impostor_serial_;
    ++binding_serial_;
}

void Renderer::unbind_impostor(std::uint64_t impostor_key) {
    if (impostor_binding_.erase(impostor_key) == 0) return;
    impostor_spheres_.erase(impostor_key);
    ++impostor_serial_;
    ++binding_serial_;
}

// four arrays: albedo (layer 1 emission when emissive), normal+occlusion, half-size surface, sentinel depth
std::string Renderer::impostor_array_key(std::string_view key, std::uint32_t array) {
    const char* const suffixes[kImpostorArrays] = {"#albedo", "#normal", "#surface", "#depth"};
    return std::string(key) + suffixes[array];
}

std::span<const assets::TextureBlob> Renderer::impostor_layers(const assets::ImpostorBlob& blob, const assets::ImpostorTextures& textures, std::uint32_t array, std::vector<assets::TextureBlob>& pair) {
    if (array == 0 && !textures.emission.mips.empty() && blob.emission_scale > 0) return pair = {textures.albedo, textures.emission};
    const assets::TextureBlob* const blobs[kImpostorArrays] = {&textures.albedo, &textures.normal, &textures.surface, &textures.depth};
    return {blobs[array], 1};
}

bool Renderer::add_impostor_array(std::string_view key, const assets::ImpostorBlob& blob, const assets::ImpostorTextures& textures, std::uint32_t array) {
    std::vector<assets::TextureBlob> pair;
    return array < kImpostorArrays && textures_->add_encoded_array(impostor_array_key(key, array), impostor_layers(blob, textures, array, pair), TextureStore::LayerMeans::Unread) != 0;
}

std::uint32_t Renderer::add_impostor(std::string_view key, const assets::ImpostorBlob& blob, const assets::ImpostorTextures& textures, const GpuMaterial* source) {
    JAGE_PROFILE_ZONE("impostor-upload", "renderer");
    if (blob.atlas_width == 0 || blob.atlas_height == 0 || !(blob.radius > 0) || !assets::impostor_textures_complete(textures)) return 0xFFFFFFFFu;
    if (impostor_mesh_ == 0) {
        // the quad every impostor draws: corners at (+-1, +-1), the vertex shader places and sizes it
        std::vector<GpuVertex> v(4);
        const float corners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (std::size_t i = 0; i < 4; ++i) { v[i] = GpuVertex{corners[i][0], corners[i][1], 0, 0, 0, 1, 1, 0, 0, 1, corners[i][0] * 0.5f + 0.5f, 0.5f - corners[i][1] * 0.5f, 0, 0, 0xFFFFFFFFu, 0}; }
        const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        impostor_mesh_ = meshes_->add_vertices("jage/impostor-quad", v, idx);
        if (impostor_mesh_ == 0) return 0xFFFFFFFFu;
        bind_mesh(kImpostorQuadMeshId, impostor_mesh_);
    }
    const std::string k(key);
    const bool emissive = !textures.emission.mips.empty() && blob.emission_scale > 0;
    for (std::uint32_t array = 0; array < kImpostorArrays; ++array) if (!add_impostor_array(key, blob, textures, array)) return 0xFFFFFFFFu;
    const std::uint32_t albedo_tex = textures_->find(k + "#albedo"), normal_tex = textures_->find(k + "#normal"), surface_tex = textures_->find(k + "#surface"), depth_tex = textures_->find(k + "#depth");
    GpuMaterial m;
    m.flags = kAlphaClip | kDoubleSided | (source != nullptr ? (source->flags & (kReceiveShadowsOff | kEnvironmentReflectionsOff)) : 0u);
    m.alpha_cutoff = blob.cutoff;
    m.splat_array = albedo_tex;
    m.normal_array = normal_tex;
    m.mask_array = surface_tex;
    m.control_array = depth_tex;
    m.sampler = textures_->clamp_sampler();
    m.splat_sampler = m.normal_sampler = m.mask_sampler = m.sampler;
    m.control_sampler = textures_->sampler(1, 1);
    m.tiling_offset[0] = blob.center[0]; m.tiling_offset[1] = blob.center[1]; m.tiling_offset[2] = blob.center[2]; m.tiling_offset[3] = blob.radius;
    const float frames = static_cast<float>(blob.settings.frames);
    const float fs = static_cast<float>(blob.settings.frame_size);
    const std::uint32_t fw = blob.frame_width > 0 ? blob.frame_width : blob.settings.frame_size;
    const std::uint32_t fh = blob.frame_height > 0 ? blob.frame_height : blob.settings.frame_size;
    m.stylised[0] = frames; m.stylised[1] = 1.0f / frames; m.stylised[2] = 1.0f / fs; m.stylised[3] = blob.emission_scale;
    m.detail_tiling_offset[0] = static_cast<float>(fw) / fs;
    m.detail_tiling_offset[1] = static_cast<float>(fh) / fs;
    m.detail_tiling_offset[2] = static_cast<float>(textures.depth.mips.size());
    m.base_color[0] = blob.transmission_tint[0]; m.base_color[1] = blob.transmission_tint[1]; m.base_color[2] = blob.transmission_tint[2]; m.base_color[3] = blob.transmission_scale;
    for (int i = 0; i < 4; ++i) m.emission_color[i] = blob.translucency[i];
    m.specular_color[0] = blob.translucency[4];
    const bool has_spec_f0 = blob.specular_f0[0] >= 0.0f;
    if (has_spec_f0) {
        m.specular_color[1] = blob.specular_f0[0];
        m.specular_color[2] = blob.specular_f0[1];
        m.specular_color[3] = blob.specular_f0[2];
    } else {
        m.specular_color[1] = m.specular_color[2] = m.specular_color[3] = 0.0f;
    }
    for (int i = 0; i < 4; ++i) { m.soft_particle_fade[i] = blob.terrain_blend[i]; m.hc_track[i] = blob.sky_share[i]; }
    if (blob.wind[0] > 0.0f) { for (int i = 0; i < 3; ++i) m.wind[i] = blob.wind[i]; }
    else if (source != nullptr && source->wind[0] > 0.0f) { for (int i = 0; i < 3; ++i) m.wind[i] = source->wind[i]; }
    if (blob.tree_wind[1] > 0.5f) {
        for (int i = 0; i < 4; ++i) {
            m.camera_fade[i] = blob.tree_wind[i];
            m.color_add_sub_diff[i] = blob.tree_wind[4 + i];
        }
    }
    m.features = (blob.settings.layout == assets::ImpostorLayout::Sphere ? 1u : 0u) | (emissive ? 2u : 0u) | (has_spec_f0 ? 4u : 0u) | (blob.away > 0.1f ? 8u : 0u) |
        (source != nullptr ? source->features & (GpuMaterial::kFeatureNoSnow | GpuMaterial::kFeatureNoWet) : 0u);
    // several samples a pixel: each texel covers its own share of them
    RenderState state = material_render_state(m);
    state.alpha_to_coverage = true;
    m.render_state = make_render_state(state);
    const std::uint32_t index = materials_->add(k, m, kImpostorShader, false, true);
    return materials_->record(index) != nullptr ? index : 0xFFFFFFFFu;
}

// ---- the bake's inputs ----------------------------------------------------------------

assets::ImpostorSurface impostor_surface(const GpuMaterial& r, bool double_sided, const ImpostorMaps& maps, std::vector<std::string>* issues) {
    assets::ImpostorSurface s;
    for (int i = 0; i < 4; ++i) { s.base_color[i] = r.base_color[i]; s.tiling_offset[i] = r.tiling_offset[i]; s.detail_tiling_offset[i] = r.detail_tiling_offset[i]; }
    // each map in its import setting's colour space; without one the map's rule (colour maps sRGB)
    auto take = [&maps](const assets::Image* src, assets::Image& dst, int slot, bool srgb) { if (src != nullptr) { dst = *src; dst.srgb = maps.srgb[slot] >= 0 ? maps.srgb[slot] == 1 : srgb; } };
    take(maps.base, s.base_map, 0, true);
    take(maps.metallic_gloss, s.metallic_gloss_map, 1, false);
    take(maps.occlusion, s.occlusion_map, 2, false);
    take(maps.normal, s.normal_map, 3, false);
    take(maps.parallax, s.parallax_map, 4, false);
    take(maps.emission, s.emission_map, 5, true);
    take(maps.detail_albedo, s.detail_albedo_map, 6, false);  // linear without an import setting, the detail map's default
    take(maps.detail_normal, s.detail_normal_map, 7, false);
    take(maps.detail_mask, s.detail_mask, 8, false);
    s.base_sampler = maps.base_sampler; s.metallic_gloss_sampler = maps.metallic_gloss_sampler; s.occlusion_sampler = maps.occlusion_sampler;
    s.normal_sampler = maps.normal_sampler; s.parallax_sampler = maps.parallax_sampler; s.emission_sampler = maps.emission_sampler;
    s.detail_albedo_sampler = maps.detail_albedo_sampler; s.detail_normal_sampler = maps.detail_normal_sampler; s.detail_mask_sampler = maps.detail_mask_sampler;
    for (int i = 0; i < 9; ++i) s.mips[i] = maps.mips[i];
    s.metallic = r.metallic; s.smoothness = r.smoothness; s.occlusion_strength = r.occlusion_strength; s.normal_scale = r.normal_scale; s.parallax = r.parallax; s.parallax_channel = (r.features & GpuMaterial::kFeatureParallaxMask) != 0 ? 2 : 1; s.parallax_bias = r.parallax_bias; s.parallax_surface = r.parallax_surface(); s.parallax_ratio = r.parallax_ratio();
    s.alpha_clip = (r.flags & kAlphaClip) != 0;
    s.cutoff = r.alpha_cutoff;
    s.double_sided = double_sided || (r.flags & kDoubleSided) != 0;
    s.flip_back_normals = (r.features & GpuMaterial::kFeatureKeepBackNormals) == 0;
    s.takes_snow = (r.features & GpuMaterial::kFeatureNoSnow) == 0;
    s.takes_rain = (r.features & GpuMaterial::kFeatureNoWet) == 0;
    s.smoothness_from_albedo_alpha = (r.flags & kSmoothnessAlbedoAlpha) != 0;
    s.specular_workflow = (r.flags & kSpecularWorkflow) != 0;
    for (int i = 0; i < 3; ++i) s.specular_color[i] = r.specular_color[i];
    for (int i = 0; i < 3; ++i) s.wind[i] = r.wind[i];
    s.detail = maps.detail_albedo != nullptr || maps.detail_normal != nullptr || (r.flags & kDetail) != 0;
    s.detail_scaled = (r.flags & kDetailScaled) != 0 || (s.detail && r.detail_albedo_scale != 1.0f);
    s.detail_albedo_scale = r.detail_albedo_scale;
    s.detail_normal_scale = r.detail_normal_scale;
    // _EMISSION: the emission colour times its strength (lit.slang reads emission_color.rgb * emission_color.a)
    if (lit_material_bits(r) & kLitEmission) for (int i = 0; i < 3; ++i) s.emission[i] = r.emission_color[i] * r.emission_color[3];
    if (issues != nullptr) {
        if ((r.flags & kTransparent) != 0) issues->push_back("a transparent surface bakes as coverage (the impostor cuts it off)");
        if ((r.flags & (kSimpleLit | kBakedLit | kUnlit)) != 0) issues->push_back("Simple Lit, Baked Lit and Unlit bake their inputs through Lit's: the impostor shades with Lit's BRDF");
        if ((r.flags & kClearCoat) != 0) issues->push_back("Complex Lit's clear coat is a lighting layer the atlases do not carry: the impostor shades the base layer");
        if ((r.flags & kOutline) != 0 || r.stylised[0] > 0.5f || r.stylised[3] > 0.5f) issues->push_back("Toon's ramp, Flat's face normals and the outline are lighting forms the impostor does not carry");
    }
    return s;
}

namespace {
constinit thread_local const BakeTextureSlot* g_bake_texture_slot = nullptr;

bool select_table_texture_key(assets::Database& db, const assets::TextureTable& table, const std::string& path,
                              const std::string& reference, const assets::TextureTableEntry& entry, core::Sha256& out) {
    const auto listed = [&](const core::Sha256& k) { return std::find(entry.keys.begin(), entry.keys.end(), k) != entry.keys.end(); };
    if (g_bake_texture_slot != nullptr) {
        MaterialTextureImport imp;
        bool has_imp = false;
        if (const auto manifest = db.manifest_snapshot(); manifest != nullptr) {
            if (const assets::ManifestEntry* me = manifest->find_path(path))
                has_imp = texture_import_from_settings(assets::texture_effective_settings(&me->settings), imp);
        }
        const MaterialTextureSpec spec = resolve_material_texture_spec(
            g_bake_texture_slot->family, g_bake_texture_slot->property, has_imp ? &imp : nullptr,
            g_bake_texture_slot->explicit_srgb, g_bake_texture_slot->is_graph, g_bake_texture_slot->graph_default, g_bake_texture_slot->graph_linear);
        const TextureBinding bind = texture_binding(spec);
        DerivedTexturePlan plan;
        if (plan_derived_texture(db, reference, bind.role, spec.srgb, plan, bind.rgb_normal, table.profile)) {
            if (listed(plan.key)) { out = plan.key; return true; }
        }
    }
    if (entry.has_by_path) { out = entry.by_path; return true; }
    if (entry.keys.size() == 1) { out = entry.keys.front(); return true; }
    return false;
}
}  // namespace

const BakeTextureSlot* active_bake_texture_slot() noexcept { return g_bake_texture_slot; }
const BakeTextureSlot* set_active_bake_texture_slot(const BakeTextureSlot* slot) noexcept { return std::exchange(g_bake_texture_slot, slot); }

bool impostor_surface(const MaterialAsset& asset, const MaterialTextureLoader& load, assets::ImpostorSurface& out, std::vector<std::string>& issues, std::string& error, const MaterialTextureImportLoader& load_import) {
    // a map's image and its sampler state (the texture's import settings, the importer's defaults without)
    auto load_map = [&](const MaterialTextureSlot& slot, assets::Image& img, bool& present, assets::SamplerSettings* sampler = nullptr, std::int8_t* srgb = nullptr, assets::MipSettings* mips = nullptr) {
        present = false;
        if (sampler != nullptr) *sampler = assets::SamplerSettings{};
        if (srgb != nullptr) *srgb = -1;
        const auto it = asset.textures.find(std::string(slot.name));
        if (it == asset.textures.end() || it->second.empty()) return true;
        MaterialTextureImport imp;
        const bool has_imp = load_import && load_import(it->second, imp);
        if (has_imp) { if (sampler != nullptr) *sampler = imp.sampler; if (srgb != nullptr) *srgb = imp.srgb; if (mips != nullptr) *mips = imp.mips; }
        const BakeTextureSlotScope slot_scope(BakeTextureSlot{asset.family(), std::string(slot.name), std::nullopt, false, shadergraph::TextureDefault::White, false});
        if (!load || !load(it->second, img)) { error = "texture " + std::string(slot.name) + " (" + it->second + ") did not load"; return false; }
        if (img.format != assets::PixelFormat::RGBA8) { assets::Image c; assets::convert(img, assets::PixelFormat::RGBA8, c); img = std::move(c); }
        if (imp.max_size != 0 && std::max(img.width, img.height) > imp.max_size) {  // the level the mesh draws as its first
            assets::MipSettings first = imp.mips;
            first.enabled = false;
            const assets::MipBuildScope scope(assets::MipBuildCause::Derivation);
            img = std::move(assets::build_mips(img, imp.normal_map ? assets::TextureRole::Normal : assets::TextureRole::Color, imp.max_size, first).front());
        }
        present = true;
        return true;
    };
    if (asset.family() != MaterialFamily::Surface) {
        error = "impostors bake the surface shaders (Lit, Complex Lit, Simple Lit, Baked Lit, Unlit, Toon, Flat); " + asset.shader +
                (asset.family() == MaterialFamily::Particles ? " is a particle shader: a particle system has no rest shape to bake"
                 : asset.family() == MaterialFamily::Terrain ? " is the terrain shader: a terrain is not a prop to bake"
                 : asset.family() == MaterialFamily::Skybox ? " is a skybox shader: a sky has no mesh to bake"
                 : " is another shader without an impostor model");
        return false;
    }
    GpuMaterial record = asset.record();
    assets::Image images[9];
    bool present[9] = {};
    static constexpr const MaterialTextureSlot &kBase = texture_slot("_BaseMap"), &kSpecGloss = texture_slot("_SpecGlossMap"), &kMetallicGloss = texture_slot("_MetallicGlossMap"), &kOcclusion = texture_slot("_OcclusionMap"),
        &kBump = texture_slot("_BumpMap"), &kParallax = texture_slot("_ParallaxMap"), &kEmission = texture_slot("_EmissionMap"), &kDetailAlbedo = texture_slot("_DetailAlbedoMap"),
        &kDetailNormal = texture_slot("_DetailNormalMap"), &kDetailMask = texture_slot("_DetailMask");
    const MaterialTextureSlot* const baked[9] = {&kBase, (record.flags & (kSpecularWorkflow | kSimpleLit)) != 0 ? &kSpecGloss : &kMetallicGloss, &kOcclusion, &kBump, &kParallax, &kEmission, &kDetailAlbedo, &kDetailNormal, &kDetailMask};
    ImpostorMaps maps;
    assets::SamplerSettings* samplers[9] = {&maps.base_sampler, &maps.metallic_gloss_sampler, &maps.occlusion_sampler, &maps.normal_sampler, &maps.parallax_sampler, &maps.emission_sampler, &maps.detail_albedo_sampler, &maps.detail_normal_sampler, &maps.detail_mask_sampler};
    for (int i = 0; i < 9; ++i) if (!load_map(*baked[i], images[i], present[i], samplers[i], &maps.srgb[i], &maps.mips[i])) return false;
    if (present[6] || present[7]) { record.flags |= kDetail; if (record.detail_albedo_scale != 1.0f) record.flags |= kDetailScaled; }  // as add_material_asset sets them
    const assets::Image** slots[9] = {&maps.base, &maps.metallic_gloss, &maps.occlusion, &maps.normal, &maps.parallax, &maps.emission, &maps.detail_albedo, &maps.detail_normal, &maps.detail_mask};
    for (int i = 0; i < 9; ++i) if (present[i]) *slots[i] = &images[i];
    if ((record.features & GpuMaterial::kFeatureParallaxMask) != 0) { maps.parallax = maps.metallic_gloss; maps.parallax_sampler = maps.metallic_gloss_sampler; maps.srgb[4] = maps.srgb[1]; maps.mips[4] = maps.mips[1]; }
    out = impostor_surface(record, asset.double_sided(), maps, &issues);
    return true;
}

assets::ImpostorSettings impostor_settings(const Impostor& c, const RenderSettings& settings) noexcept {
    assets::ImpostorSettings s;
    s.layout = c.layout;
    s.frames = c.frames != 0 ? c.frames : settings.impostor_frames;
    s.frame_size = c.frame_size != 0 ? c.frame_size : settings.impostor_frame_size;
    s.supersample = 2;
    return s;
}

namespace {
std::string resolve_reference(assets::Database& db, const std::string& reference) {
    if (reference.rfind("guid:", 0) == 0) {
        const auto manifest = db.manifest_snapshot();
        const assets::ManifestEntry* m = manifest->find_legacy(reference.substr(5));
        return m != nullptr ? m->path : std::string();
    }
    if (reference.size() == 16) {
        if (const assets::AssetId parsed = assets::AssetId::parse(reference); parsed.valid()) {
            const auto manifest = db.manifest_snapshot();
            const assets::AssetId resolved = manifest->resolve(parsed);
            if (const assets::ManifestEntry* m = manifest->find(resolved)) return m->path;
            if (const auto part = manifest->find_part(resolved); part.first != nullptr) return part.first->path;
            return {};
        }
    }
    return reference.empty() ? reference : db.canonical_path(reference);
}
void hash_input(core::Sha256Stream& h, std::string_view name, const core::Sha256& value) { h.update(name); h.update(std::span<const std::uint8_t>(value.bytes.data(), value.bytes.size())); }
}  // namespace

bool read_bake_material(assets::Database& db, std::uint64_t material, MaterialAsset& asset, std::string& text, std::vector<std::shared_ptr<const assets::Model>>& held_models, std::string* source,
                        std::string& reason, bool* graph_source) {
    if (graph_source != nullptr) *graph_source = false;
    text.clear();
    if (source != nullptr) source->clear();
    if (material == 0) { asset = MaterialAsset{}; asset.shader = "Lit"; return true; }  // the renderer's default material
    const assets::AssetId resolved_mat = db.resolve_id(assets::AssetId{material});
    const auto rec = db.find(resolved_mat);
    core::json::Value v;
    core::json::ParseError perr;
    std::string why;
    if (assets::ModelMaterial mm; rec == nullptr && assets::load_model_material(db, resolved_mat, mm, why, assets::AssetRequester::engine("renderer", "impostor"))) {
        // a model's own material: its Lit values are a source of the bake, its maps hash through the loader
        asset = MaterialAsset::from_model_material(mm.material, mm.model_path);
        text = core::json::write(asset.to_json());
        if (std::find(held_models.begin(), held_models.end(), mm.model) == held_models.end()) held_models.push_back(mm.model);
        if (source != nullptr) *source = mm.model_path;
        return true;
    }
    if (source != nullptr && rec != nullptr) *source = rec->path;
    if (rec == nullptr) { reason = "no asset has its material's id " + assets::AssetId{material}.str(); return false; }
    if (!platform::read_text(db.checked_file(rec->path), text) || !core::json::parse(text, v, perr)) { reason = "its material " + rec->path + " does not read"; return false; }
    // a graph's surface is its own program: a caller that captures or draws it asks for it, no processor bake evaluates it
    if (const core::json::Value* s = v.find("shader"); s != nullptr && s->type() == core::json::Type::String && s->as_string() == "ShaderGraph") {
        if (graph_source != nullptr) { *graph_source = true; return true; }
        reason = "its material " + rec->path + " is a shader graph, which is not baked";
        return false;
    }
    if (asset.from_json(v, why)) return true;
    reason = "its material " + rec->path + ": " + why;
    return false;
}

namespace {
bool read_bake_material_or_graph(assets::Database& db, std::uint64_t material, MaterialAsset& asset, core::json::Value& graph_json, bool& is_graph, std::string& text,
                                 std::vector<std::shared_ptr<const assets::Model>>& held_models, std::string* source, std::string& reason) {
    graph_json = core::json::Value{};
    if (!read_bake_material(db, material, asset, text, held_models, source, reason, &is_graph)) return false;
    core::json::ParseError perr;
    return !is_graph || core::json::parse(text, graph_json, perr);
}

bool graph_material_double_sided(const core::json::Value& material_json, const PreparedGraphMaterial& prep) noexcept {
    if (const core::json::Value* c = material_json.find("cull"); c != nullptr && c->type() == core::json::Type::String && c->as_string() == "off") return true;
    if (prep.source != nullptr && prep.source->graph.target.render_face == shadergraph::RenderFace::Both) return true;
    return false;
}

bool read_impcap_file(assets::Database& db, std::string_view cap_rel, const core::Sha256& expected_sources, assets::ImpostorBlob& out, bool& exists, std::string& error) {
    exists = false;
    const std::string full = db.checked_file(cap_rel);
    if (full.empty() || !platform::exists(full)) return false;
    exists = true;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(full, bytes)) { error = "unreadable capture file"; return false; }
    assets::ImpostorCapture cap;
    if (!assets::deserialize_impostor_capture(bytes, cap, &error)) return false;
    if (!(cap.sources_hash == expected_sources)) { error = "sources hash mismatch"; return false; }
    out = std::move(cap.blob);
    return true;
}
}  // namespace

namespace {
bool is_model_texture(assets::Database& db, const std::string& reference) {
    std::string model, image;
    assets::ModelTextureRole role{};
    if (reference.find('#') == std::string::npos || !assets::parse_model_texture_reference(reference, model, role, image)) return false;
    const auto rec = db.find_path(model);
    return rec != nullptr && rec->kind == assets::Kind::Model;
}
// How a texture file's import settings make its pixels.
assets::PixelSettings pixel_settings_of(assets::Database& db, const std::string& path) {
    const auto manifest = db.manifest_snapshot();
    assets::PixelSettings settings;
    std::string ignored;
    if (const assets::ManifestEntry* me = manifest->find_path(path)) (void)assets::parse_pixel_settings(path, me->settings, settings, ignored);
    return settings;
}
}  // namespace

std::vector<std::string> bake_reference_sources(assets::Database& db, const std::string& reference) {
    std::vector<std::string> out;
    std::string model, image;
    assets::ModelTextureRole role{};
    // a file read under another name than its record's is a source too: the build names it as no item
    const auto add = [&](std::string path) {
        if (!path.empty() && (db.find_path(path) != nullptr || platform::exists(db.checked_file(path)))) out.push_back(std::move(path));
    };
    if (is_model_texture(db, reference) && assets::parse_model_texture_reference(reference, model, role, image)) {
        add(db.canonical_path(model));
        if (role == assets::ModelTextureRole::MetallicRoughness)
            if (const std::size_t at = image.rfind('@'); at != std::string::npos) image.resize(at);
        if (!image.empty() && !image.starts_with("embedded:")) {
            const std::string dir(platform::parent_path(model));
            add(db.canonical_path(dir.empty() ? image : dir + "/" + image));
        }
        return out;
    }
    const std::string path = resolve_reference(db, reference);
    add(path);
    // the other files of a texture set or an alpha_map
    if (const auto rec = db.find_path(path); rec != nullptr && rec->kind == assets::Kind::Texture) for (const std::string& file : rec->dependencies) add(file);
    return out;
}

namespace {
std::atomic<std::uint64_t> g_impostor_files_hashed{0};

// The hash of a file's bytes: the index's while it vouches for the file, else read.
bool file_identity(assets::Database& db, const std::string& path, core::Sha256& out) {
    if (const auto rec = db.find_path(path); !db.read_only_content() && rec != nullptr && rec->imported && rec->content_hash != core::Sha256{}) {
        bool read = false;
        const assets::SourceMatch match = db.source_current(*rec, nullptr, &out, &read);
        if (read) { g_impostor_files_hashed.fetch_add(1, std::memory_order_relaxed); return true; }
        if (match == assets::SourceMatch::Same) { out = rec->content_hash; return true; }
    }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(db.checked_file(path), bytes)) return false;
    out = core::sha256(bytes);
    g_impostor_files_hashed.fetch_add(1, std::memory_order_relaxed);
    return true;
}
}  // namespace

MaterialTextureLoader bake_texture_identities(assets::Database& db, core::Sha256Stream& sources, const assets::TextureTable* table) {
    return [&db, &sources, table](const std::string& reference, assets::Image& img) {
        img = assets::Image{};
        img.width = img.height = 1;
        img.format = assets::PixelFormat::RGBA8;
        img.channels = 4;
        img.pixels.assign(4, 255);
        if (is_model_texture(db, reference)) {
            core::Sha256 identity;
            if (!assets::model_texture_identity(db, reference, identity, table)) return false;
            hash_input(sources, reference, identity);
            return true;
        }
        const std::string path = resolve_reference(db, reference);
        if (path.empty()) return false;
        const assets::TextureTable* active = table;
        assets::TextureTableView view;
        if (active == nullptr) {
            const auto manifest = db.manifest_snapshot();
            view = manifest != nullptr ? assets::project_texture_table(db.root(), *manifest) : assets::TextureTableView{};
            if (view.state == assets::TextureTableState::Ready) active = view.table.get();
        }
        if (active != nullptr) {
            if (const auto tit = active->textures.find(path); tit != active->textures.end() && !tit->second.source) {
                core::Sha256 key;
                if (select_table_texture_key(db, *active, path, reference, tit->second, key)) { hash_input(sources, path, key); return true; }
                return false;
            }
        }
        core::Sha256 identity;
        const assets::PixelSettings pixels = pixel_settings_of(db, path);
        if (assets::pixels_composed(path, pixels)) {
            assets::Image whole;
            std::string why;
            if (!assets::read_texture_pixels(db, path, whole, why)) return false;
            hash_input(sources, path, assets::pixels_hash(whole));
            return true;
        }
        if (!file_identity(db, path, identity)) return false;
        hash_input(sources, path, identity);
        if (pixels.alpha != assets::AlphaSource::Input) sources.update("alpha:" + path + (pixels.alpha == assets::AlphaSource::None ? "=none" : "=grayscale"));
        return true;
    };
}

MaterialTextureLoader bake_texture_loader(assets::Database& db, const assets::TextureTable* table) {
    return [&db, table](const std::string& reference, assets::Image& img) {
        std::string ierr;
        if (is_model_texture(db, reference)) return assets::load_model_texture(db, reference, img, ierr, table);
        const std::string path = resolve_reference(db, reference);
        if (path.empty()) return false;
        const assets::TextureTable* active = table;
        assets::TextureTableView view;
        if (active == nullptr) {
            const auto manifest = db.manifest_snapshot();
            view = manifest != nullptr ? assets::project_texture_table(db.root(), *manifest) : assets::TextureTableView{};
            if (view.state == assets::TextureTableState::Ready) active = view.table.get();
        }
        if (active != nullptr) {
            if (const auto tit = active->textures.find(path); tit != active->textures.end() && !tit->second.source) {
                core::Sha256 key;
                if (select_table_texture_key(db, *active, path, reference, tit->second, key)) return assets::decode_texture_blob_top_mip(db, key, path, img, ierr);
                return false;
            }
        }
        return assets::read_texture_pixels(db, path, img, ierr);
    };
}

MaterialTextureLoader bake_texture_loader(assets::Database& db, core::Sha256Stream& sources, const assets::TextureTable* table) {
    return [identity = bake_texture_identities(db, sources, table), load = bake_texture_loader(db, table)](const std::string& reference, assets::Image& img) {
        assets::Image placeholder;
        return identity(reference, placeholder) && load(reference, img);
    };
}

// Each texture's sampler state from its import settings; a non-default state is a source of the bake.
MaterialTextureImportLoader bake_import_loader(assets::Database& db, core::Sha256Stream& sources) {
    return [&db, &sources](const std::string& reference, MaterialTextureImport& imp) {
        const std::string path = resolve_reference(db, reference);
        const auto manifest = db.manifest_snapshot();
        const assets::ManifestEntry* me = path.empty() ? nullptr : manifest->find_path(path);
        if (me == nullptr) return false;
        // the settings the map draws with on the mesh: its colour space, its sampler, its mip chain and its largest size
        if (!texture_import_from_settings(assets::texture_effective_settings(&me->settings), imp)) return false;
        if (const core::json::Value* s = me->settings.find("srgb"); s != nullptr && s->type() == core::json::Type::Bool) sources.update("srgb:" + path + (s->as_bool() ? "=1" : "=0"));
        core::json::Object chain;
        assets::write_mip_settings(imp.mips, chain);
        if (imp.max_size != 0) chain.emplace_back("max_size", core::json::Value(static_cast<std::int64_t>(imp.max_size)));
        if (imp.normal_map) chain.emplace_back("normal", core::json::Value(true));
        if (!chain.empty()) {
            sources.update("mips:" + path);
            sources.update(core::json::write(core::json::Value(std::move(chain))));
        }
        if (!(imp.sampler == assets::SamplerSettings{})) {
            core::json::Object o;
            assets::write_sampler_settings(imp.sampler, o);
            sources.update("sampler:" + path);
            sources.update(core::json::write(core::json::Value(std::move(o))));
        }
        return true;
    };
}

namespace {
std::atomic<std::uint64_t> g_impostor_bakes{0};
std::atomic<std::uint64_t> g_impostor_packed_hits{0};
}  // namespace

std::uint64_t impostor_bake_count() noexcept { return g_impostor_bakes.load(std::memory_order_relaxed); }
std::uint64_t impostor_files_hashed() noexcept { return g_impostor_files_hashed.load(std::memory_order_relaxed); }
std::uint64_t impostor_packed_hit_count() noexcept { return g_impostor_packed_hits.load(std::memory_order_relaxed); }

namespace {

void populate_impostor_wind(assets::ImpostorBlob& blob, std::span<const assets::MeshPrimitive* const> meshes,
                            const std::vector<bool>& part_is_graph, const std::vector<PreparedGraphMaterial>& part_prepared,
                            const std::vector<core::json::Value>& part_graph_json, const std::vector<MaterialAsset>& part_assets, const std::vector<Mat4>& part_to_group) {
    float best_forest = 0.0f, best_matrices = 0.0f;
    float crown[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float anchor[4] = {0.0f, 0.0f, 0.0f, -1.0f};
    bool has_crown = false, has_anchor = false;
    auto read_vec4 = [](const core::json::Value* props, const char* key, float dst[4]) -> bool {
        if (props == nullptr || props->type() != core::json::Type::Object) return false;
        const core::json::Value* v = props->find(key);
        if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() < 4) return false;
        for (std::size_t i = 0; i < 4; ++i) {
            const auto& el = v->as_array()[i];
            if (el.type() == core::json::Type::Double || el.type() == core::json::Type::Int) dst[i] = static_cast<float>(el.as_double());
        }
        return true;
    };
    for (std::size_t p = 0; p < part_is_graph.size(); ++p) {
        float pw[3] = {0.0f, 0.0f, 1.0f};
        if (part_is_graph[p] && part_prepared[p].source != nullptr) {
            float p_forest = 0.0f, p_matrices = 0.0f;
            float p_crown[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float p_anchor[4] = {0.0f, 0.0f, 0.0f, -1.0f};
            for (const shadergraph::Property& prop : part_prepared[p].source->graph.properties) {
                if (prop.reference == "_WindSway") pw[0] = prop.value[0];
                else if (prop.reference == "_WindFrequency") pw[1] = prop.value[0];
                else if (prop.reference == "_WindHeight") pw[2] = prop.value[0];
                else if (prop.reference == "_WindForest") p_forest = prop.value[0];
                else if (prop.reference == "_WindMatrices") p_matrices = prop.value[0];
                else if (prop.reference == "_CrownCentre") for (int c = 0; c < 4; ++c) p_crown[c] = prop.value[static_cast<std::size_t>(c)];
                else if (prop.reference == "_FrondAnchor") for (int c = 0; c < 4; ++c) p_anchor[c] = prop.value[static_cast<std::size_t>(c)];
            }
            const core::json::Value* props = part_graph_json[p].find("properties");
            if (props != nullptr && props->type() == core::json::Type::Object) {
                auto read_f = [&](const char* k, float& dst) {
                    if (const core::json::Value* v = props->find(k); v != nullptr && (v->type() == core::json::Type::Double || v->type() == core::json::Type::Int))
                        dst = static_cast<float>(v->as_double());
                };
                read_f("_WindSway", pw[0]); read_f("_WindFrequency", pw[1]); read_f("_WindHeight", pw[2]);
                read_f("_WindForest", p_forest); read_f("_WindMatrices", p_matrices);
                (void)read_vec4(props, "_CrownCentre", p_crown);
                (void)read_vec4(props, "_FrondAnchor", p_anchor);
            }
            for (float* at : {p_crown, p_anchor}) {
                const schema::Vec3 moved = part_to_group[p].transform_point({at[0], at[1], at[2]});
                at[0] = moved.x; at[1] = moved.y; at[2] = moved.z;
            }
            if (p_matrices > best_matrices) { best_matrices = p_matrices; best_forest = p_forest; }
            if (p_crown[3] > 0.0f && !has_crown) { for (int c = 0; c < 4; ++c) crown[c] = p_crown[c]; has_crown = true; }
            if (p_anchor[3] >= 0.0f && !has_anchor) { for (int c = 0; c < 4; ++c) anchor[c] = p_anchor[c]; has_anchor = true; }
        } else if (!part_is_graph[p]) {
            pw[0] = part_assets[p].surface.wind_sway;
            pw[1] = part_assets[p].surface.wind_frequency;
            pw[2] = part_assets[p].surface.wind_height;
        }
        if (pw[0] > blob.wind[0]) { blob.wind[0] = pw[0]; blob.wind[1] = pw[1]; blob.wind[2] = pw[2]; }
    }
    if (best_matrices > 0.5f) {
        const float cx = has_anchor ? anchor[0] : (has_crown ? crown[0] : blob.center[0]);
        const float cy = has_anchor ? anchor[1] : (has_crown ? crown[1] : blob.center[1]);
        const float cz = has_anchor ? anchor[2] : (has_crown ? crown[2] : blob.center[2]);
        const float ref_h = std::max(cy, 0.5f);
        float w0 = has_anchor ? std::clamp(anchor[3], 0.01f, 1.0f) : 0.10f;
        if (!has_anchor) {
            double sum_w0 = 0.0;
            std::uint64_t count_w0 = 0;
            for (const assets::MeshPrimitive* mesh : meshes) {
                if (mesh == nullptr || mesh->uv2.size() != mesh->positions.size()) continue;
                for (std::size_t vi = 0; vi < mesh->positions.size(); ++vi) {
                    if (mesh->positions[vi].y < ref_h * 0.5f) continue;
                    const float p0 = mesh->uv2[vi].x;
                    const float frac_w = p0 - std::floor(p0);
                    if (frac_w > 1e-4f) { sum_w0 += static_cast<double>(frac_w); ++count_w0; }
                }
            }
            if (count_w0 > 0) w0 = std::clamp(static_cast<float>(sum_w0 / static_cast<double>(count_w0)), 0.01f, 1.0f);
        }
        blob.tree_wind[0] = best_forest;
        blob.tree_wind[1] = best_matrices;
        blob.tree_wind[2] = w0;
        blob.tree_wind[3] = ref_h;
        blob.tree_wind[4] = cx;
        blob.tree_wind[5] = cy;
        blob.tree_wind[6] = cz;
        blob.tree_wind[7] = has_anchor ? 1.0f : 0.0f;
    }
}

}  // namespace

namespace {

// What an impostor is made from, in the order its hashes read it.
struct ImpostorInputs {
    std::vector<assets::ImpostorPart> parts;
    std::vector<MaterialAsset> materials;
    std::vector<core::json::Value> graph_json;
    std::vector<bool> is_graph;
    std::vector<std::string> sources;  // each part's material file or model
    std::vector<PreparedGraphMaterial> prepared;
    std::vector<Mat4> to_group;  // where each part's mesh stood below its LOD group; its vertices are moved already
    bool any_graph = false;
    core::Sha256 shipped;  // the sources as the reader of the cache sees them: a build's stripped models and derived textures
    core::Sha256 project;  // as the project holds them: what names a capture file
};

// Moves a part's vertices into the space of its LOD group; a mirrored one keeps its outside out.
void move_mesh(assets::MeshPrimitive& m, const Mat4& to) {
    const scene::Mat4 normal_matrix = to.inverse().transposed();
    const auto turned = [](const Mat4& by, float x, float y, float z) { const schema::Vec4 r = by.transform({x, y, z, 0}); return scene::normalize({r.x, r.y, r.z}); };
    const float det = to.at(0, 0) * (to.at(1, 1) * to.at(2, 2) - to.at(1, 2) * to.at(2, 1)) - to.at(0, 1) * (to.at(1, 0) * to.at(2, 2) - to.at(1, 2) * to.at(2, 0)) +
                      to.at(0, 2) * (to.at(1, 0) * to.at(2, 1) - to.at(1, 1) * to.at(2, 0));
    for (assets::Vec3& v : m.positions) { const schema::Vec3 p = to.transform_point({v.x, v.y, v.z}); v = {p.x, p.y, p.z}; }
    for (assets::Vec3& v : m.normals) { const schema::Vec3 n = turned(normal_matrix, v.x, v.y, v.z); v = {n.x, n.y, n.z}; }
    for (assets::Vec4& v : m.tangents) { const schema::Vec3 t = turned(to, v.x, v.y, v.z); v = {t.x, t.y, t.z, det < 0 ? -v.w : v.w}; }
    if (det < 0) for (std::size_t i = 0; i + 2 < m.indices.size(); i += 3) std::swap(m.indices[i + 1], m.indices[i + 2]);
    m.shapes.clear();
    if (m.positions.empty()) return;
    m.bounds_min = m.bounds_max = m.positions[0];
    for (const assets::Vec3& v : m.positions) {
        m.bounds_min = {std::min(m.bounds_min.x, v.x), std::min(m.bounds_min.y, v.y), std::min(m.bounds_min.z, v.z)};
        m.bounds_max = {std::max(m.bounds_max.x, v.x), std::max(m.bounds_max.y, v.y), std::max(m.bounds_max.z, v.z)};
    }
}

// `build`: its derived textures and stripped models stand in the hash of the shipped sources alone.
bool read_impostor_inputs(assets::Database& db, ProjectImpostor& pi, const assets::TextureTable* table, const ImpostorDerivation* build,
                          std::vector<std::shared_ptr<const assets::Model>>& held_models, ImpostorInputs& in, std::string& why) {
    if (!assets::valid_impostor_settings(pi.settings, why)) return false;
    core::Sha256Stream shipped, own;
    const bool parts_ways = build != nullptr && (build->texture_table != nullptr || build->model_hash_overrides != nullptr);
    const auto hash_text = [&](std::string_view t) { shipped.update(t); if (parts_ways) own.update(t); };
    // one renderer: `below` is null and its hash holds no place, as before there were groups
    const auto read_renderer = [&](const MeshRenderer& mr, const ImpostorRequestPart* below) {
        std::vector<assets::MeshPrimitive> prims;
        core::Sha256 model_hash;
        if (!assets::load_model_primitives(db, assets::AssetId{mr.mesh.id}, prims, model_hash, why, assets::AssetRequester::component_field(pi.document, below != nullptr ? below->name : pi.name, "Impostor", "mesh"))) return false;
        if (parts_ways) hash_input(own, "model", model_hash);
        if (build != nullptr && build->model_hash_overrides != nullptr)
            if (const auto hit = build->model_hash_overrides->find(db.resolve_id(assets::AssetId{mr.mesh.id}).value); hit != build->model_hash_overrides->end()) model_hash = hit->second;
        hash_input(shipped, "model", model_hash);
        if (below != nullptr) {
            hash_text("place");
            hash_text(std::to_string(below->place));
            if (const auto rec = db.find(db.resolve_id(assets::AssetId{mr.mesh.id})); rec != nullptr) pi.sources.push_back(rec->path);
        }
        for (std::size_t s = 0; s < std::max<std::size_t>(1, material_count(mr)); ++s) {
            const std::uint64_t material = material_of(mr, s);
            if (s != 0 && material == 0) continue;
            assets::MeshPrimitive& mesh = in.parts.emplace_back().mesh;
            mesh = prims[std::min(s, prims.size() - 1)];
            if (mesh.tangents.size() != mesh.positions.size()) assets::generate_tangents(mesh);
            if (below != nullptr) move_mesh(mesh, below->to_group);
            hash_text(mesh.name);
            std::string material_text, source;
            bool graph = false;
            if (!read_bake_material_or_graph(db, material, in.materials.emplace_back(), in.graph_json.emplace_back(), graph, material_text, held_models, &source, why)) {
                if (why.empty()) why = "its material " + source + " does not read";
                return false;
            }
            in.is_graph.push_back(graph);
            in.any_graph = in.any_graph || graph;
            if (!source.empty()) pi.sources.push_back(source);
            in.sources.push_back(std::move(source));
            in.to_group.push_back(below != nullptr ? below->to_group : Mat4{});
            hash_text("material");
            hash_text(material_text);
        }
        return true;
    };
    if (pi.parts.empty()) { if (!read_renderer(pi.renderer, nullptr)) return false; }
    else for (const ImpostorRequestPart& part : pi.parts) if (!read_renderer(part.renderer, &part)) { why = "its part " + part.name + ": " + why; return false; }
    const std::size_t count = in.parts.size();
    in.prepared.resize(count);
    if (pi.overrides) pi.issues.push_back("per-instance PropertyBlock override is not carried by the impostor");

    const MaterialTextureLoader identities = [&pi, &db, parts_ways, ships = bake_texture_identities(db, shipped, table), holds = bake_texture_identities(db, own, nullptr)](const std::string& reference, assets::Image& img) {
        for (std::string& s : bake_reference_sources(db, reference)) pi.sources.push_back(std::move(s));
        assets::Image placeholder;
        if (parts_ways) (void)holds(reference, placeholder);
        return ships(reference, img);
    };
    const MaterialTextureImportLoader imports = [parts_ways, ships = bake_import_loader(db, shipped), holds = bake_import_loader(db, own)](const std::string& reference, MaterialTextureImport& imp) {
        MaterialTextureImport unused;
        if (parts_ways) (void)holds(reference, unused);
        return ships(reference, imp);
    };
    for (std::size_t p = 0; p < count; ++p) {
        if (!in.is_graph[p]) {
            if (!impostor_surface(in.materials[p], identities, in.parts[p].surface, pi.issues, why, imports)) return false;
            continue;
        }
        const std::string mkey = in.sources[p].empty() ? pi.name + "#part" + std::to_string(p) : in.sources[p];
        PreparedGraphMaterial& prepared = in.prepared[p];
        if (!prepare_graph_material(mkey, in.graph_json[p], db.assets_dir(), {}, prepared) || !prepared.ok || prepared.source == nullptr) {
            why = "its material " + mkey + " is a shader graph that does not prepare for a capture";
            return false;
        }
        if (prepared.options.domain != shadergraph::ShaderDomain::Mesh) { why = "shader graph " + prepared.graph_reference + " is a terrain shader, not a prop"; return false; }
        hash_text("graph-slang");
        hash_text(prepared.generated.source);
        if (!prepared.graph_reference.empty())
            if (const std::string graph = resolve_reference(db, prepared.graph_reference); !graph.empty() && db.find_path(graph) != nullptr) pi.sources.push_back(graph);
        assets::Image placeholder;
        MaterialTextureImport imp;
        for (const PreparedGraphTextureSlot& slot : prepared.textures) {
            if (slot.reference.empty()) continue;
            (void)imports(slot.reference, imp);
            const BakeTextureSlotScope slot_scope(BakeTextureSlot{MaterialFamily::Surface, slot.property, slot.srgb_given ? std::optional<bool>(slot.srgb) : std::nullopt, true, slot.texture_default, slot.linear});
            (void)identities(slot.reference, placeholder);
        }
    }
    std::sort(pi.sources.begin(), pi.sources.end());
    pi.sources.erase(std::unique(pi.sources.begin(), pi.sources.end()), pi.sources.end());
    in.shipped = shipped.finish();
    in.project = parts_ways ? own.finish() : in.shipped;
    return true;
}

// The record an impostor draws with: its first material's, shadows and reflections off only where every part has them off.
GpuMaterial impostor_source_record(const ImpostorInputs& in) {
    GpuMaterial source;
    if (!in.is_graph.front()) {
        source = in.materials.front().record();
        if (in.materials.front().double_sided()) source.flags |= kDoubleSided;
        // one part that takes the lying snow, or the rain, gives it to the whole impostor
        for (const MaterialAsset& part : in.materials) {
            if (part.lying_snow) source.features &= ~GpuMaterial::kFeatureNoSnow;
            if (part.rain_wetness != RainWetness::None) source.features &= ~GpuMaterial::kFeatureNoWet;
        }
        return source;
    }
    const core::json::Value empty{core::json::Object{}};
    const auto record = [&](std::size_t p) {
        if (!in.is_graph[p]) return in.materials[p].record();
        const core::json::Value* props = in.graph_json[p].find("properties");
        GpuMaterial made = graph_material_record(shadergraph::material_options(in.prepared[p].source->graph, props != nullptr && props->type() == core::json::Type::Object ? *props : empty));
        apply_lying_snow(in.graph_json[p], made);
        apply_rain_wetness(in.graph_json[p], made);
        return made;
    };
    source = record(0);
    std::uint32_t off = kReceiveShadowsOff | kEnvironmentReflectionsOff;
    for (std::size_t p = 0; p < in.parts.size(); ++p) {
        const GpuMaterial part = record(p);
        off &= part.flags;
        for (const std::uint32_t none : {GpuMaterial::kFeatureNoSnow, GpuMaterial::kFeatureNoWet}) if ((part.features & none) == 0u) source.features &= ~none;
    }
    source.flags = (source.flags & ~static_cast<std::uint32_t>(kReceiveShadowsOff | kEnvironmentReflectionsOff)) | off | kDoubleSided;
    return source;
}

// One impostor is made at a time in a process, however many threads want one: a second view finds the first one's in the cache.
std::mutex& making_turn() { static auto* m = new std::mutex(); return *m; }
// Waits for it as long as `go_on` says so.
bool take_turn(std::unique_lock<std::mutex>& turn, const std::function<bool()>& go_on) {
    while (!turn.try_lock()) {
        if (!go_on()) return false;
        platform::sleep_ns(2'000'000);
    }
    return true;
}

// Captures the parts on `on` with the textures as the project holds them, so a build and the command make the same bytes.
bool capture_on_device(Renderer& on, assets::Database& db, ProjectImpostor& pi, const ImpostorInputs& in, const ImpostorPace& pace, assets::ImpostorBlob& blob, std::string& why) {
    const DeviceWatch watch(on.device());  // the uploads of its maps count too
    core::Sha256Stream unused;
    const MaterialTextureLoader load = bake_texture_loader(db, nullptr);
    const MaterialTextureImportLoader imports = bake_import_loader(db, unused);
    std::vector<ImpostorCapturePart> parts;
    parts.reserve(in.parts.size());
    for (std::size_t p = 0; p < in.parts.size(); ++p) {
        if (pace.go_on && !pace.go_on(0.0)) { why = "the capture was stopped"; return false; }
        ImpostorCapturePart part;
        part.mesh = in.parts[p].mesh;
        part.label = in.parts[p].mesh.name;
        std::vector<std::string> issues;
        if (in.is_graph[p]) {
            const PreparedGraphMaterial& prepared = in.prepared[p];
            part.material = commit_graph_material(on.materials(), on.textures(), prepared, load, issues, imports);
            part.double_sided = graph_material_double_sided(in.graph_json[p], prepared);
            part.has_position_block = (prepared.generated.blocks & shadergraph::kBlockPosition) != 0u;
            part.has_globals = (prepared.generated.requirements & shadergraph::kNeedsGlobals) != 0u;
            part.has_scene_depth = (prepared.generated.requirements & shadergraph::kNeedsSceneDepth) != 0u;
            part.has_scene_color = (prepared.generated.requirements & shadergraph::kNeedsSceneColor) != 0u;
        } else {
            part.material = add_material_asset(on.materials(), on.textures(), "impostor-cap/" + pi.derivation.hex() + "#" + std::to_string(p), in.materials[p], load, issues, {}, imports);
            part.double_sided = in.materials[p].double_sided();
        }
        if (part.material == 0xFFFFFFFFu || on.materials().record(part.material) == nullptr) { why = "failed to bind capture material for part " + std::to_string(p); return false; }
        parts.push_back(std::move(part));
    }
    if (!on.capture_impostor(parts, pi.settings, blob, why, &pi.issues, &pace)) return false;
    if (std::string failed = watch.failure(); !failed.empty()) { why = std::move(failed); return false; }
    std::vector<const assets::MeshPrimitive*> meshes;
    meshes.reserve(in.parts.size());
    for (const assets::ImpostorPart& part : in.parts) meshes.push_back(&part.mesh);
    populate_impostor_wind(blob, meshes, in.is_graph, in.prepared, in.graph_json, in.materials, in.to_group);
    pi.captured = true;
    return true;
}

// Whether the capture file is there and names these sources; its atlases are read only when they are needed.
bool capture_file_current(assets::Database& db, std::string_view rel, const core::Sha256& sources, bool& exists) {
    std::vector<std::uint8_t> bytes;
    const std::string full = db.checked_file(rel);
    exists = !full.empty() && platform::exists(full);
    return exists && platform::read_file(full, bytes) && bytes.size() > 44 && std::memcmp(bytes.data() + 8, sources.bytes.data(), sources.bytes.size()) == 0;
}

bool write_capture_file(assets::Database& db, std::string_view rel, std::span<const std::uint8_t> bytes, std::string& why) {
    std::string reason;
    const auto root = db.resolved_root();
    if (root && assets::write_project_file(*root, rel, bytes, reason, nullptr, true)) return true;
    why = "failed to write assets/" + std::string(rel) + (reason.empty() ? std::string() : ": " + reason);
    return false;
}

// One shader graph's capture: from its file, else from the cache, else made on the graphics device.
struct GraphCapture {
    assets::Database& db;
    ProjectImpostor& pi;
    const ImpostorInputs& in;
    const ImpostorDerivation& how;
    ImpostorCaptureDevice& device;
    const ImpostorPace& pace;
    std::string rel = {};       // below assets/
    core::Sha256 cached = {};   // the cache's key of the file's bytes
    assets::ImpostorBlob blob = {};
    bool have = false;

    std::string absent(bool exists, const std::string& reason) const {
        return "impostor capture assets/" + rel + (exists ? " is stale (" + (reason.empty() ? std::string("sources hash mismatch") : reason) + ")" : std::string(" is missing"));
    }

    bool make(std::string& why) {
        std::unique_ptr<Renderer> own;
        if (how.renderer == nullptr) { own = device.renderer(why); if (own == nullptr) return false; }
        return capture_on_device(how.renderer != nullptr ? *how.renderer : *own, db, pi, in, pace, blob, why);
    }

    bool obtain(std::string& why) {
        if (have) return true;
        bool exists = false;
        std::string reason;
        if (read_impcap_file(db, rel, in.project, blob, exists, reason)) return have = true;
        const bool may = how.capture && !db.derivations().read_only();
        std::vector<std::uint8_t> bytes;
        assets::ImpostorCapture held;
        if (db.derivations().has(cached) && db.derivations().read(cached, bytes) && assets::deserialize_impostor_capture(bytes, held) && held.sources_hash == in.project) {
            blob = std::move(held.blob);
        } else {
            if (!may) { why = absent(exists, reason) + "; run \"jage impostor capture --write\""; return false; }
            if (std::string refused; !make(refused)) { why = absent(exists, reason) + " and was not made: " + refused + "; \"jage impostor capture --write\" makes it on a machine with one"; return false; }
            bytes = assets::serialize_impostor_capture(assets::ImpostorCapture{in.project, blob});
            (void)db.derivations().write(cached, bytes);
        }
        if (how.write_captures) {
            if (!write_capture_file(db, rel, bytes, why)) return false;
            pi.written = true;
            if (how.wrote_capture != nullptr) *how.wrote_capture = true;
        }
        return have = true;
    }
};

enum class Derived { Made, Cold, Absent, Refused };  // Absent: a built game was packed without it, its mesh draws

Derived derive_one(assets::Database& db, std::string_view profile, const assets::TextureTable* table, const ImpostorDerivation& how, ImpostorCaptureDevice& device, const ImpostorPace& pace,
                   std::vector<std::shared_ptr<const assets::Model>>& held_models, ProjectImpostor& pi, std::string& why) {
    using Clock = std::chrono::steady_clock;
    const auto ms_since = [](Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); };
    ImpostorInputs in;
    if (!read_impostor_inputs(db, pi, table, &how, held_models, in, why)) return Derived::Refused;
    pi.source = impostor_source_record(in);
    const core::Sha256 sources_hash = db.derivations().relaxed_key(in.shipped);
    pi.derivation = assets::impostor_derivation_key(sources_hash, pi.settings);
    pi.packed_derivation = assets::impostor_packed_key(pi.derivation, profile);

    GraphCapture capture{db, pi, in, how, device, pace};
    if (in.any_graph) {
        const core::Sha256 key = assets::impostor_capture_key(in.project, pi.settings);
        capture.rel = assets::impostor_capture_relative_path(key);
        capture.cached = db.derivations().relaxed_key(key);
        pi.capture_path = "assets/" + capture.rel;
    }
    const auto unmade = [&] {
        if (in.any_graph && !pi.parts.empty())
            why = "the " + std::to_string(pi.parts.size()) + " parts of level " + std::to_string(pi.level) + " draw in its place: " + (why.empty() ? "impostor capture derivation failed" : why);
        else if (in.any_graph)
            why = "mesh " + (in.parts.front().mesh.name.empty() ? pi.mesh : in.parts.front().mesh.name) + " with material " + (in.sources.front().empty() ? pi.material : in.sources.front()) + " draws in its place: " +
                  (why.empty() ? "impostor capture derivation failed" : why);
        return Derived::Refused;
    };
    // whoever made it while this one waited for its turn left it in the cache
    std::unique_lock<std::mutex> turn(making_turn(), std::defer_lock);
    if (!how.warm_only && (how.need_raw_atlases || (how.write_captures && in.any_graph) || !db.derivations().has(pi.packed_derivation)) &&
        !take_turn(turn, [&] { return pace.go_on(0.0); })) { why = "it was stopped"; return Derived::Refused; }
    // a build's captures lie in their files before anything of the warm cache counts
    if (bool exists = false; in.any_graph && how.write_captures && !capture_file_current(db, capture.rel, in.project, exists) && !capture.obtain(why)) return unmade();

    bool cold = false;
    const auto bake = [&](assets::ImpostorBlob& blob, std::string& perr) {
        if (how.warm_only) { cold = true; return false; }
        if (in.any_graph) { if (!capture.obtain(perr)) return false; blob = std::move(capture.blob); capture.have = false; return true; }
        core::Sha256Stream unused;
        const MaterialTextureLoader load = bake_texture_loader(db, table);
        const MaterialTextureImportLoader imports = bake_import_loader(db, unused);
        std::vector<std::string> again;
        for (std::size_t p = 0; p < in.parts.size(); ++p)
            if (!impostor_surface(in.materials[p], load, in.parts[p].surface, again, perr, imports)) return false;
        if (!pace.go_on(0.0)) { perr = "the bake was stopped"; return false; }
        bool baked = false;
        pace.run([&] { baked = assets::bake_impostor(in.parts, pi.settings, blob, perr, &pi.issues, [&] { return pace.go_on(0.0); }); });
        return baked;
    };
    if (how.need_raw_atlases) {
        const auto start = Clock::now();
        std::vector<std::uint8_t> raw;
        const auto produce = [&](std::vector<std::uint8_t>& res) {
            assets::ImpostorBlob b;
            if (!bake(b, why)) return false;
            res = assets::serialize_impostor(b);
            pi.baked = true;
            return true;
        };
        bool ok = db.derivations().derive(pi.derivation, produce, raw);
        if (ok && !assets::deserialize_impostor(raw, pi.blob)) {
            // a broken entry is made anew
            raw.clear();
            ok = !pi.baked && produce(raw) && assets::deserialize_impostor(raw, pi.blob);
            if (ok) (void)db.derivations().write(pi.derivation, raw);
        }
        if (!ok) return cold ? Derived::Cold : unmade();
        pi.bake_ms = ms_since(start);
        const auto encode = Clock::now();
        if (!assets::derive_impostor_textures(db.derivations(), pi.blob, pi.derivation, profile, pi.textures, why, &pi.encoded)) return Derived::Refused;
        pi.encode_ms = ms_since(encode);
        pi.texture_derivation = assets::impostor_texture_key(pi.derivation, profile);
    } else {
        assets::PackedImpostor packed;
        bool produced = false, absent = false;
        const auto produce = [&](assets::PackedImpostor& dst, std::string& perr) {
            if (db.derivations().read_only()) { absent = true; return false; }
            const auto start = Clock::now();
            if (!bake(pi.blob, perr)) return false;
            pi.baked = true;
            pi.bake_ms = ms_since(start);
            const auto encode = Clock::now();
            if (!pace.go_on(0.0)) { perr = "the bake was stopped"; return false; }
            bool encoded = false;
            pace.run([&] { encoded = assets::encode_impostor_textures(pi.blob, profile, dst.textures, perr); });
            if (!encoded) return false;
            pi.encoded = true;
            pi.encode_ms = ms_since(encode);
            dst.header = assets::impostor_header(pi.blob);
            return true;
        };
        if (!assets::derive_packed_impostor(db.derivations(), pi.packed_derivation, produce, packed, why, &produced)) {
            if (absent && db.derivations().first_missing_report(pi.packed_derivation))
                core::emit(core::Severity::Warning, "renderer", pi.name + ": missing packed impostor " + pi.packed_derivation.hex() + ", drawing the mesh");
            return absent ? Derived::Absent : cold ? Derived::Cold : unmade();
        }
        pi.packed_hit = !produced;
        if (!pi.baked) pi.blob = assets::impostor_blob_from_header(packed.header);
        pi.textures = std::move(packed.textures);
        pi.texture_derivation = pi.packed_derivation;
    }
    if (pi.baked) g_impostor_bakes.fetch_add(1, std::memory_order_relaxed);
    if (pi.packed_hit) g_impostor_packed_hits.fetch_add(1, std::memory_order_relaxed);
    return Derived::Made;
}

}  // namespace

std::string DeviceWatch::failure() const {
    if (std::string lost = device.lost_reason(); !lost.empty()) return "the graphics device was lost: " + lost;
    if (device.gpu_errors() != errors) return "work on the graphics device failed";
    if (device.refused_submits() != refused) return "the graphics device refused the work";
    return {};
}

ImpostorCaptureDevice::ImpostorCaptureDevice() = default;
ImpostorCaptureDevice::~ImpostorCaptureDevice() = default;
void ImpostorCaptureDevice::close() noexcept { watch_.reset(); device_.reset(); }

std::unique_ptr<Renderer> ImpostorCaptureDevice::renderer(std::string& error) {
    if (failed()) { close(); lost_ = true; }
    if (device_ == nullptr) {
        rhi::DeviceDesc dd;
        dd.validation = false;
        device_ = rhi::create_device(dd);
        // from its creation on: its own start submits too
        if (device_ != nullptr) { watch_.emplace(*device_); watch_->errors = watch_->refused = 0; }
    } else {
        // the capture before let go of its textures outside a frame: a frame of their own frees them
        device_->begin_frame();
        device_->end_frame();
        device_->wait_idle();
        device_->reclaim_deferred();
    }
    if (device_ != nullptr && device_->capabilities().backend != rhi::Backend::Null) return std::make_unique<Renderer>(*device_);
    close();
    error = lost_ ? "the graphics device was lost and opens only after a restart" : "a capture needs a graphics device (Metal, D3D12 or Vulkan) and this machine has none";
    return nullptr;
}

bool may_capture(Renderer& renderer) noexcept {
    const rhi::Capabilities& caps = renderer.device().capabilities();
    return caps.backend != rhi::Backend::Null && caps.binding != rhi::BindingModel::TextureSlots;
}

bool impostor_requests(const scene::Document& doc, const RenderSettings& settings, std::vector<ImpostorRequest>& out, std::string& error, std::vector<ImpostorFailure>* failures, std::string_view entity_filter) {
    const schema::Type* impostor_type = nullptr;
    const schema::Type* renderer_type = nullptr;
    std::unordered_map<std::uint64_t, std::size_t> known;
    std::optional<DocumentLodMembers> members;  // read for the first whole group
    bool ok = true;
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr || (!entity_filter.empty() && e->name != entity_filter)) continue;
        const auto iit = e->components.find("Impostor");
        if (iit == e->components.end()) continue;
        const auto unread = [&](const std::string& reason) {
            error += e->name + ": " + reason + "; ";
            ok = false;
            if (failures != nullptr) failures->push_back(ImpostorFailure{e->name, 0, {}, {}, reason, 1});
        };
        ImpostorRequest r;
        if (e->components.contains("LodGroup")) {
            link_renderer_components();
            if (!members) members.emplace(doc);
            std::string why;
            if (!read_group_impostor(doc, *members, *e, r, why)) { unread(why); continue; }
            if (const auto [it, first] = known.try_emplace(r.key, out.size()); !first) { out[it->second].repeats.push_back(e->name); continue; }
            r.entity = id;
            r.document = doc.name();
            r.name = e->name;
            r.settings = impostor_settings(r.component, settings);
            out.push_back(std::move(r));
            continue;
        }
        const auto rit = e->components.find("MeshRenderer");
        if (rit == e->components.end()) { unread("an Impostor needs the entity's MeshRenderer, or a LodGroup whose parts it stands for"); continue; }
        std::vector<schema::Issue> si;
        bool read_ok = false;
        {
            if (impostor_type == nullptr) link_renderer_components();
            const schema::ReadScope read("renderer");
            impostor_type = schema::find_type("Impostor");
            renderer_type = schema::find_type("MeshRenderer");
            if (impostor_type == nullptr || renderer_type == nullptr) { error = "the Impostor and MeshRenderer components are not registered"; return false; }
            read_ok = schema::from_json(*impostor_type, iit->second, &r.component, si, scene::scene_ref_codec()) && schema::from_json(*renderer_type, rit->second, &r.renderer, si, scene::scene_ref_codec());
        }
        if (!read_ok) { unread("the Impostor or MeshRenderer component does not read"); continue; }
        r.key = impostor_key(r.renderer.mesh.id, material_of(r.renderer, 0), r.component, std::span(r.renderer.materials.begin(), r.renderer.materials.end()));
        if (const auto [it, first] = known.try_emplace(r.key, out.size()); !first) { out[it->second].repeats.push_back(e->name); continue; }
        r.entity = id;
        r.document = doc.name();
        r.name = e->name;
        if (const core::json::Value* m = rit->second.find("mesh"); m != nullptr && m->type() == core::json::Type::String) r.mesh = m->as_string();
        if (const core::json::Value* m = rit->second.find("material"); m != nullptr && m->type() == core::json::Type::String) r.material = m->as_string();
        r.settings = impostor_settings(r.component, settings);
        r.overrides = e->components.contains("MaterialOverride");
        out.push_back(std::move(r));
    }
    return ok;
}

bool derive_impostors(assets::Database& db, std::span<const ImpostorRequest> requests, std::string_view profile, std::vector<ProjectImpostor>& out, std::string& error, const ImpostorDerivation& how) {
    if (requests.empty()) return true;
    assets::TextureTableView mounted;
    const assets::TextureTable* table = how.texture_table;
    if (table == nullptr) {
        if (const auto manifest = db.manifest_snapshot(); manifest != nullptr) mounted = assets::project_texture_table(db.root(), *manifest);
        if (mounted.state == assets::TextureTableState::Ready) table = mounted.table.get();
    }
    ImpostorCaptureDevice own_device;
    ImpostorCaptureDevice& device = how.device != nullptr ? *how.device : own_device;
    std::optional<core::Work> work;
    if (!how.warm_only) work.emplace("Bake impostors", true);
    ImpostorPace pace = how.pace;
    std::atomic<bool> stopped{false};  // a bake asks from its workers
    pace.go_on = [&](double ms) {
        if ((!how.pace.go_on || how.pace.go_on(ms)) && !(work && work->cancelled())) return true;
        stopped.store(true, std::memory_order_relaxed);
        return false;
    };
    std::map<std::string, std::pair<std::string, std::size_t>> refused;  // per reason the first entity and how many: one line a material
    std::vector<std::shared_ptr<const assets::Model>> held_models;       // the model materials' intermediates, read once for the bake
    std::uint64_t seen = 0;
    bool ok = true;
    for (const ImpostorRequest& request : requests) {
        if (work) {
            work->step(request.name, seen++, requests.size());
            if (work->cancelled()) {
                error = "cancelled: the impostors baked so far stay in the cache";
                if (how.failures != nullptr) how.failures->push_back(ImpostorFailure{request.name, request.key, request.mesh, request.material, "it was cancelled", 1 + request.repeats.size(), ImpostorFailure::Cause::Cancelled});
                return false;
            }
        }
        ProjectImpostor pi;
        static_cast<ImpostorRequest&>(pi) = request;
        std::string why;
        stopped.store(false, std::memory_order_relaxed);
        std::optional<DeviceWatch> given;
        if (how.renderer != nullptr) given.emplace(how.renderer->device());
        switch (derive_one(db, profile, table, how, device, pace, held_models, pi, why)) {
            case Derived::Made: out.push_back(std::move(pi)); break;
            case Derived::Cold: if (how.cold != nullptr) how.cold->push_back(ImpostorCold{request.key, pi.packed_derivation}); break;
            case Derived::Absent: break;
            case Derived::Refused: {
                ok = false;
                refused.try_emplace(why, request.name, 0).first->second.second += 1 + request.repeats.size();
                using Cause = ImpostorFailure::Cause;
                const Cause cause = work && work->cancelled() ? Cause::Cancelled : stopped.load(std::memory_order_relaxed) ? Cause::Stopped : device.failed() || (given && !given->failure().empty()) ? Cause::Device : Cause::Sources;
                if (how.failures != nullptr) how.failures->push_back(ImpostorFailure{request.name, request.key, request.mesh, request.material, why, 1 + request.repeats.size(), cause});
                break;
            }
        }
    }
    for (const auto& [reason, who] : refused) error += who.first + (who.second > 1 ? " and " + std::to_string(who.second - 1) + " more" : "") + ": no impostor, " + reason + "; ";
    return ok;
}

bool derive_project_impostors(scene::Project&, assets::Database& db, const scene::Document& doc, const RenderSettings& settings, std::string_view profile, std::vector<ProjectImpostor>& out, std::string& error,
                              const ImpostorDerivation& how) {
    std::vector<ImpostorRequest> requests;
    const bool read = impostor_requests(doc, settings, requests, error, how.failures);
    return derive_impostors(db, requests, profile, out, error, how) && read;
}

bool capture_project_impostors(Renderer* renderer, scene::Project&, assets::Database& db, const scene::Document& doc, const RenderSettings& settings,
                               std::string_view entity_filter, bool write_files, std::vector<ProjectImpostor>& out, std::string& error) {
    std::vector<ImpostorRequest> requests;
    bool ok = impostor_requests(doc, settings, requests, error, nullptr, entity_filter);
    ImpostorCaptureDevice device;
    std::vector<std::shared_ptr<const assets::Model>> held_models;
    core::Work work("Capture impostors", true);
    ImpostorPace pace;
    pace.go_on = [&work](double) { return !work.cancelled(); };
    std::uint64_t seen = 0;
    bool wrote_any = false;
    const assets::KeepModels keep;
    for (const ImpostorRequest& request : requests) {
        work.step(request.name, seen++, requests.size());
        if (work.cancelled()) { error += "cancelled: the captures made so far stay; "; ok = false; break; }
        ProjectImpostor pi;
        static_cast<ImpostorRequest&>(pi) = request;
        ImpostorInputs in;
        std::string why;
        const auto refuse = [&] { error += request.name + ": " + why + "; "; ok = false; };
        if (!read_impostor_inputs(db, pi, nullptr, nullptr, held_models, in, why)) { refuse(); continue; }
        if (!in.any_graph) continue;
        const core::Sha256 key = assets::impostor_capture_key(in.project, pi.settings);
        const std::string rel = assets::impostor_capture_relative_path(key);
        pi.capture_path = "assets/" + rel;
        pi.derivation = assets::impostor_derivation_key(db.derivations().relaxed_key(in.shipped), pi.settings);
        std::unique_ptr<Renderer> own;
        if (renderer == nullptr) { own = device.renderer(why); if (own == nullptr) { refuse(); continue; } }
        const auto start = std::chrono::steady_clock::now();
        {
            std::unique_lock<std::mutex> turn(making_turn(), std::defer_lock);
            if (!take_turn(turn, [&work] { return !work.cancelled(); })) { why = "it was cancelled"; refuse(); continue; }
            if (!capture_on_device(renderer != nullptr ? *renderer : *own, db, pi, in, pace, pi.blob, why)) { refuse(); continue; }
        }
        pi.bake_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        pi.baked = true;
        const std::vector<std::uint8_t> bytes = assets::serialize_impostor_capture(assets::ImpostorCapture{in.project, pi.blob});
        if (!db.derivations().read_only()) (void)db.derivations().write(db.derivations().relaxed_key(key), bytes);
        if (write_files) {
            if (!write_capture_file(db, rel, bytes, why)) { refuse(); continue; }
            wrote_any = pi.written = true;
        }
        out.push_back(std::move(pi));
    }
    if (wrote_any) {
        db.set_listing(assets::Listing::Assign);
        db.scan();
        if (!db.save_manifest()) { error += "failed to update assets.manifest.json; "; ok = false; }
    }
    return ok;
}

namespace {

// ---- jage impostor bake | inspect ---------------------------------------------------------

core::json::Value impostor_json(const std::string& name, const assets::ImpostorBlob& b, const assets::ImpostorTextures& t, bool baked, double bake_ms, bool encoded, double encode_ms, const std::string& derivation, const std::vector<std::string>& issues, bool packed_hash = false, const std::string& capture_path = {}) {
    using core::json::Object;
    using core::json::Value;
    const bool has_emission = !t.emission.mips.empty() || !b.emission.empty();
    Object o;
    o.emplace_back("name", Value(name));
    o.emplace_back("layout", Value(std::string(assets::impostor_layout_name(b.settings.layout))));
    o.emplace_back("frames", Value(static_cast<std::int64_t>(b.settings.frames)));
    o.emplace_back("frame_size", Value(static_cast<std::int64_t>(b.settings.frame_size)));
    o.emplace_back("supersample", Value(static_cast<std::int64_t>(b.settings.supersample)));
    const std::uint32_t fw = b.frame_width > 0 ? b.frame_width : b.settings.frame_size;
    const std::uint32_t fh = b.frame_height > 0 ? b.frame_height : b.settings.frame_size;
    const std::uint32_t aw = b.atlas_width > 0 ? b.atlas_width : b.atlas_size;
    const std::uint32_t ah = b.atlas_height > 0 ? b.atlas_height : b.atlas_size;
    o.emplace_back("frame_width", Value(static_cast<std::int64_t>(fw)));
    o.emplace_back("frame_height", Value(static_cast<std::int64_t>(fh)));
    o.emplace_back("atlas_width", Value(static_cast<std::int64_t>(aw)));
    o.emplace_back("atlas_height", Value(static_cast<std::int64_t>(ah)));
    o.emplace_back("atlas_size", Value(static_cast<std::int64_t>(b.atlas_size)));
    const double crop_share = static_cast<double>(fw) * static_cast<double>(fh) / (static_cast<double>(b.settings.frame_size) * static_cast<double>(b.settings.frame_size));
    o.emplace_back("crop_share", Value(crop_share));
    o.emplace_back("emission", Value(has_emission));
    o.emplace_back("covered_texels", Value(static_cast<std::int64_t>(b.covered_texels)));
    // distance at which one atlas texel equals one 1080p pixel at a 60-degree vertical field of view
    const double texel_m = 2.0 * static_cast<double>(b.radius) / static_cast<double>(b.settings.frame_size);
    const double one_to_one_m = texel_m * 1080.0 / (2.0 * 0.5773502691896257);
    o.emplace_back("texel_1080p_distance_m", Value(one_to_one_m));
    o.emplace_back("emission_scale", Value(static_cast<double>(b.emission_scale)));
    o.emplace_back("normals_away", Value(static_cast<double>(b.away)));
    o.emplace_back("transmission_scale", Value(static_cast<double>(b.transmission_scale)));
    auto vec_arr = [](const float* p, std::size_t n) {
        core::json::Array arr;
        for (std::size_t i = 0; i < n; ++i) arr.emplace_back(static_cast<double>(p[i]));
        return Value(std::move(arr));
    };
    o.emplace_back("transmission_tint", vec_arr(b.transmission_tint, 3));
    o.emplace_back("translucency", vec_arr(b.translucency, 5));
    o.emplace_back("terrain_blend", vec_arr(b.terrain_blend, 4));
    o.emplace_back("sky_share", vec_arr(b.sky_share, 4));
    o.emplace_back("cutoff", Value(static_cast<double>(b.cutoff)));
    o.emplace_back("wind", vec_arr(b.wind, 3));
    if (!capture_path.empty()) o.emplace_back("capture_path", Value(capture_path));
    Object enc;
    for (const auto& [atlas, blob] : {std::pair<const char*, const assets::TextureBlob*>{"albedo", &t.albedo}, {"normal", &t.normal}, {"depth", &t.depth}, {"surface", &t.surface}, {"emission", &t.emission}}) {
        if (blob->mips.empty()) continue;
        Object a;
        a.emplace_back("format", Value(std::string(rhi::format_name(blob->format))));
        a.emplace_back("width", Value(static_cast<std::int64_t>(blob->width)));
        a.emplace_back("height", Value(static_cast<std::int64_t>(blob->height)));
        a.emplace_back("mips", Value(static_cast<std::int64_t>(blob->mips.size())));
        std::uint64_t bytes = 0;
        for (const assets::TextureMip& m : blob->mips) bytes += m.bytes.size();
        a.emplace_back("bytes", Value(static_cast<std::int64_t>(bytes)));
        enc.emplace_back(atlas, Value(std::move(a)));
    }
    o.emplace_back("textures", Value(std::move(enc)));
    o.emplace_back("gpu_bytes", Value(static_cast<std::int64_t>(assets::impostor_texture_bytes(t))));
    const std::uint64_t sq = static_cast<std::uint64_t>(b.settings.frames) * b.settings.frame_size;
    const std::uint64_t level0 = sq * sq * 4;
    o.emplace_back("rgba8_bytes", Value(static_cast<std::int64_t>(level0 * (has_emission ? 4 : 3) * 4 / 3)));
    core::json::Array centre;
    for (const float c : b.center) centre.emplace_back(static_cast<double>(c));
    o.emplace_back("center", Value(std::move(centre)));
    o.emplace_back("radius", Value(static_cast<double>(b.radius)));
    const std::vector<std::uint8_t> hash_bytes = (packed_hash || b.albedo.empty()) ? assets::serialize_packed_impostor(assets::PackedImpostor{assets::impostor_header(b), t}) : assets::serialize_impostor(b);
    o.emplace_back("sha256", Value(core::sha256(hash_bytes).hex()));
    o.emplace_back("texture_sha256", Value(core::sha256(assets::serialize_impostor_textures(t)).hex()));
    if (!derivation.empty()) o.emplace_back("derivation", Value(derivation));
    o.emplace_back("baked", Value(baked));
    o.emplace_back("bake_ms", Value(bake_ms));
    o.emplace_back("encoded", Value(encoded));
    o.emplace_back("encode_ms", Value(encode_ms));
    core::json::Array is;
    for (const std::string& i : issues) is.emplace_back(i);
    o.emplace_back("issues", Value(std::move(is)));
    return Value(std::move(o));
}

bool write_atlases(const std::string& dir, const std::string& name, const assets::ImpostorBlob& b, const core::json::Value& meta) {
    assets::Image albedo, normal, depth, surface, emission;
    assets::impostor_images(b, albedo, normal, depth, surface, emission);
    if (!platform::create_directories(dir)) return false;
    std::string safe = name;
    for (char& c : safe) if (c == '/' || c == '\\' || c == ':' || c == ' ') c = '_';
    const std::string base = platform::join(dir, safe);
    const std::string text = core::json::write(meta) + "\n";
    bool ok = platform::write_file(base + ".albedo.png", assets::encode_png(albedo)) && platform::write_file(base + ".normal.png", assets::encode_png(normal)) &&
              platform::write_file(base + ".depth.png", assets::encode_png(depth)) && platform::write_file(base + ".surface.png", assets::encode_png(surface)) &&
              platform::write_text(base + ".json", text);
    if (ok && !b.emission.empty()) ok = platform::write_file(base + ".emission.png", assets::encode_png(emission));
    return ok;
}

void print_impostor(core::Progress& progress, const std::string& name, const assets::ImpostorBlob& b, const assets::ImpostorTextures& t, const char* how, double ms) {
    const std::uint32_t fw = b.frame_width > 0 ? b.frame_width : b.settings.frame_size;
    const std::uint32_t fh = b.frame_height > 0 ? b.frame_height : b.settings.frame_size;
    const std::uint32_t aw = b.atlas_width > 0 ? b.atlas_width : b.atlas_size;
    const std::uint32_t ah = b.atlas_height > 0 ? b.atlas_height : b.atlas_size;
    const double crop_pct = 100.0 * static_cast<double>(fw) * static_cast<double>(fh) / (static_cast<double>(b.settings.frame_size) * static_cast<double>(b.settings.frame_size));
    const double texel_m = 2.0 * static_cast<double>(b.radius) / static_cast<double>(b.settings.frame_size);
    const double one_to_one_m = texel_m * 1080.0 / (2.0 * 0.5773502691896257);
    const std::uint64_t sq = static_cast<std::uint64_t>(b.settings.frames) * b.settings.frame_size;
    progress.print("%s: %s, %u x %u frames of %u x %u (crop %.0f%% of %u), atlas %u x %u, %u texels covered, 1:1 at %.1f m (1080p), %s in %.1f ms; GPU %.2f MiB (%s albedo%s, %s normal, %s depth, %s half surface) against %.2f MiB as RGBA8\n",
                name.c_str(), std::string(assets::impostor_layout_name(b.settings.layout)).c_str(), b.settings.frames, b.settings.frames, fw, fh, crop_pct, b.settings.frame_size, aw, ah, b.covered_texels, one_to_one_m, how, ms,
                static_cast<double>(assets::impostor_texture_bytes(t)) / 1048576.0, std::string(rhi::format_name(t.albedo.format)).c_str(), b.emission.empty() ? "" : "+emission",
                std::string(rhi::format_name(t.normal.format)).c_str(), std::string(rhi::format_name(t.depth.format)).c_str(), std::string(rhi::format_name(t.surface.format)).c_str(),
                static_cast<double>(sq * sq * 4 * (b.emission.empty() ? 3 : 4) * 4 / 3) / 1048576.0);
}

// The entities one derived impostor stands for.
std::vector<std::string> names_of(const ProjectImpostor& pi) {
    std::vector<std::string> names{pi.name};
    names.insert(names.end(), pi.repeats.begin(), pi.repeats.end());
    return names;
}
int cmd_impostor_run(std::span<const std::string_view> args, core::Progress& progress) {
    static const char* const kUsage = "usage: jage impostor bake|inspect <project> <scene> [--profile <name>] [--entity <name>] [--out <dir>] [--report <file>] [--progress]\n"
                                      "       jage impostor capture <project> <scene> [--profile <name>] [--entity <name>] [--write] [--report <file>] [--progress]\n"
                                      "       jage impostor preview <project> <prefab|scene|tree.json> [--entity <id or name>] [--screen-fraction <0..1>] [--profile <name>] --out <png> [--report <file>] [--progress]\n";
    if (!args.empty() && args[0] == "preview") return cmd_impostor_preview(args, progress);
    if (args.size() < 2 || (args[0] != "bake" && args[0] != "inspect" && args[0] != "capture")) { std::printf("%s", kUsage); return 2; }
    const bool inspect = args[0] == "inspect";
    const bool capture = args[0] == "capture";
    bool write_files = false;
    std::string out_dir, report, profile_name, entity;
    const auto* built_in = args.size() < 3 || args[2].starts_with("--") ? impostor_sources.find(args[1]) : nullptr;
    assets::ImpostorSettings tree_settings;
    for (std::size_t i = 2; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        if (args[i] == "--progress") continue;
        if (args[i] == "--out" && has) out_dir = std::string(args[++i]);
        else if (args[i] == "--report" && has) report = std::string(args[++i]);
        else if (args[i] == "--profile" && has) profile_name = std::string(args[++i]);
        else if (args[i] == "--entity" && has) entity = std::string(args[++i]);
        else if (args[i] == "--write" && capture) write_files = true;
        else if (built_in && has && built_in->option(args[i], args[i + 1], tree_settings)) ++i;
        else if (!built_in && i == 2) continue;  // the scene name
        else { std::printf("unknown argument %s\n%s", std::string(args[i]).c_str(), kUsage); return 2; }
    }
    if (capture && built_in) { std::printf("capture takes <project> <scene>\n%s", kUsage); return 2; }
    if (inspect && out_dir.empty()) { std::printf("inspect needs --out <dir>\n"); return 2; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    core::json::Array entries;
    int status = 0;
    if (built_in) {
        const assets::ImpostorPart tree = built_in->build();
        assets::ImpostorBlob blob;
        assets::ImpostorTextures textures;
        std::string error;
        std::vector<std::string> issues;
        const auto start = std::chrono::steady_clock::now();
        if (!assets::bake_impostor(std::span<const assets::ImpostorPart>(&tree, 1), tree_settings, blob, error, &issues)) { progress.print("%s\n", error.c_str()); return 1; }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        const auto encode_start = std::chrono::steady_clock::now();
        if (!assets::encode_impostor_textures(blob, profile_name, textures, error)) { progress.print("%s\n", error.c_str()); return 1; }
        const double encode_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - encode_start).count();
        const core::json::Value meta = impostor_json(std::string(built_in->name), blob, textures, true, ms, true, encode_ms, {}, issues);
        print_impostor(progress, std::string(built_in->name), blob, textures, "baked", ms);
        progress.print("  encoded in %.1f ms; sha256 %s, textures %s\n", encode_ms, meta.find("sha256")->as_string().c_str(), meta.find("texture_sha256")->as_string().c_str());
        if (!out_dir.empty() && !write_atlases(out_dir, std::string(built_in->name), blob, meta)) { progress.print("cannot write %s\n", out_dir.c_str()); return 1; }
        entries.push_back(meta);
    } else {
        if (args.size() < 3) { std::printf("%s", kUsage); return 2; }
        scene::Project project;
        std::string error;
        if (!project.open(args[1], error)) { progress.print("%s\n", error.c_str()); return 1; }
        const shaders::ProjectRootScope root_scope(project.resolved_root());
        RenderSettings settings;
        {
            // the profile's renderer keys: impostor_frames and impostor_frame_size where a component leaves 0
            const core::json::Value* profile_settings = nullptr;
            for (const scene::Profile& pr : project.profiles()) if (pr.name == profile_name) profile_settings = &pr.settings;
            std::vector<std::string> issues;
            render_settings_from_json(project_renderer_json(project.settings(), profile_settings, profile_name), settings, issues);
            for (const std::string& i : issues) progress.print("%s\n", i.c_str());
        }
        scene::Document doc;
        std::vector<scene::Issue> issues;
        std::string why;
        if (!project.load_document(args[2], doc, issues, why)) { progress.print("cannot load scene %s: %s\n", std::string(args[2]).c_str(), why.c_str()); return 1; }
        scene::PrefabCache loaded;
        const scene::PrefabLoader loader = scene::project_prefab_loader(project, loaded);
        scene::Document expanded;
        (void)scene::expand_prefabs(doc, loader, expanded, issues, loaded);
        assets::Database db(project.resolved_root());
        if (!db.open()) { progress.print("the project's asset database did not open\n"); return 1; }
        db.set_listing(assets::Listing::Refuse);
        if (const std::string refusal = assets::unlisted_refusal(db); !refusal.empty()) { progress.print("%s\n", refusal.c_str()); return 1; }
        db.scan();
        std::vector<ProjectImpostor> impostors;
        if (capture) {
            if (!capture_project_impostors(nullptr, project, db, expanded, settings, entity, write_files, impostors, error)) { progress.print("%s\n", error.c_str()); status = 1; }
            for (ProjectImpostor& pi : impostors) {
                std::string enc_err;
                const auto enc_start = std::chrono::steady_clock::now();
                if (assets::encode_impostor_textures(pi.blob, profile_name, pi.textures, enc_err)) {
                    pi.encoded = true;
                    pi.encode_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - enc_start).count();
                } else {
                    pi.issues.push_back("encoding failed: " + enc_err);
                }
                for (const std::string& name : names_of(pi)) {
                    entries.push_back(impostor_json(name, pi.blob, pi.textures, pi.baked, pi.bake_ms, pi.encoded, pi.encode_ms, pi.derivation.hex(), pi.issues, false, pi.capture_path));
                    print_impostor(progress, name, pi.blob, pi.textures, write_files ? "captured and written" : "captured", pi.bake_ms);
                }
                if (write_files && !pi.capture_path.empty()) progress.print("  capture: %s\n", pi.capture_path.c_str());
                for (const std::string& i : pi.issues) progress.print("  %s\n", i.c_str());
            }
            if (impostors.empty() && status == 0) progress.print("no shader-graph Impostor components in %s\n", std::string(args[2]).c_str());
        } else {
            if (!derive_project_impostors(project, db, expanded, settings, profile_name, impostors, error, ImpostorDerivation{.need_raw_atlases = inspect})) { progress.print("%s\n", error.c_str()); status = 1; }
            for (const ProjectImpostor& pi : impostors) {
                for (const std::string& name : names_of(pi)) {
                    if (!entity.empty() && name != entity) continue;
                    const bool baked = pi.baked && name == pi.name;
                    const core::json::Value meta = impostor_json(name, pi.blob, pi.textures, baked, pi.bake_ms, pi.encoded, pi.encode_ms, pi.derivation.hex(), pi.issues, !inspect, pi.capture_path);
                    print_impostor(progress, name, pi.blob, pi.textures, baked ? "baked" : "from the cache", pi.bake_ms);
                    for (const std::string& i : pi.issues) progress.print("  %s\n", i.c_str());
                    if (inspect && !write_atlases(out_dir, name, pi.blob, meta)) { progress.print("cannot write %s\n", out_dir.c_str()); return 1; }
                    entries.push_back(meta);
                }
            }
            if (impostors.empty() && status == 0) progress.print("no Impostor components in %s\n", std::string(args[2]).c_str());
        }
    }
    if (!report.empty()) {
        const std::string text = core::json::write(core::json::Value(std::move(entries))) + "\n";
        if (!platform::write_text(report, text)) { progress.print("cannot write %s\n", report.c_str()); return 1; }
    }
    return status;
}

int cmd_impostor(std::span<const std::string_view> args) {
    core::Progress progress(core::Progress::progress_requested(args));
    const core::WorkRecords records(progress);
    const int code = cmd_impostor_run(args, progress);
    if (!progress.on() || code == 2) return code;  // a usage error begins no record
    return code == 0 ? progress.succeed(core::json::Value(core::json::Object{{"text", core::json::Value(progress.last_line())}})) : progress.refuse(progress.last_line(), code);
}

}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("impostor", "renderer", "bake, capture (GPU shader-graph atlases) and inspect the octahedral impostors of a scene's Impostor components, or draw a tree beside its impostor (preview)", "bake|inspect <project> <scene> [--profile <name>] [--entity <name>] [--out <dir>] [--report <file>] [--progress] | capture <project> <scene> [--profile <name>] [--entity <name>] [--write] [--report <file>] [--progress] | preview <project> <prefab|scene|tree.json> [--entity <id or name>] [--screen-fraction <0..1>] [--profile <name>] --out <png> [--report <file>] [--progress]", &jage::renderer::cmd_impostor, None,
             {.values = "profile entity screen-fraction",
              .paths = "out report",
              .flags = "progress write",
              .start = [](auto a) -> std::size_t { return a[0] == "preview" ? 3 : 2; }});
