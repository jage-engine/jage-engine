// source: own, manual 21 "Graph materials"

// Shader graph materials: the record from the graph's surface options and the property block.
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/derived_textures.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/material_types.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/shadergraph/tools.hpp"

namespace jage::renderer {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
namespace sg = shadergraph;

std::uint32_t bits(float f) { std::uint32_t u; std::memcpy(&u, &f, 4); return u; }

// The default textures of a graph's texture properties by the default type a graph file stores (white, black, grey, bump, linearGrey, red).
std::uint32_t default_texture(TextureStore& textures, sg::TextureDefault d) {
    switch (d) {
        case sg::TextureDefault::Black: { const std::uint8_t p[4] = {0, 0, 0, 0}; return textures.add_rgba8("$sg-black", 1, 1, p, false, rhi::BindlessResidency::Global); }
        case sg::TextureDefault::Grey: { const std::uint8_t p[4] = {128, 128, 128, 255}; return textures.add_rgba8("$sg-grey", 1, 1, p, true, rhi::BindlessResidency::Global); }
        case sg::TextureDefault::NormalMap: { const std::uint8_t p[4] = {128, 128, 255, 255}; return textures.add_rgba8("$sg-bump", 1, 1, p, false, rhi::BindlessResidency::Global); }
        case sg::TextureDefault::LinearGrey: { const std::uint8_t p[4] = {128, 128, 128, 255}; return textures.add_rgba8("$sg-linear-grey", 1, 1, p, false, rhi::BindlessResidency::Global); }
        case sg::TextureDefault::Red: { const std::uint8_t p[4] = {255, 0, 0, 255}; return textures.add_rgba8("$sg-red", 1, 1, p, false, rhi::BindlessResidency::Global); }
        case sg::TextureDefault::White: break;
    }
    return textures.white();
}

rhi::TextureType expected_texture_type(sg::PropertyType t) noexcept {
    switch (t) {
        case sg::PropertyType::Texture2DArray: return rhi::TextureType::Texture2DArray;
        case sg::PropertyType::Texture3D: return rhi::TextureType::Texture3D;
        case sg::PropertyType::Cubemap: return rhi::TextureType::TextureCube;
        default: return rhi::TextureType::Texture2D;
    }
}
MaterialStore::GraphShader graph_info(std::string path, const sg::GeneratedShader& generated, std::string label, sg::ShaderDomain domain) {
    MaterialStore::GraphShader info{std::move(path), generated.requirements, std::move(label), domain};
    info.units = generated.texture_units;
    info.sampler_texture_types = generated.sampler_texture_types;
    for (const bool global : {false, true}) {
        for (const auto& property : generated.properties) {
            if (property.global != global) continue;
            const auto type = expected_texture_type(property.type);
            if (type != rhi::TextureType::Texture2D || property.type == sg::PropertyType::Texture2D) info.texture_types.push_back(type);
        }
    }
    return info;
}

const char* texture_type_label(rhi::TextureType t) noexcept {
    switch (t) {
        case rhi::TextureType::Texture2D: return "2D";
        case rhi::TextureType::Texture2DArray: return "2D array";
        case rhi::TextureType::Texture3D: return "3D";
        case rhi::TextureType::TextureCube: return "cube";
    }
    return "2D";
}
std::uint32_t resolve_non2d_texture(TextureStore& textures, const sg::PropertySlot& s, const std::string& reference, const MaterialTextureAssetLoader& load_asset,
                                    const MaterialAssetMissing& on_missing, std::vector<std::string>& issues) {
    const rhi::TextureType expected = expected_texture_type(s.type);
    const rhi::BindlessResidency res = s.global ? rhi::BindlessResidency::Global : rhi::BindlessResidency::Window;
    std::uint32_t index = textures.find(reference);
    if (index == 0 && load_asset) {
        assets::TextureFile ta;
        if (load_asset(reference, ta)) {
            if (s.type == sg::PropertyType::Texture3D && ta.kind == assets::TextureFile::Kind::Texture3D) {
                index = textures.add_volume(reference, ta.width, ta.height, ta.depth, ta.rgba8, ta.srgb, res);
                if (index != 0) textures.set_sampler_settings(reference, ta.sampler);
            } else if (s.type == sg::PropertyType::Cubemap && ta.kind == assets::TextureFile::Kind::Cube) {
                std::array<assets::Image, 6> faces;
                for (std::uint32_t f = 0; f < 6; ++f) faces[f] = assets::texture_file_face(ta, f);
                index = textures.add_cube(reference, faces, res);
                if (index != 0) textures.set_sampler_settings(reference, ta.sampler);
            } else {
                const rhi::TextureType file_type = ta.kind == assets::TextureFile::Kind::Texture3D ? rhi::TextureType::Texture3D
                    : ta.kind == assets::TextureFile::Kind::Cube ? rhi::TextureType::TextureCube : rhi::TextureType::Texture2D;
                issues.push_back(s.reference + ": " + reference + " is a " + std::string(texture_type_label(file_type)) + " texture, the " + std::string(texture_type_label(expected)) + " default reads");
                return 0;
            }
        }
    }
    if (index == 0) {
        if (on_missing) on_missing(s.reference, reference);
        issues.push_back(s.reference + ": the " + std::string(sg::property_type_name(s.type)) + " texture " + reference + " is not loaded, the default reads");
        return 0;
    }
    rhi::TextureType actual = expected;
    if (textures.texture_type(reference, actual) && actual != expected) {
        issues.push_back(s.reference + ": " + reference + " is a " + std::string(texture_type_label(actual)) + " texture, the " + std::string(texture_type_label(expected)) + " default reads");
        return 0;
    }
    return index;
}

std::string graph_shader_name(std::uint64_t hash, sg::ShaderDomain domain = sg::ShaderDomain::Mesh) {
    const char* prefix = domain == sg::ShaderDomain::Terrain ? "TerrainGraph" : domain == sg::ShaderDomain::TerrainHoles ? "TerrainGraphHoles" : domain == sg::ShaderDomain::Vegetation ? "VegetationGraph" : "ShaderGraph";
    char name[64];
    std::snprintf(name, sizeof name, "%s:%016llx", prefix, static_cast<unsigned long long>(hash));
    return name;
}

// "textures": {"_MainTex": "textures/a.png"} or {"_MainTex": {"texture": "...", "srgb": false}}
bool texture_entry(const Value& material, const std::string& reference, std::string& texture, bool& srgb, bool& srgb_given) {
    const Value* t = material.find("textures");
    if (t == nullptr || t->type() != Type::Object) return false;
    const Value* e = t->find(reference);
    if (e == nullptr) return false;
    srgb_given = false;
    if (e->type() == Type::String) { texture = e->as_string(); return !texture.empty(); }
    if (e->type() == Type::Object) {
        if (const Value* tex = e->find("texture"); tex != nullptr && tex->type() == Type::String) texture = tex->as_string();
        if (const Value* s = e->find("srgb"); s != nullptr && s->type() == Type::Bool) { srgb = s->as_bool(); srgb_given = true; }
        return !texture.empty();
    }
    return false;
}


// Texture inputs that read data, not colour (normal maps, heightmaps): their textures upload as linear data.
bool linear_input(const sg::Node& n, int port) {
    if (n.setting("type") == "normal" && port == 1) return true;  // Sample Texture 2D (LOD), Triplanar
    if (n.kind == "ParallaxOcclusionMapping") return port == 2;
    if (n.kind == "ParallaxMapping") return port == 1;
    if (n.kind == "NormalFromTexture") return port == 0;
    return false;
}
bool reaches_linear_input(const sg::Graph& g, const std::string& node, int port, int depth) {
    // follows Redirect nodes (elbows) to the input the texture ends in
    for (const sg::Edge& e : g.edges) {
        if (e.from_node != node || e.from_port != port) continue;
        const sg::Node* to = g.find_node(e.to_node);
        if (to == nullptr) continue;
        if (to->kind == "Redirect" && depth < 64) { if (reaches_linear_input(g, to->id, 1, depth + 1)) return true; continue; }
        if (linear_input(*to, e.to_port)) return true;
    }
    return false;
}
std::set<std::string> linear_texture_properties(const sg::Graph& g) {
    std::set<std::string> out;
    for (const sg::Node& n : g.nodes) {
        if (n.kind == "Property") {
            if (const sg::Property* p = g.find_property(n.setting("property")); p != nullptr && reaches_linear_input(g, n.id, 0, 0)) out.insert(p->reference);
        } else {
            // the implicit textures of unconnected inputs (_SGTexture_<node>_<port>)
            for (const int port : {0, 1, 2}) if (linear_input(n, port)) out.insert("_SGTexture_" + n.id + "_" + std::to_string(port));
        }
    }
    return out;
}
// The words of a value property in its slots; false: a texture, a sampler or a type without a value.
bool value_words(sg::PropertyType type, const std::array<float, 16>& v, std::vector<std::uint32_t>& vw) {
    switch (type) {
        case sg::PropertyType::Float: case sg::PropertyType::Boolean: vw[0] = bits(v[0]); return true;
        case sg::PropertyType::Vector2: case sg::PropertyType::Vector3: case sg::PropertyType::Vector4: case sg::PropertyType::Color: for (std::size_t i = 0; i < 4; ++i) vw[i] = bits(v[i]); return true;
        case sg::PropertyType::Matrix2: vw[0] = bits(v[0]); vw[1] = bits(v[1]); vw[2] = bits(v[4]); vw[3] = bits(v[5]); return true;
        case sg::PropertyType::Matrix3: for (std::size_t r = 0; r < 3; ++r) for (std::size_t c = 0; c < 3; ++c) vw[r * 4 + c] = bits(v[r * 4 + c]); return true;
        case sg::PropertyType::Matrix4: for (std::size_t i = 0; i < 16; ++i) vw[i] = bits(v[i]); return true;
        default: return false;
    }
}
std::array<std::uint32_t, 4> tiling_words(const Value& props, const std::string& reference) {
    float st[4] = {1, 1, 0, 0};
    if (const Value* m = props.find(reference + "_ST"); m != nullptr && m->type() == Type::Array) for (std::size_t i = 0; i < 4 && i < m->as_array().size(); ++i) st[i] = static_cast<float>(m->as_array()[i].as_double());
    return {bits(st[0]), bits(st[1]), bits(st[2]), bits(st[3])};
}
}  // namespace

GpuMaterial graph_material_record(const sg::MaterialOptions& o) {
    GpuMaterial m;
    const bool lit = o.material == sg::TargetMaterial::Lit;
    const bool transparent = o.surface == sg::SurfaceType::Transparent;
    if (!lit) m.flags |= kUnlit;
    if (lit && o.workflow == sg::Workflow::Specular) m.flags |= kSpecularWorkflow;
    if (o.alpha_clip) m.flags |= kAlphaClip;
    if (lit && o.clear_coat) m.flags |= kClearCoat;  // the graph's Clear Coat switches the coat on
    if (transparent) m.flags |= kTransparent;
    if (o.face == sg::RenderFace::Both) m.flags |= kDoubleSided;
    const bool preserve = lit && o.preserve_specular;  // Only lit graphs have a specular term.
    if (transparent && preserve && (o.blend == sg::AlphaMode::Alpha || o.blend == sg::AlphaMode::Additive)) m.flags |= kAlphaPremultiply;
    if (transparent && o.blend == sg::AlphaMode::Multiply) m.flags |= kAlphaModulate;
    if (transparent && o.blend == sg::AlphaMode::Additive) m.features |= GpuMaterial::kFeatureAdditiveBlend;
    if (!o.receive_shadows) m.flags |= kReceiveShadowsOff;
    if (!o.cast_shadows) m.flags |= kShadowCastOff;
    if (!o.depth_normals) m.features |= GpuMaterial::kFeatureNoDepthNormals;
    if (o.subsurface == sg::SubsurfaceMode::Leaf) m.features |= GpuMaterial::kFeatureLeaf;
    RenderState rs = urp_render_state(static_cast<SurfaceType>(o.surface), static_cast<BlendMode>(o.blend), preserve, static_cast<RenderFace>(o.face));
    rs.ztest = 1u + static_cast<std::uint32_t>(o.ztest);  // 1 + the graph's compare function
    if (o.zwrite == sg::ZWriteControl::ForceEnabled) rs.depth_write = true;
    else if (o.zwrite == sg::ZWriteControl::ForceDisabled) rs.depth_write = false;
    // alpha to coverage softens the clip edge of an opaque cutout under MSAA
    rs.alpha_to_coverage = o.alpha_to_mask && o.alpha_clip && !transparent;
    if (rs.alpha_to_coverage) m.features |= GpuMaterial::kFeatureAlphaToCoverage;
    m.render_state = make_render_state(rs);
    m.fog_max = lit ? std::clamp(o.fog_max, 0.0f, 1.0f) : 1.0f;
    return m;
}

std::uint32_t add_graph_material(MaterialStore& materials, TextureStore& textures, std::string_view key, const sg::Graph& graph, std::string_view graph_reference, const Value& material,
                                 const MaterialTextureLoader& load, const sg::GenerateOptions& options, std::vector<std::string>& issues, const MaterialTextureImportLoader& load_import, GraphMaterialLayout* layout, const MaterialAssetMissing& on_missing,
                                 const GpuMaterial* base_record, std::span<const GpuTerrainLayer> terrain_layers, std::uint32_t window_hint, const MaterialTextureAssetLoader& load_asset,
                                 const PreparedTerrainGraph* prepared) {
    static const Value kEmpty = Value(Object{});
    if (layout != nullptr) *layout = GraphMaterialLayout{};
    const Value* props_ptr = material.find("properties");
    const Value& props = props_ptr != nullptr && props_ptr->type() == Type::Object ? *props_ptr : kEmpty;
    sg::GenerateOptions opts = options;
    opts.keywords = sg::material_keywords(graph, props);
    if (opts.label.empty()) opts.label = std::string(graph_reference);
    // keywords of global scope and predefined keywords: the renderer's global keywords (Shader.EnableKeyword)
    std::vector<std::string> global_keywords;
    std::vector<MaterialStore::KeywordDomain> domains;
    for (const sg::Keyword& k : graph.keywords)
        if (k.scope == sg::KeywordScope::Global || k.definition == sg::KeywordDefinition::Predefined) {
            global_keywords.push_back(k.reference);
            domains.push_back({k.reference, k.kind == sg::KeywordKind::Enum ? static_cast<int>(k.entries.size()) : 2, k.value});
            opts.keywords[k.reference] = materials.global_keyword(k.reference, k.value);
        }
    const bool ready = prepared != nullptr && prepared->options.domain == opts.domain && prepared->options.keywords == opts.keywords;
    sg::GeneratedShader made;
    if (!ready) made = sg::generate(graph, opts);
    const sg::GeneratedShader& gen = ready ? prepared->generated : made;
    for (const std::string& u : gen.unsupported) issues.push_back("node " + u + " has no JAGE twin: its outputs read zero");
    // the generator's warnings (half precision asked for, a node in a stage it cannot run in): reported, the material draws
    for (const std::string& i : gen.issues) core::emit(core::Severity::Warning, "renderer", "shader graph " + std::string(graph_reference) + ": " + i);
    if (!gen.ok) {
        for (const std::string& e : gen.errors) issues.push_back("graph " + std::string(graph_reference) + ": " + e);
        materials.ensure_default();
        return materials.default_material();
    }
    std::string path = ready ? prepared->generated_path : std::string(), error;
    if (path.empty() && !sg::write_generated(gen, path, error)) {
        issues.push_back(error);
        materials.ensure_default();
        return materials.default_material();
    }
    const std::string name = graph_shader_name(gen.hash, opts.domain);
    materials.set_graph_shader(name, graph_info(path, gen, std::string(graph_reference), opts.domain));
    const sg::MaterialOptions o = sg::material_options(graph, props);
    const bool terrain_domain = sg::is_terrain_domain(opts.domain);
    GpuMaterial record = terrain_domain ? (base_record != nullptr ? *base_record : GpuMaterial{}) : graph_material_record(o);
    if (terrain_domain) {
        if (o.material == sg::TargetMaterial::Lit && o.workflow == sg::Workflow::Specular) record.flags |= kSpecularWorkflow;
        if (o.material == sg::TargetMaterial::Lit && o.clear_coat) record.flags |= kClearCoat;
        if (!o.receive_shadows) record.flags |= kReceiveShadowsOff;
        if (!o.cast_shadows) record.flags |= kShadowCastOff;
        if (!o.depth_normals) record.features |= GpuMaterial::kFeatureNoDepthNormals;
        record.render_state = 0;
        if (record.sampler == 0) record.sampler = textures.sampler();
    } else {
        // the material's own render queue, then the shader's, else the surface's
        if (const Value* q = material.find("render_queue"); q != nullptr && q->type() == Type::Int && q->as_int() > 0) record.queue = static_cast<std::uint32_t>(q->as_int());
        apply_temporal_response(material, record);
        apply_lying_snow(material, record);
        apply_rain_wetness(material, record);
        record.sampler = textures.sampler();
    }
    materials.release_skin_slot_by_key(key);
    std::string bound_skin_profile_key;
    std::int8_t bound_skin_slot = -1;
    if (!terrain_domain && o.material == sg::TargetMaterial::Lit && (o.subsurface == sg::SubsurfaceMode::Skin || o.subsurface == sg::SubsurfaceMode::Transmission)) {
        const bool is_skin = o.subsurface == sg::SubsurfaceMode::Skin;
        if (is_skin && o.clear_coat) {
            core::emit(core::Severity::Error, "renderer", "shader graph material '" + std::string(key) + "' combines subsurface=skin with clear_coat; skin is disabled on this material");
            record.features &= ~GpuMaterial::kFeatureSkin;
        } else {
            const std::string profile_key = o.diffusion_profile.empty() ? std::string("default") : o.diffusion_profile;
            DiffusionProfile resolved_profile;
            if (const DiffusionProfile* known = materials.known_diffusion_profile(profile_key)) resolved_profile = *known;
            if (is_skin) {
                std::uint32_t slot_index = 0;
                if (materials.acquire_diffusion_slot(profile_key, resolved_profile, slot_index, key, &textures)) {
                    const DiffusionProfileSlot* slot = materials.diffusion_profile_slot(slot_index);
                    GpuSkinOverlay ov;
                    ov.lookup_texture = materials.skin_lookup_texture();
                    ov.lookup_sampler = materials.skin_lookup_sampler();
                    ov.slot = slot_index;
                    ov.delta_mask = slot != nullptr ? slot->taps_high.delta_mask : 0u;
                    ov.zero_distance = resolved_profile.is_zero_distance();
                    ov.lobe_sharp = o.skin_lobe_sharp;
                    ov.lobe_broad = o.skin_lobe_broad;
                    ov.lobe_mix = o.skin_lobe_mix;
                    const auto d = resolved_profile.effective_d();
                    ov.d[0] = d[0]; ov.d[1] = d[1]; ov.d[2] = d[2];
                    ov.transmission_tint[0] = resolved_profile.transmission_tint.x;
                    ov.transmission_tint[1] = resolved_profile.transmission_tint.y;
                    ov.transmission_tint[2] = resolved_profile.transmission_tint.z;
                    ov.thickness_remap[0] = resolved_profile.thickness_remap.x;
                    ov.thickness_remap[1] = resolved_profile.thickness_remap.y;
                    record.features |= GpuMaterial::kFeatureSkin;
                    write_skin_overlay(record, ov);
                    bound_skin_profile_key = profile_key;
                    bound_skin_slot = static_cast<std::int8_t>(slot_index);
                }
            } else {
                GpuSkinOverlay ov;
                const auto d = resolved_profile.effective_d();
                ov.d[0] = d[0]; ov.d[1] = d[1]; ov.d[2] = d[2];
                for (std::uint32_t c = 0; c < 3; ++c) if (!(d[c] > 0.0f)) ov.delta_mask |= (1u << c);
                ov.zero_distance = resolved_profile.is_zero_distance();
                ov.transmission_tint[0] = resolved_profile.transmission_tint.x;
                ov.transmission_tint[1] = resolved_profile.transmission_tint.y;
                ov.transmission_tint[2] = resolved_profile.transmission_tint.z;
                ov.thickness_remap[0] = resolved_profile.thickness_remap.x;
                ov.thickness_remap[1] = resolved_profile.thickness_remap.y;
                write_skin_overlay(record, ov);
            }
        }
    }
    std::vector<std::uint32_t> words(static_cast<std::size_t>(gen.block_slots) * 4, 0);
    std::vector<std::uint32_t> texture_words, sampler_state_words;
    std::vector<MaterialStore::GlobalTextureRead> global_textures;
    std::vector<MaterialStore::GraphTextureRef> graph_texture_refs;
    auto stored_layout = std::make_shared<GraphMaterialLayout>();
    stored_layout->gi_albedo = o.gi_albedo;
    const std::set<std::string> linear = linear_texture_properties(graph);
    for (const sg::PropertySlot& s : gen.properties) {
        const sg::Property* p = s.implicit ? nullptr : graph.find_property(s.reference);
        std::array<float, 16> v = s.value;
        // a Global property's value is the renderer's (its default only until set_global_*), not the material's
        if (p != nullptr && !s.global) v = sg::material_property_value(*p, props);
        else if (p != nullptr) v = sg::material_property_value(*p, Value(Object{}));
        std::vector<std::uint32_t> vw(static_cast<std::size_t>(s.global ? s.global_slots : s.slots) * 4, 0u);
        bool texture = false;
        const bool own_value = p != nullptr && !s.global && value_words(s.type, v, vw);
        if (own_value) stored_layout->values.push_back({s.reference, s.type, s.offset * 4});
        switch (s.type) {
            case sg::PropertyType::Float: case sg::PropertyType::Boolean: case sg::PropertyType::Vector2: case sg::PropertyType::Vector3: case sg::PropertyType::Vector4: case sg::PropertyType::Color:
            case sg::PropertyType::Matrix2: case sg::PropertyType::Matrix3: case sg::PropertyType::Matrix4: if (!own_value) (void)value_words(s.type, v, vw); break;
            case sg::PropertyType::SamplerState: vw[0] = textures.sampler(static_cast<std::uint32_t>(s.filter), static_cast<std::uint32_t>(s.wrap)); break;
            case sg::PropertyType::Texture2D: case sg::PropertyType::Texture2DArray: case sg::PropertyType::Texture3D: case sg::PropertyType::Cubemap: {
                std::string reference;
                bool srgb = s.texture_default != sg::TextureDefault::NormalMap && s.texture_default != sg::TextureDefault::LinearGrey && !linear.contains(s.reference), srgb_given = false;
                if (s.global || !texture_entry(material, s.reference, reference, srgb, srgb_given)) reference = s.texture;
                std::uint32_t index = 0, width = 1, height = 1;
                // Cubemaps, arrays and 3D textures resolve by type (loading .texture assets when provided) or take the matching global white default.
                if (s.type != sg::PropertyType::Texture2D && !reference.empty()) {
                    index = resolve_non2d_texture(textures, s, reference, load_asset, on_missing, issues);
                    if (index != 0 && s.type == sg::PropertyType::Texture2DArray) {
                        const auto size = textures.size(reference);
                        if (size[0] > 0) { width = size[0]; height = size[1]; }
                    }
                }
                const bool imported = static_cast<bool>(load_import) && !s.global && s.type == sg::PropertyType::Texture2D;
                if (s.type == sg::PropertyType::Texture2D && !reference.empty()) {
                    std::string store_key;
                    index = find_material_texture(textures, reference, 4, store_key);
                    if (index == 0 && load_asset) {
                        assets::TextureFile file;
                        if (load_asset(reference, file) && file.packed())
                            index = textures.add_packed(store_key, file, s.global ? rhi::BindlessResidency::Global : rhi::BindlessResidency::Window);
                    }
                    rhi::TextureType actual = rhi::TextureType::Texture2D;
                    if (index != 0 && textures.texture_type(store_key, actual) && actual != rhi::TextureType::Texture2D) {
                        issues.push_back(s.reference + ": " + reference + " is a " + std::string(texture_type_label(actual)) + " texture, the 2D default reads");
                        index = 0;
                    }
                    MaterialTextureImport imp;
                    const bool has_imp = imported && load_import(reference, imp);
                    const std::optional<bool> explicit_srgb = srgb_given ? std::optional<bool>(srgb) : std::nullopt;
                    const MaterialTextureSpec spec = resolve_material_texture_spec(MaterialFamily::Surface, s.reference, has_imp ? &imp : nullptr, explicit_srgb, true, s.texture_default, linear.contains(s.reference));
                    const bool is_color = spec.srgb;
                    const bool is_normal = spec.role == assets::TextureRole::Normal;
                    const assets::TextureRole role = spec.role;
                    bool pack_error = false;
                    std::string derr;
                    if (index == 0 && imported) {
                        const TextureBinding bind = texture_binding(spec);
                        index = add_derived_texture(textures, reference, is_color, bind.role == assets::TextureRole::Normal, bind.rgb_normal, true, pack_error, derr, bind.role == assets::TextureRole::Height, store_key);
                    }
                    if (pack_error) {
                        issues.push_back(s.reference + ": " + derr);
                    } else if (index == 0) {
                        assets::Image img;
                        // a global's default texture is read from every bindless window: Global residency
                        if (load && load(reference, img)) {
                            std::string why;
                            if (!prepare_material_image(img, is_color, role, imp.compression, s.reference, reference, why, is_normal)) issues.push_back(std::move(why));
                            else if (imported) index = add_material_image(textures, reference, img, load_import, is_normal, store_key);
                            else {
                                const rhi::BindlessResidency res = s.global ? rhi::BindlessResidency::Global : rhi::BindlessResidency::Window;
                                index = img.format == assets::PixelFormat::RGBA8 ? textures.add_rgba8(store_key, img.width, img.height, img.pixels, is_color, res)
                                      : img.format == assets::PixelFormat::RGBA16 ? textures.add_mips(store_key, std::span<const assets::Image>(&img, 1), res)
                                      : textures.add_image(store_key, img, true, res);
                            }
                        } else {
                            if (on_missing) on_missing(s.reference, reference);
                            issues.push_back(s.reference + ": texture " + reference + " did not load");
                        }
                    }
                    const std::array<std::uint32_t, 2> size = textures.size(store_key);
                    if (index != 0 && size[0] > 0) { width = size[0]; height = size[1]; }
                }
                assets::SamplerSettings resolved_sampler;
                bool own_sampler = false;
                if (index != 0 && !reference.empty()) {
                    MaterialTextureImport imp;
                    if (imported && load_import(reference, imp)) { resolved_sampler = imp.sampler; own_sampler = true; }
                    else if (textures.has_sampler_settings(reference)) { resolved_sampler = textures.sampler_settings(reference); own_sampler = true; }
                    else if (imported) own_sampler = true;
                }
                const std::uint32_t fallback_index = s.type == sg::PropertyType::Texture2DArray ? textures.fallback_white_array() : s.type == sg::PropertyType::Texture3D ? textures.fallback_white_volume() : s.type == sg::PropertyType::Cubemap ? textures.fallback_white_cube() : default_texture(textures, s.texture_default);
                const bool premultiplied = s.type == sg::PropertyType::Texture2D && index != 0 && !reference.empty() && textures.premultiplied(reference);
                if (index == 0) index = fallback_index;
                vw[0] = index;
                vw[1] = own_sampler ? textures.material_sampler(resolved_sampler, reference) : textures.sampler();
                vw[2] = premultiplied ? 1u : 0u;
                texture = true;
                const float ts[4] = {1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height), static_cast<float>(width), static_cast<float>(height)};
                for (std::size_t i = 0; i < 4; ++i) vw[4 + i] = bits(ts[i]);
                if (!s.global && !s.implicit) stored_layout->textures.push_back({s.reference, s.type, s.offset * 4});
                if (!s.global && s.cutout) stored_layout->cutout_words.push_back(s.offset * 4);
                if (!s.global && !reference.empty()) graph_texture_refs.push_back({s.offset * 4, fallback_index, reference, expected_texture_type(s.type)});
                if (s.type == sg::PropertyType::Texture2D) {
                    const std::array<std::uint32_t, 4> st = tiling_words(s.global ? kEmpty : props, s.reference);
                    std::copy(st.begin(), st.end(), vw.begin() + 8);
                    if (!s.global && !s.implicit) stored_layout->tilings.push_back({s.reference, s.type, s.offset * 4 + 8});
                }
                break;
            }
            case sg::PropertyType::Gradient: case sg::PropertyType::VirtualTexture: break;
        }
        const std::size_t w = static_cast<std::size_t>(s.offset) * 4;
        if (s.global) {
            words[w] = materials.global_slot(s.reference, s.global_slots, vw);
            if (s.reference == "_BaseColor" || s.reference == "_EmissionColor" || s.reference == "_BaseMap" || s.reference == "_EmissionMap")
                stored_layout->gi_globals.push_back({s.reference, s.type, 0});
            if (texture) { materials.mark_global_texture(s.reference); global_textures.push_back({s.reference, static_cast<std::uint32_t>(w), std::max(1u, s.global_slots)}); }
            continue;
        }
        std::copy(vw.begin(), vw.end(), words.begin() + static_cast<std::ptrdiff_t>(w));
        if (texture) texture_words.push_back(static_cast<std::uint32_t>(w));
        if (s.type == sg::PropertyType::SamplerState) sampler_state_words.push_back(static_cast<std::uint32_t>(w));
    }
    const bool transparent = terrain_domain ? false : (o.surface == sg::SurfaceType::Transparent);
    const bool double_sided = terrain_domain ? true : (o.face == sg::RenderFace::Both);
    const MaterialStencil st{
        static_cast<StencilCompare>(o.stencil_compare), o.stencil_ref, o.stencil_read_mask, o.stencil_write_mask,
        static_cast<StencilOp>(o.stencil_pass), static_cast<StencilOp>(o.stencil_fail), static_cast<StencilOp>(o.stencil_depth_fail)
    };
    const std::uint32_t packed_st = terrain_domain ? 0u : pack_stencil_state(st);
    const std::uint8_t ref_st = terrain_domain ? std::uint8_t{0} : st.ref;
    const std::uint32_t index = materials.add_graph(key, record, name, transparent, double_sided, words, texture_words, terrain_layers, window_hint, sampler_state_words, packed_st, ref_st);
    materials.set_skin_profile_slot(index, bound_skin_profile_key, bound_skin_slot);
    if (layout != nullptr) *layout = *stored_layout;
    materials.set_graph_layout(index, std::move(stored_layout));
    materials.set_global_texture_reads(index, std::move(global_textures));
    materials.set_graph_texture_refs(index, std::move(graph_texture_refs));
    if (!global_keywords.empty()) {
        // The variant follows the renderer's global keywords: generated once per combination.
        struct Variants { sg::Graph graph; sg::GenerateOptions options; std::vector<std::string> globals; std::uint32_t block_slots; std::string reference; std::map<std::string, std::string> names; };
        auto v = std::make_shared<Variants>(Variants{graph, opts, global_keywords, gen.block_slots, std::string(graph_reference), {}});
        materials.set_graph_variants(index, [v](MaterialStore& ms) -> std::string {
            std::string combo;
            for (const std::string& k : v->globals) { v->options.keywords[k] = ms.global_keyword(k, v->options.keywords[k]); combo += k + "=" + std::to_string(v->options.keywords[k]) + ";"; }
            if (const auto it = v->names.find(combo); it != v->names.end()) return it->second;
            const sg::GeneratedShader g = sg::generate(v->graph, v->options);
            std::string file, err;
            if (!g.ok || g.block_slots != v->block_slots || !sg::write_generated(g, file, err)) {
                core::emit(core::Severity::Error, "renderer", "shader graph " + v->reference + ": the variant " + combo + " did not generate" + (g.errors.empty() ? std::string() : ": " + g.errors.front()));
                return {};
            }
            const std::string shader = graph_shader_name(g.hash, v->options.domain);
            ms.set_graph_shader(shader, graph_info(file, g, v->reference, v->options.domain));
            v->names[combo] = shader;
            return shader;
        }, std::move(domains));
    }
    return index;
}

std::vector<std::string> graph_texture_references(const sg::Graph& graph, const Value& material) {
    std::vector<std::string> out;
    for (const sg::Property& p : graph.properties) {
        if (p.type != sg::PropertyType::Texture2D) continue;
        std::string reference;
        bool srgb = false, given = false;
        if (p.declaration == sg::Declaration::Global || !texture_entry(material, p.reference, reference, srgb, given)) reference = p.texture;
        if (!reference.empty() && std::find(out.begin(), out.end(), reference) == out.end()) out.push_back(std::move(reference));
    }
    return out;
}

bool is_graph_material(const Value& material) {
    const Value* s = material.find("shader");
    return s != nullptr && s->type() == Type::String && s->as_string() == "ShaderGraph";
}

MaterialJsonKind material_json_kind(const Value& material) {
    if (material.type() != Type::Object) return MaterialJsonKind::None;
    if (is_graph_material(material)) return MaterialJsonKind::Graph;
    const Value* f = material.find("format");
    return f != nullptr && f->type() == Type::String && f->as_string() == "jage-material" ? MaterialJsonKind::Plain : MaterialJsonKind::None;
}

bool resolve_material_graph_path(std::string_view assets_dir, std::string_view reference, std::string& path, std::string& error) {
    const std::string dir = platform::normalize(assets_dir);
    if (platform::file_name(dir) == "assets") {
        const std::string_view parent = platform::parent_path(dir);
        const platform::ResolvedRoot project(parent.empty() ? "." : std::string(parent));
        if (assets::project_file(project, reference, path, error)) return true;
    } else if (!platform::is_absolute(reference, platform::PathForm::Windows) && !platform::is_link(dir) &&
               platform::ResolvedRoot(dir).inside(reference, path, error)) return true;
    path.clear();
    error = "cannot read " + platform::join(assets_dir, reference);
    return false;
}

std::vector<GraphTextureBinding> graph_material_textures(const Value& material, std::string_view assets_dir) {
    std::vector<GraphTextureBinding> out;
    const Value* ref = material.find("graph");
    if (ref == nullptr || ref->type() != Type::String || ref->as_string().empty()) return out;
    sg::Graph graph;
    std::string path, error;
    if (!resolve_material_graph_path(assets_dir, ref->as_string(), path, error) || !sg::load_graph(path, graph, error)) return out;
    const std::set<std::string> linear = linear_texture_properties(graph);
    for (const sg::Property& p : graph.properties) {
        if (p.type != sg::PropertyType::Texture2D || p.declaration == sg::Declaration::Global) continue;
        std::string tex;
        bool srgb = p.texture_default != sg::TextureDefault::NormalMap && p.texture_default != sg::TextureDefault::LinearGrey && !linear.contains(p.reference), srgb_given = false;
        if (!texture_entry(material, p.reference, tex, srgb, srgb_given)) tex = p.texture;
        if (!tex.empty()) out.push_back(GraphTextureBinding{std::move(tex), srgb, srgb_given, p.texture_default, linear.contains(p.reference)});
    }
    for (const sg::Node& n : graph.nodes) {
        for (const auto& [port, pv] : n.inputs) {
            if (pv.texture.empty()) continue;
            const std::string key = "_SGTexture_" + n.id + "_" + std::to_string(port);
            const bool is_lin = linear.contains(key);
            out.push_back(GraphTextureBinding{pv.texture, !is_lin, false, sg::TextureDefault::White, is_lin});
        }
    }
    return out;
}

bool update_graph_material_values(MaterialStore& materials, std::uint32_t index, const sg::Graph& graph, const Value& material, const GraphMaterialLayout& layout) {
    static const Value kEmpty = Value(Object{});
    const Value* props_ptr = material.find("properties");
    const Value& props = props_ptr != nullptr && props_ptr->type() == Type::Object ? *props_ptr : kEmpty;
    std::vector<std::uint32_t> vw(16);
    for (const GraphMaterialLayout::Slot& s : layout.values) {
        const sg::Property* p = graph.find_property(s.reference);
        if (p == nullptr || p->type != s.type) return false;
        std::fill(vw.begin(), vw.end(), 0u);
        if (!value_words(s.type, sg::material_property_value(*p, props), vw)) return false;
        const std::size_t count = s.type == sg::PropertyType::Matrix4 ? 16u : s.type == sg::PropertyType::Matrix3 ? 12u : 4u;
        if (!materials.set_graph_words(index, s.word, std::span<const std::uint32_t>(vw.data(), count))) return false;
    }
    for (const GraphMaterialLayout::Slot& s : layout.tilings) {
        const std::array<std::uint32_t, 4> st = tiling_words(props, s.reference);
        if (!materials.set_graph_words(index, s.word, st)) return false;
    }
    return true;
}

namespace {
bool holds_no_graph(std::string_view path) {
    const std::size_t dot = path.rfind('.');
    if (dot == std::string_view::npos) return false;
    std::string ext(path.substr(dot + 1));
    for (char& c : ext) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    static constexpr std::string_view kMedia[] = {"glb", "gltf", "fbx", "obj", "png", "jpg", "jpeg", "tga", "exr", "hdr", "psd", "tif", "tiff", "ktx2", "dds",
                                                  "webp", "wav", "flac", "ogg", "opus", "mp3", "mp4", "webm", "mkv", "ttf", "otf"};
    return std::ranges::find(kMedia, std::string_view(ext)) != std::end(kMedia);
}
std::atomic<std::uint64_t> g_guid_manifests_read{0}, g_guid_maps_built{0};
}  // namespace

std::uint64_t graph_guid_maps_built() noexcept { return g_guid_maps_built.load(std::memory_order_relaxed); }

GraphGuidMap graph_guid_map(const assets::Manifest& manifest, std::string_view assets_dir) {
    JAGE_PROFILE_ZONE("graph.guid-map", "renderer");
    g_guid_maps_built.fetch_add(1, std::memory_order_relaxed);
    GraphGuidMap out;
    if (assets_dir.empty()) return out;
    const std::string base = platform::normalize(std::string(assets_dir));
    std::vector<const assets::ManifestEntry*> entries;
    std::vector<std::string> files;
    for (const assets::ManifestEntry& e : manifest.entries()) {
        if (!e.missing && e.settings.type() == Type::Object) {
            assets::PixelSettings pixels;
            std::string ignored;
            if (assets::parse_pixel_settings(e.path, e.settings, pixels, ignored) && (pixels.alpha != assets::AlphaSource::Input || assets::pixels_composed(e.path, pixels))) out.pixels.emplace(e.path, std::move(pixels));
        }
        if (e.missing || e.path.empty() || holds_no_graph(e.path)) continue;
        entries.push_back(&e);
        files.push_back(platform::normalize(platform::join(base, e.path)));
    }
    const std::vector<bool> inside = shaders::inside_shader_roots(files, {base});
    for (std::size_t i = 0; i < files.size(); ++i) {
        if (!inside[i]) continue;
        if (entries[i]->id.valid()) out.emplace(entries[i]->id.str(), files[i]);
        if (!entries[i]->legacy_id.empty()) out.emplace(entries[i]->legacy_id, files[i]);
    }
    return out;
}

bool read_graph_picture(const GraphGuidMap& project, std::string_view reference, const std::string& file, assets::Image& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(file, bytes)) { error = "cannot read " + file; return false; }
    assets::PixelSettings settings;
    if (const auto own = project.pixels.find(reference); own != project.pixels.end()) settings = own->second;
    // a build ships no map that only an alpha_map names: the picture keeps its own alpha there
    if (!settings.alpha_map.empty() && !platform::exists(platform::join(platform::parent_path(file), settings.alpha_map))) settings.alpha_map.clear();
    return assets::decode_texture_pixels(file, bytes, settings, out, error);
}

std::uint64_t project_graph_guids_read() noexcept { return g_guid_manifests_read.load(std::memory_order_relaxed); }

std::shared_ptr<const GraphGuidMap> project_graph_guids(std::string_view assets_dir) {
    static const auto none = std::make_shared<const GraphGuidMap>();
    if (assets_dir.empty()) return none;
    const std::string folder = platform::normalize(std::string(assets_dir));
    const std::string file = platform::join(std::string(platform::parent_path(folder)), "assets.manifest.json");
    struct Kept { platform::FileIdentity id; std::int64_t seen_ns = 0; std::shared_ptr<const GraphGuidMap> map; };
    struct Cache { std::mutex mutex; std::map<std::string, Kept> folders; };
    static auto* cache = new Cache();
    platform::FileIdentity id;
    const bool regular = platform::file_identity(file, id);
    if (!regular && !platform::exists(file)) return none;
    if (regular) {
        const std::lock_guard lock(cache->mutex);
        const auto it = cache->folders.find(folder);
        if (it != cache->folders.end() && it->second.id == id && platform::read_holds(id, it->second.seen_ns)) return it->second.map;
    }
    JAGE_PROFILE_ZONE("graph.guids", "renderer");
    const std::int64_t seen = platform::wall_ns();
    g_guid_manifests_read.fetch_add(1, std::memory_order_relaxed);
    assets::Manifest manifest;
    if (!manifest.load(file)) return none;
    auto map = std::make_shared<const GraphGuidMap>(graph_guid_map(manifest, folder));
    platform::FileIdentity after;
    if (regular && platform::file_identity(file, after) && after == id && platform::on_local_volume(file)) {
        const std::lock_guard lock(cache->mutex);
        cache->folders[folder] = {id, seen, map};
    }
    return map;
}

std::shared_ptr<const GraphGuidMap> GraphGuidCache::get(std::shared_ptr<const assets::Manifest> manifest, std::string_view assets_dir) {
    const std::lock_guard lock(mutex_);
    if (map_ && manifest_ == manifest && assets_dir_ == assets_dir) return map_;
    map_ = std::make_shared<const GraphGuidMap>(manifest ? graph_guid_map(*manifest, assets_dir) : GraphGuidMap{});
    manifest_ = std::move(manifest);
    assets_dir_ = std::string(assets_dir);
    return map_;
}

namespace {
std::shared_ptr<const GraphGuidMap> guids_or_manifest(std::shared_ptr<const GraphGuidMap> guids, std::string_view assets_dir) {
    return guids ? std::move(guids) : project_graph_guids(assets_dir);
}
}  // namespace

std::uint32_t load_graph_material(MaterialStore& materials, TextureStore& textures, std::string_view key, const Value& material, std::string_view assets_dir, const MaterialTextureLoader& load, std::vector<std::string>& issues,
                                  const MaterialTextureImportLoader& load_import, GraphMaterialLayout* layout, const MaterialAssetMissing& on_missing, std::uint32_t window_hint, const MaterialTextureAssetLoader& load_asset,
                                  std::shared_ptr<const GraphGuidMap> guids) {
    if (layout != nullptr) *layout = GraphMaterialLayout{};
    const Value* ref = material.find("graph");
    sg::Graph graph;
    std::string error;
    const std::string reference = ref != nullptr && ref->type() == Type::String ? ref->as_string() : std::string();
    std::string path;
    if (core::newer_format(material, "jage-material", error) || reference.empty() || !resolve_material_graph_path(assets_dir, reference, path, error) || !sg::load_graph(path, graph, error)) {
        if (on_missing && !reference.empty()) on_missing("graph", reference);
        issues.push_back("shader graph " + (reference.empty() ? std::string("(none)") : reference) + " did not load" + (error.empty() ? std::string() : ": " + error));
        materials.ensure_default();
        return materials.default_material();
    }
    sg::GenerateOptions options;
    const std::string root(platform::parent_path(path));
    guids = guids_or_manifest(std::move(guids), assets_dir);
    options.resolve_subgraph = sg::folder_subgraph_resolver(root, guids);
    options.resolve_include = sg::folder_include_resolver(root, guids);
    options.label = reference;
    (void)sg::register_material_schema(graph, reference);
    MaterialTextureAssetLoader asset_loader = load_asset;
    if (!asset_loader && !assets_dir.empty()) {
        const std::string dir(assets_dir);
        asset_loader = [dir](const std::string& ref, assets::TextureFile& out) {
            return ref.ends_with(".texture") && load_texture_file(platform::join(dir, ref), out);
        };
    }
    return add_graph_material(materials, textures, key, graph, reference, material, load, options, issues, load_import, layout, on_missing, nullptr, {}, window_hint, asset_loader);
}

bool load_terrain_graph_material(MaterialStore& materials, TextureStore& textures, std::string_view key, const Value& material, std::string_view assets_dir,
                                 const MaterialTextureLoader& load, sg::ShaderDomain domain, const GpuMaterial& base_record, std::span<const GpuTerrainLayer> terrain_layers,
                                 std::uint32_t& out_index, std::string& error, const MaterialTextureImportLoader& load_import, std::shared_ptr<const GraphGuidMap> guids) {
    out_index = 0;
    PreparedTerrainGraph prepared;
    return prepare_terrain_graph(material, assets_dir, domain, materials.global_keywords(), std::move(guids), prepared, error) &&
           load_terrain_graph_material(materials, textures, key, material, prepared, assets_dir, load, base_record, terrain_layers, out_index, error, load_import);
}

bool prepare_terrain_graph(const Value& material, std::string_view assets_dir, sg::ShaderDomain domain, const std::map<std::string, int, std::less<>>& global_keywords, std::shared_ptr<const GraphGuidMap> guids,
                           PreparedTerrainGraph& out, std::string& error) {
    out = PreparedTerrainGraph{};
    if (core::newer_format(material, "jage-material", error)) return false;
    if (domain == sg::ShaderDomain::Mesh) { error = "load_terrain_graph_material requires a terrain domain"; return false; }
    if (!is_graph_material(material)) { error = "terrain surface material must use shader \"ShaderGraph\""; return false; }
    const Value* ref = material.find("graph");
    out.reference = ref != nullptr && ref->type() == Type::String ? ref->as_string() : std::string();
    std::string path;
    if (out.reference.empty() || !resolve_material_graph_path(assets_dir, out.reference, path, error) || !sg::load_graph(path, out.graph, error)) {
        error = "terrain surface shader graph " + (out.reference.empty() ? std::string("(none)") : out.reference) + " did not load" + (error.empty() ? std::string() : ": " + error);
        return false;
    }
    const std::string root(platform::parent_path(path));
    guids = guids_or_manifest(std::move(guids), assets_dir);
    out.options.resolve_subgraph = sg::folder_subgraph_resolver(root, guids);
    out.options.resolve_include = sg::folder_include_resolver(root, guids);
    out.options.label = out.reference;
    out.options.domain = domain;
    static const Value kEmpty = Value(Object{});
    const Value* props = material.find("properties");
    out.options.keywords = sg::material_keywords(out.graph, props != nullptr && props->type() == Type::Object ? *props : kEmpty);
    for (const sg::Keyword& k : out.graph.keywords) {
        if (k.scope != sg::KeywordScope::Global && k.definition != sg::KeywordDefinition::Predefined) continue;
        const auto it = global_keywords.find(k.reference);
        out.options.keywords[k.reference] = it != global_keywords.end() ? it->second : k.value;
    }
    out.generated = sg::generate(out.graph, out.options);
    std::string unwritten;
    if (out.generated.ok && !sg::write_generated(out.generated, out.generated_path, unwritten)) out.generated_path.clear();
    return true;
}

bool load_terrain_graph_material(MaterialStore& materials, TextureStore& textures, std::string_view key, const Value& material, const PreparedTerrainGraph& prepared, std::string_view assets_dir,
                                 const MaterialTextureLoader& load, const GpuMaterial& base_record, std::span<const GpuTerrainLayer> terrain_layers, std::uint32_t& out_index, std::string& error,
                                 const MaterialTextureImportLoader& load_import) {
    out_index = 0;
    const std::string& reference = prepared.reference;
    (void)sg::register_material_schema(prepared.graph, reference);
    MaterialTextureAssetLoader asset_loader;
    if (!assets_dir.empty()) {
        const std::string dir(assets_dir);
        asset_loader = [dir](const std::string& ref, assets::TextureFile& out) {
            return ref.ends_with(".texture") && load_texture_file(platform::join(dir, ref), out);
        };
    }
    std::vector<std::string> issues;
    const std::uint32_t idx = add_graph_material(materials, textures, key, prepared.graph, reference, material, load, prepared.options, issues, load_import, nullptr, {}, &base_record, terrain_layers, MaterialStore::kAnyWindow, asset_loader, &prepared);
    if (!is_terrain_graph_shader(materials.shader_of(idx))) {
        error = issues.empty() ? ("terrain surface graph " + reference + " did not generate") : issues.front();
        return false;
    }
    // without a loader the caller wants the shaders alone, so no texture of its is missing
    for (const std::string& issue : issues)
        if (load || !issue.ends_with(" did not load"))
            core::emit(core::Severity::Warning, "renderer", "terrain surface material " + std::string(key) + ": " + issue);
    out_index = idx;
    return true;
}

bool prepare_graph_material(
    std::string_view key,
    const Value& material,
    std::string_view assets_dir,
    const std::function<int(std::string_view, int)>& global_keyword,
    PreparedGraphMaterial& out,
    const MaterialAssetMissing& on_missing,
    std::shared_ptr<const GraphGuidMap> guids,
    const GraphMaterialSource* known) {
    out = PreparedGraphMaterial{};
    out.key = std::string(key);
    out.assets_dir = std::string(assets_dir);
    out.material = material;
    const Value* ref = material.find("graph");
    out.graph_reference = ref != nullptr && ref->type() == Type::String ? ref->as_string() : std::string();
    out.source = std::make_shared<GraphMaterialSource>();
    out.source->assets_dir = out.assets_dir;
    std::string path, error;
    const auto read = std::make_shared<std::set<std::string>>();
    const auto list_files = [&] {
        // the graph's path begins with the real one of the assets folder, a guid's with the one the project was opened by
        const std::string opened = platform::normalize(assets_dir) + "/";
        std::string real, named, refused;
        if (platform::fold_relative(out.graph_reference, named, refused) && path.ends_with("/" + named)) real = path.substr(0, path.size() - named.size());
        for (const std::string& file : *read) {
            const std::string at = platform::normalize(file);
            for (const std::string& folder : {opened, real})
                if (!folder.empty() && at.starts_with(folder)) { out.files.push_back(at.substr(folder.size())); break; }
        }
    };
    if (out.graph_reference.empty() || !resolve_material_graph_path(out.assets_dir, out.graph_reference, path, error) || (!known && !out.source->load(path, error))) {
        if (!path.empty()) { read->insert(path); list_files(); }
        if (on_missing && !out.graph_reference.empty()) on_missing("graph", out.graph_reference);
        out.issues.push_back("shader graph " + (out.graph_reference.empty() ? std::string("(none)") : out.graph_reference) + " did not load" + (error.empty() ? std::string() : ": " + error));
        return false;
    }
    static const Value kEmpty = Value(Object{});
    const Value* props_ptr = material.find("properties");
    const Value& props = props_ptr != nullptr && props_ptr->type() == Type::Object ? *props_ptr : kEmpty;
    if (known) {
        out.source->graph = known->graph;
        out.source->by_name = known->by_name;
        out.source->count();
    }
    const std::string root(platform::parent_path(path));
    out.source->guids = guids_or_manifest(std::move(guids), assets_dir);
    out.options.resolve_subgraph = sg::folder_subgraph_resolver(root, out.source->guids, read);
    out.options.resolve_include = sg::folder_include_resolver(root, out.source->guids, read);
    out.options.label = out.graph_reference;
    out.options.keywords = sg::material_keywords(out.source->graph, props);
    for (const sg::Keyword& k : out.source->graph.keywords) {
        if (k.scope == sg::KeywordScope::Global || k.definition == sg::KeywordDefinition::Predefined) {
            out.global_keywords.push_back(k.reference);
            out.domains.push_back({k.reference, k.kind == sg::KeywordKind::Enum ? static_cast<int>(k.entries.size()) : 2, k.value});
            out.options.keywords[k.reference] = global_keyword ? global_keyword(k.reference, k.value) : k.value;
        }
    }
    out.generated = sg::generate(out.source->graph, out.options);
    read->insert(path);
    list_files();
    for (const std::string& u : out.generated.unsupported) out.issues.push_back("node " + u + " has no JAGE twin: its outputs read zero");
    if (!out.generated.ok) {
        for (const std::string& e : out.generated.errors) out.issues.push_back("graph " + out.graph_reference + ": " + e);
        return false;
    }
    if (!sg::write_generated(out.generated, out.generated_path, error)) {
        out.issues.push_back(error);
        return false;
    }
    const std::set<std::string> linear = linear_texture_properties(out.source->graph);
    for (const sg::PropertySlot& s : out.generated.properties) {
        if (s.global || (s.type != sg::PropertyType::Texture2D && s.type != sg::PropertyType::Texture3D && s.type != sg::PropertyType::Cubemap)) continue;
        std::string tex_ref;
        bool srgb = s.texture_default != sg::TextureDefault::NormalMap && s.texture_default != sg::TextureDefault::LinearGrey && !linear.contains(s.reference);
        bool srgb_given = false;
        if (!texture_entry(material, s.reference, tex_ref, srgb, srgb_given)) tex_ref = s.texture;
        if (!tex_ref.empty()) {
            out.textures.push_back(PreparedGraphTextureSlot{s.reference, std::move(tex_ref), srgb, srgb_given, s.texture_default, linear.contains(s.reference), s.type});
        }
    }
    out.held.set(out.material.held_bytes() + core::held_bytes(out.generated.source) + core::held_bytes(out.generated.properties));
    out.ok = true;
    return true;
}

std::uint32_t commit_graph_material(
    MaterialStore& materials,
    TextureStore& textures,
    const PreparedGraphMaterial& prepared,
    const MaterialTextureLoader& load,
    std::vector<std::string>& issues,
    const MaterialTextureImportLoader& load_import,
    GraphMaterialLayout* layout,
    const MaterialAssetMissing& on_missing,
    const MaterialTextureAssetLoader& load_asset) {
    if (layout != nullptr) *layout = GraphMaterialLayout{};
    for (const std::string& i : prepared.issues) issues.push_back(i);
    if (!prepared.ok || !prepared.source) {
        materials.ensure_default();
        return materials.default_material();
    }
    const sg::Graph& graph = prepared.source->graph;
    for (const std::string& i : prepared.generated.issues) core::emit(core::Severity::Warning, "renderer", "shader graph " + prepared.graph_reference + ": " + i);
    const std::string name = graph_shader_name(prepared.generated.hash, prepared.options.domain);
    materials.set_graph_shader(name, graph_info(prepared.generated_path, prepared.generated, prepared.graph_reference, prepared.options.domain));
    static const Value kEmpty = Value(Object{});
    const Value* props_ptr = prepared.material.find("properties");
    const Value& props = props_ptr != nullptr && props_ptr->type() == Type::Object ? *props_ptr : kEmpty;
    const sg::MaterialOptions o = sg::material_options(graph, props);
    GpuMaterial record = graph_material_record(o);
    if (const Value* q = prepared.material.find("render_queue"); q != nullptr && q->type() == Type::Int && q->as_int() > 0) record.queue = static_cast<std::uint32_t>(q->as_int());
    apply_temporal_response(prepared.material, record);
    apply_lying_snow(prepared.material, record);
    apply_rain_wetness(prepared.material, record);
    record.sampler = textures.sampler();
    std::vector<std::uint32_t> words(static_cast<std::size_t>(prepared.generated.block_slots) * 4, 0);
    std::vector<std::uint32_t> texture_words, sampler_state_words;
    std::vector<MaterialStore::GlobalTextureRead> global_textures;
    std::vector<MaterialStore::GraphTextureRef> graph_texture_refs;
    auto stored_layout = std::make_shared<GraphMaterialLayout>();
    stored_layout->gi_albedo = o.gi_albedo;
    const std::set<std::string> linear = linear_texture_properties(graph);
    for (const sg::PropertySlot& s : prepared.generated.properties) {
        const sg::Property* p = s.implicit ? nullptr : graph.find_property(s.reference);
        std::array<float, 16> v = s.value;
        if (p != nullptr && !s.global) v = sg::material_property_value(*p, props);
        else if (p != nullptr) v = sg::material_property_value(*p, Value(Object{}));
        std::vector<std::uint32_t> vw(static_cast<std::size_t>(s.global ? s.global_slots : s.slots) * 4, 0u);
        bool texture = false;
        const bool own_value = p != nullptr && !s.global && value_words(s.type, v, vw);
        if (own_value) stored_layout->values.push_back({s.reference, s.type, s.offset * 4});
        switch (s.type) {
            case sg::PropertyType::Float: case sg::PropertyType::Boolean: case sg::PropertyType::Vector2: case sg::PropertyType::Vector3: case sg::PropertyType::Vector4: case sg::PropertyType::Color:
            case sg::PropertyType::Matrix2: case sg::PropertyType::Matrix3: case sg::PropertyType::Matrix4: if (!own_value) (void)value_words(s.type, v, vw); break;
            case sg::PropertyType::SamplerState: vw[0] = textures.sampler(static_cast<std::uint32_t>(s.filter), static_cast<std::uint32_t>(s.wrap)); break;
            case sg::PropertyType::Texture2D: case sg::PropertyType::Texture2DArray: case sg::PropertyType::Texture3D: case sg::PropertyType::Cubemap: {
                std::string reference;
                bool srgb = s.texture_default != sg::TextureDefault::NormalMap && s.texture_default != sg::TextureDefault::LinearGrey && !linear.contains(s.reference), srgb_given = false;
                if (s.global || !texture_entry(prepared.material, s.reference, reference, srgb, srgb_given)) reference = s.texture;
                std::uint32_t index = 0, width = 1, height = 1;
                if (s.type != sg::PropertyType::Texture2D && !reference.empty()) {
                    index = resolve_non2d_texture(textures, s, reference, load_asset, on_missing, issues);
                    if (index != 0 && s.type == sg::PropertyType::Texture2DArray) {
                        const auto size = textures.size(reference);
                        if (size[0] > 0) { width = size[0]; height = size[1]; }
                    }
                }
                const bool imported = static_cast<bool>(load_import) && !s.global && s.type == sg::PropertyType::Texture2D;
                if (s.type == sg::PropertyType::Texture2D && !reference.empty()) {
                    std::string store_key;
                    index = find_material_texture(textures, reference, 4, store_key);
                    if (index == 0 && load_asset) {
                        assets::TextureFile file;
                        if (load_asset(reference, file) && file.packed())
                            index = textures.add_packed(store_key, file, s.global ? rhi::BindlessResidency::Global : rhi::BindlessResidency::Window);
                    }
                    rhi::TextureType actual = rhi::TextureType::Texture2D;
                    if (index != 0 && textures.texture_type(store_key, actual) && actual != rhi::TextureType::Texture2D) {
                        issues.push_back(s.reference + ": " + reference + " is a " + std::string(texture_type_label(actual)) + " texture, the 2D default reads");
                        index = 0;
                    }
                    MaterialTextureImport imp;
                    const bool has_imp = imported && load_import(reference, imp);
                    const std::optional<bool> explicit_srgb = srgb_given ? std::optional<bool>(srgb) : std::nullopt;
                    const MaterialTextureSpec spec = resolve_material_texture_spec(MaterialFamily::Surface, s.reference, has_imp ? &imp : nullptr, explicit_srgb, true, s.texture_default, linear.contains(s.reference));
                    const bool is_color = spec.srgb;
                    const bool is_normal = spec.role == assets::TextureRole::Normal;
                    const assets::TextureRole role = spec.role;
                    bool pack_error = false;
                    std::string derr;
                    if (index == 0 && imported && !prepared.source->by_name) {
                        const TextureBinding bind = texture_binding(spec);
                        index = add_derived_texture(textures, reference, is_color, bind.role == assets::TextureRole::Normal, bind.rgb_normal, true, pack_error, derr, bind.role == assets::TextureRole::Height, store_key);
                    }
                    if (pack_error) {
                        issues.push_back(s.reference + ": " + derr);
                    } else if (index == 0) {
                        assets::Image img;
                        const BakeTextureSlotScope slot_scope(BakeTextureSlot{MaterialFamily::Surface, s.reference, explicit_srgb, true, s.texture_default, linear.contains(s.reference)});
                        if (load && load(reference, img)) {
                            std::string why;
                            if (!prepare_material_image(img, is_color, role, imp.compression, s.reference, reference, why, is_normal)) issues.push_back(std::move(why));
                            else if (imported) index = add_material_image(textures, reference, img, load_import, is_normal, store_key);
                            else {
                                const rhi::BindlessResidency res = s.global ? rhi::BindlessResidency::Global : rhi::BindlessResidency::Window;
                                index = img.format == assets::PixelFormat::RGBA8 ? textures.add_rgba8(store_key, img.width, img.height, img.pixels, is_color, res)
                                      : img.format == assets::PixelFormat::RGBA16 ? textures.add_mips(store_key, std::span<const assets::Image>(&img, 1), res)
                                      : textures.add_image(store_key, img, true, res);
                            }
                        } else {
                            if (on_missing) on_missing(s.reference, reference);
                            issues.push_back(s.reference + ": texture " + reference + " did not load");
                        }
                    }
                    const std::array<std::uint32_t, 2> size = textures.size(store_key);
                    if (index != 0 && size[0] > 0) { width = size[0]; height = size[1]; }
                }
                assets::SamplerSettings resolved_sampler;
                bool own_sampler = false;
                if (index != 0 && !reference.empty()) {
                    MaterialTextureImport imp;
                    if (imported && load_import(reference, imp)) { resolved_sampler = imp.sampler; own_sampler = true; }
                    else if (textures.has_sampler_settings(reference)) { resolved_sampler = textures.sampler_settings(reference); own_sampler = true; }
                    else if (imported) own_sampler = true;
                }
                const std::uint32_t fallback_index = s.type == sg::PropertyType::Texture2DArray ? textures.fallback_white_array() : s.type == sg::PropertyType::Texture3D ? textures.fallback_white_volume() : s.type == sg::PropertyType::Cubemap ? textures.fallback_white_cube() : default_texture(textures, s.texture_default);
                const bool premultiplied = s.type == sg::PropertyType::Texture2D && index != 0 && !reference.empty() && textures.premultiplied(reference);
                if (index == 0) index = fallback_index;
                vw[0] = index;
                vw[1] = own_sampler ? textures.material_sampler(resolved_sampler, reference) : textures.sampler();
                vw[2] = premultiplied ? 1u : 0u;
                texture = true;
                const float ts[4] = {1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height), static_cast<float>(width), static_cast<float>(height)};
                for (std::size_t i = 0; i < 4; ++i) vw[4 + i] = bits(ts[i]);
                if (!s.global && !s.implicit) stored_layout->textures.push_back({s.reference, s.type, s.offset * 4});
                if (!s.global && s.cutout) stored_layout->cutout_words.push_back(s.offset * 4);
                if (!s.global && !reference.empty()) graph_texture_refs.push_back({s.offset * 4, fallback_index, reference, expected_texture_type(s.type)});
                if (s.type == sg::PropertyType::Texture2D) {
                    const std::array<std::uint32_t, 4> st = tiling_words(s.global ? kEmpty : props, s.reference);
                    std::copy(st.begin(), st.end(), vw.begin() + 8);
                    if (!s.global && !s.implicit) stored_layout->tilings.push_back({s.reference, s.type, s.offset * 4 + 8});
                }
                break;
            }
            case sg::PropertyType::Gradient: case sg::PropertyType::VirtualTexture: break;
        }
        const std::size_t w = static_cast<std::size_t>(s.offset) * 4;
        if (s.global) {
            words[w] = materials.global_slot(s.reference, s.global_slots, vw);
            if (s.reference == "_BaseColor" || s.reference == "_EmissionColor" || s.reference == "_BaseMap" || s.reference == "_EmissionMap")
                stored_layout->gi_globals.push_back({s.reference, s.type, 0});
            if (texture) { materials.mark_global_texture(s.reference); global_textures.push_back({s.reference, static_cast<std::uint32_t>(w), std::max(1u, s.global_slots)}); }
            continue;
        }
        std::copy(vw.begin(), vw.end(), words.begin() + static_cast<std::ptrdiff_t>(w));
        if (texture) texture_words.push_back(static_cast<std::uint32_t>(w));
        if (s.type == sg::PropertyType::SamplerState) sampler_state_words.push_back(static_cast<std::uint32_t>(w));
    }
    const std::uint32_t index = materials.add_graph(prepared.key, record, name, o.surface == sg::SurfaceType::Transparent, o.face == sg::RenderFace::Both, words, texture_words, {}, MaterialStore::kAnyWindow, sampler_state_words);
    if (layout != nullptr) *layout = *stored_layout;
    materials.set_graph_layout(index, std::move(stored_layout));
    materials.set_global_texture_reads(index, std::move(global_textures));
    materials.set_graph_texture_refs(index, std::move(graph_texture_refs));
    if (!prepared.global_keywords.empty()) {
        struct Variants { sg::Graph graph; sg::GenerateOptions options; std::vector<std::string> globals; std::uint32_t block_slots; std::string reference; std::map<std::string, std::string> names; };
        auto v = std::make_shared<Variants>(Variants{graph, prepared.options, prepared.global_keywords, prepared.generated.block_slots, prepared.graph_reference, {}});
        if (prepared.source->by_name) {
            std::string selected;
            for (const auto& k : v->globals) selected += k + "=" + std::to_string(v->options.keywords[k]) + ";";
            v->names.emplace(std::move(selected), name);
        }
        materials.set_graph_variants(index, [v, named = prepared.source->by_name](MaterialStore& ms) -> std::string {
            if (named && core::on_frame_thread()) return {};  // the runtime slot requests the new variant
            std::string combo;
            for (const std::string& k : v->globals) { v->options.keywords[k] = ms.global_keyword(k, v->options.keywords[k]); combo += k + "=" + std::to_string(v->options.keywords[k]) + ";"; }
            if (const auto it = v->names.find(combo); it != v->names.end()) return it->second;
            const sg::GeneratedShader g = sg::generate(v->graph, v->options);
            std::string file, err;
            if (!g.ok || g.block_slots != v->block_slots || !sg::write_generated(g, file, err)) {
                core::emit(core::Severity::Error, "renderer", "shader graph " + v->reference + ": the variant " + combo + " did not generate" + (g.errors.empty() ? std::string() : ": " + g.errors.front()));
                return {};
            }
            const std::string shader = graph_shader_name(g.hash, v->options.domain);
            ms.set_graph_shader(shader, graph_info(file, g, v->reference, v->options.domain));
            v->names[combo] = shader;
            return shader;
        }, prepared.domains);
    }
    return index;
}

bool find_shader(std::string_view name, ShaderByName& out) {
    out = ShaderByName{};
    if (const std::string_view lib = urp_library_shader(name); !lib.empty()) { out.name = name; out.library = lib; return true; }
    const std::span<const std::string_view> all = material_shaders();
    for (const std::string_view s : all)
        if (s == name) {
            const std::string_view unity = urp_unity_shader(s);
            out.name = unity.empty() ? s : unity;
            out.library = s;
            return true;
        }
    return false;
}

std::string graph_menu_name(const sg::Graph& graph) {
    return graph.path.empty() ? graph.name : graph.path + "/" + graph.name;
}

std::string ProjectShaders::warning(std::string_view name) const {
    const std::string head = "Shader.Find(\"" + std::string(name) + "\")";
    const std::string key = " to settings.build.include_shaders.";
    if (const auto it = graphs.find(name); it != graphs.end())
        return head + " is available in Play only. To ship it, add " + it->second.reference + key;
    if (const auto it = omitted.find(name); it != omitted.end())
        return head + " was left out of the build. Add " + it->second + key;
    std::vector<std::pair<std::size_t, std::string_view>> ranked;
    auto add = [&](std::string_view candidate) {
        if (!candidate.empty()) ranked.emplace_back(core::edit_distance(name, candidate), candidate);
    };
    for (const auto lib : material_shaders()) { add(lib); add(urp_unity_shader(lib)); }
    for (const auto& entry : graphs) add(entry.first);
    std::sort(ranked.begin(), ranked.end());
    ranked.erase(std::unique(ranked.begin(), ranked.end()), ranked.end());
    std::string message = head + " found no shader. Nearest names";
    for (std::size_t i = 0; i < ranked.size() && i < 3; ++i) message += (i ? ", " : " ") + std::string(ranked[i].second);
    return message + ". Check settings.build.include_shaders for graphs used by code.";
}

}  // namespace jage::renderer
