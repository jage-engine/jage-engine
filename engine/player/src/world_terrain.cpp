#include "jage/player/world_terrain.hpp"
#include "client_settings.hpp"

#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/terrain/render.hpp"

namespace jage::player {

bool prepare_world_terrain(const WorldTerrainDesc& desc, PreparedWorldTerrain& out, std::string& error) {
    const scene::Project& project = *desc.project;
    out = PreparedWorldTerrain{};
    const auto stopped = [&] {
        if (desc.stop == nullptr || !desc.stop->load(std::memory_order_acquire)) return false;
        error = "stopped";
        return true;
    };
    const std::string path = streaming::far_terrain_path(desc.index_path);
    if (!platform::exists(path)) return true;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + path; return false; }
    streaming::FarTerrain probe;
    if (!streaming::read_far_terrain(bytes, probe, error)) { error = path + ": " + error; return false; }
    out.land = streaming::land_heights(probe, streaming::index_grid(*desc.index));
    out.clouds_land = streaming::cloud_ground_of(out.land);
    renderer::RenderSettings rs;
    std::vector<std::string> issues;
    const core::json::Value* profile_settings = nullptr;
    for (const scene::Profile& p : project.profiles()) if (p.name == desc.profile) profile_settings = &p.settings;
    renderer::render_settings_from_json(renderer::project_renderer_json(project.settings(), profile_settings, desc.profile), rs, issues);
    terrain::TerrainMaterial material;
    material.layer_size = rs.terrain_layer_size;
    material.normal_maps = rs.terrain_normal_maps;
    terrain::take_masks(material, rs, false);
    material.assets_dir = platform::join(std::string(project.folder()), "assets");
    std::string override_surface;
    if (const core::json::Value* sm = client_key(project, desc.profile, "terrain_surface_material"); sm != nullptr && sm->type() == core::json::Type::String)
        override_surface = sm->as_string();
    const core::json::Value* table = client_key(project, desc.profile, "terrain_layers");
    std::string layers_json_path;
    if (table != nullptr && table->type() == core::json::Type::String && !project.resolved_root()->inside(table->as_string(), layers_json_path, error)) {
        error = "streaming.client.terrain_layers: " + error;
        return false;
    }
    bool table_masks = false;
    if (!layers_json_path.empty()) {
        terrain::TerrainLayerTableOptions opts;
        if (!terrain::read_layer_table_options(layers_json_path, opts, error)) return false;
        table_masks = opts.has_masks;
        terrain::take_masks(material, rs, opts.has_depths);
        material.albedo_srgb = opts.albedo_srgb;
        if (opts.compression_set) material.compression = opts.compression;
        material.colour_map_file = opts.colour_map_file;
        material.colour_map_srgb = opts.colour_map_srgb;
        material.colour_map_smoothness = opts.colour_map_smoothness;
    }
    if (!layers_json_path.empty() || probe.head.layers > 0) {
        core::Sha256 layers_hash, sources_hash;
        if (!terrain::terrain_layers_descriptor_hash(layers_json_path, probe.head.layers, layers_hash, error)) return false;
        if (desc.derivations == nullptr) { error = "project derivation cache is unavailable"; return false; }
        assets::DerivationCache& dcache = *desc.derivations;
        const bool check_sources = !dcache.read_only();
        if (check_sources && !terrain::terrain_layers_sources_hash(layers_json_path, probe.head.layers, sources_hash, error, desc.stop)) return false;
        if (stopped()) return false;
        const bool external_cmap = !material.colour_map_file.empty();
        const std::string prebaked_path = platform::join(std::string(platform::parent_path(path)), terrain::kTerrainLayersFile);
        terrain::KnownTerrainLayers known;
        if (platform::exists(prebaked_path)) {
            std::string jtext, lerr;
            if (!platform::read_text(prebaked_path, jtext) ||
                !terrain::load_streamed_terrain_layers(jtext, dcache, material.layer_size, material.normal_maps, material.compression, layers_hash,
                                                       check_sources ? &sources_hash : nullptr, bytes, 512, material.prebaked, lerr,
                                                       material.albedo_srgb, material.colour_map_srgb, external_cmap, material.mask_maps && table_masks, material.heights_only)) {
                if (lerr.empty()) lerr = "cannot read " + prebaked_path;
                if (dcache.read_only()) {
                    core::emit(core::Severity::Error, "terrain", lerr);
                    error = lerr;
                    return false;
                }
                // a project run's descriptor goes stale with an edited layer image or height: derived again and written anew
                const bool layers_stay = terrain::known_terrain_layers(jtext, layers_hash, sources_hash, known);
                core::emit(core::Severity::Info, "terrain", lerr + (layers_stay ? "; the layers stay, the far colour map is derived again" : "; deriving fresh terrain layers into cache"));
                material.prebaked = terrain::PrebakedTerrainLayers{};
            }
        } else if (dcache.read_only()) {
            error = "built pack missing " + prebaked_path;
            core::emit(core::Severity::Error, "terrain", error);
            return false;
        }
        if (stopped()) return false;
        if (!material.prebaked.valid) {
            if (!layers_json_path.empty()) {
                if (!terrain::load_layer_table(layers_json_path, material, error, true, known.layers.empty() ? nullptr : &known)) return false;
                std::string table_surface;
                if (!terrain::read_layer_table_surface_material(layers_json_path, table_surface, error)) return false;
                if (!table_surface.empty()) material.surface_material = table_surface;
            } else {
                material.layers = terrain::synthetic_layers(probe.head.layers, 64);
            }
            if (!dcache.read_only()) {
                terrain::DerivedTerrainLayersResult dres;
                std::string derr;
                const bool derived = terrain::derive_streamed_terrain_layers(dcache, bytes, material, 512, desc.profile, layers_hash, sources_hash, dres, derr, desc.stop);
                if (stopped()) return false;
                if (!derived || !terrain::load_streamed_terrain_layers(dres.json, dcache, material.layer_size, material.normal_maps, material.compression, layers_hash,
                                                                       &sources_hash, bytes, 512, material.prebaked, derr, material.albedo_srgb,
                                                                       material.colour_map_srgb, external_cmap, material.mask_maps && table_masks, material.heights_only)) {
                    material.prebaked = terrain::PrebakedTerrainLayers{};
                    const std::string action = derived ? "cannot validate " : "cannot derive ";
                    core::emit(core::Severity::Warning, "terrain", action + prebaked_path + ": " + derr + ". Using the source layers for this run.");
                } else if (!platform::write_text(prebaked_path, dres.json)) {
                    core::emit(core::Severity::Warning, "terrain", "cannot write " + prebaked_path + "; the next start decodes the layer images again");
                }
            }
        }
    }
    if (stopped()) return false;
    if (!override_surface.empty()) material.surface_material = override_surface;
    else if (!material.prebaked.surface_material.empty()) material.surface_material = material.prebaked.surface_material;
    else if (material.surface_material.empty() && !layers_json_path.empty() && platform::exists(layers_json_path)) {
        if (!terrain::read_layer_table_surface_material(layers_json_path, material.surface_material, error)) return false;
    }
    if (!material.surface_material.empty()) {
        (void)renderer::project_graph_guids(material.assets_dir);  // read here, not by the frame that makes the material
        auto db = std::make_unique<assets::Database>(project.resolved_root());
        if (db->open()) {
            db->ensure_indexed();
            const std::string built = renderer::built_texture_profile(*db);
            const std::vector<renderer::DerivedTexturePlan> plans = built.empty() ? std::vector<renderer::DerivedTexturePlan>{} : renderer::material_asset_texture_plans(*db, material.surface_material, built);
            (void)renderer::prederive_textures(db->derivations(), plans);
            for (const renderer::DerivedTexturePlan& plan : plans) {
                if (stopped()) return false;
                PreparedWorldTerrain::SurfaceTexture t{plan.reference, {}};
                std::vector<std::uint8_t> file;
                if (db->derivations().read(plan.key, file) && assets::deserialize_texture(file, t.blob)) out.surface_textures.push_back(std::move(t));
            }
            out.surface = std::move(db);
        }
    }
    if (stopped()) return false;
    out.stream = terrain::StreamedTerrain::prepare(std::move(bytes), streaming::index_grid(*desc.index), std::move(material), 512, error);
    if (out.stream == nullptr) { error = path + ": " + error; return false; }
    out.path = path;
    out.present = true;
    return true;
}

namespace {
// the load ring, the residency's margin on each side before a chunk is let go, and a cell for the tiles in flight
std::uint32_t terrain_slots(const scene::Project& project, std::string_view profile, std::int32_t load_radius, std::int32_t margin) {
    const std::uint32_t side = static_cast<std::uint32_t>(2 * (load_radius + margin) + 3);
    return static_cast<std::uint32_t>(number(project, profile, "terrain_slots", static_cast<double>(side * side)));
}
// The next texture of the surface material that the store lacks; false once none is left.
bool bind_surface_texture(renderer::TextureStore& textures, PreparedWorldTerrain& prepared) {
    while (!prepared.surface_textures.empty()) {
        const PreparedWorldTerrain::SurfaceTexture next = std::move(prepared.surface_textures.back());
        prepared.surface_textures.pop_back();
        std::string key;
        if (renderer::find_material_texture(textures, next.reference, 4, key) != 0) continue;
        JAGE_PROFILE_ZONE("terrain.surface-texture", "terrain");
        if (textures.add_derived(key, next.blob) == 0) continue;
        // a graph asks for four channels, a texture of fewer under a name of its own: here the same texture
        if (renderer::find_material_texture(textures, next.reference, 4, key) == 0) (void)textures.add_alias(key, next.reference);
        return true;
    }
    return false;
}
}  // namespace

void stage_world_terrain(renderer::Renderer& renderer, const scene::Project& project, std::string_view profile, PreparedWorldTerrain& prepared, std::int32_t load_radius, std::int32_t margin) {
    if (prepared.present) terrain::StreamedTerrain::stage(renderer, *prepared.stream, terrain_slots(project, profile, load_radius, margin));
}

bool step_world_terrain(renderer::Renderer& renderer, PreparedWorldTerrain& prepared) {
    if (!prepared.present) return true;
    if (!renderer.device().takes_work()) return false;
    return !bind_surface_texture(renderer.textures(), prepared) && terrain::StreamedTerrain::step(renderer, *prepared.stream);
}

bool start_world_terrain(renderer::Renderer& renderer, const scene::Project& project, std::string_view profile, PreparedWorldTerrain&& prepared, std::int32_t load_radius, std::int32_t margin,
                         WorldTerrain& out, std::string& error) {
    out = WorldTerrain{};
    if (!prepared.present) return true;
    const std::uint32_t slots = terrain_slots(project, profile, load_radius, margin);
    while (bind_surface_texture(renderer.textures(), prepared)) {}
    const renderer::TextureStore::DerivedSource prev_derived = renderer.textures().derived_source();
    bool installed_derived = false;
    if (const std::shared_ptr<assets::Database> surface = std::move(prepared.surface)) {
        // the terrain keeps both loaders and asks them again for materials it makes later, so they own the database
        const renderer::ProjectTextureLoaders loaders = renderer::project_texture_loaders(*surface, renderer);
        terrain::StreamedTerrain::set_material_loaders(
            *prepared.stream, [surface, load = loaders.load](const std::string& reference, assets::Image& image) { return load(reference, image); },
            [surface, load = loaders.load_import](const std::string& reference, renderer::MaterialTextureImport& import) { return load(reference, import); });
        if (!prev_derived) {
            renderer.textures().set_derived_source(renderer::project_derived_source(*surface, renderer.textures()));
            installed_derived = true;
        }
    }
    out.terrain = terrain::StreamedTerrain::create(renderer, std::move(prepared.stream), slots, error);
    if (installed_derived) renderer.textures().set_derived_source(prev_derived);
    if (!out.terrain) { error = prepared.path + ": " + error; return false; }
    out.slots = slots;
    return true;
}

}  // namespace jage::player
