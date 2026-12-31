// source: thiemann2022, own, manual 15 "Far-field proxies"

#include "jage/core/command_part.hpp"
// Far-field proxies: the scene bake, its files and `jage hlod` (manual 15, "Far-field proxies").
#include "jage/renderer/hlod.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <tuple>
#include <utility>

#include "jage/assets/mesh.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/core/progress.hpp"
#include "jage/core/work.hpp"
#include "jage/core/bench.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/stats.hpp"
#include "jage/core/zone_table.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {
namespace r = rhi;

assets::HlodSettings hlod_settings(const RenderSettings& settings) noexcept {
    assets::HlodSettings s;
    s.cell_size = settings.hlod_cell_size;
    s.triangle_budget = settings.hlod_triangle_budget;
    return s;
}

namespace {
void update_u32(core::Sha256Stream& h, std::uint32_t v) { h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&v), 4)); }
void update_f32(core::Sha256Stream& h, float v) { h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&v), 4)); }
}  // namespace

std::vector<HlodCellPlan> plan_hlod_cells(std::span<const HlodPart> parts, std::span<const core::Sha256> source_digests, const assets::HlodSettings& settings) {
    std::map<std::pair<std::int32_t, std::int32_t>, std::vector<std::uint32_t>> cells;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        std::int32_t x = 0, z = 0;
        assets::hlod_cell_of(static_cast<double>(parts[i].world.m[12]), static_cast<double>(parts[i].world.m[14]), settings.cell_size, x, z);
        cells[{x, z}].push_back(static_cast<std::uint32_t>(i));
    }
    // a member's bytes: its source's digest, its matrix and flags; the canonical order sorts by them
    auto member_bytes = [&](std::uint32_t i) {
        std::array<std::uint8_t, 32 + 64 + 8 + 8> b{};
        const HlodPart& p = parts[i];
        if (p.source < source_digests.size()) std::memcpy(b.data(), source_digests[p.source].bytes.data(), 32);
        std::memcpy(b.data() + 32, p.world.m, 64);
        const std::uint32_t flags = (p.casts ? 1u : 0u) | (p.geometry ? 2u : 0u) | (p.receive_shadows ? 0u : 4u);
        std::memcpy(b.data() + 96, &p.layers, 4);
        std::memcpy(b.data() + 100, &flags, 4);
        std::memcpy(b.data() + 104, &p.stable, 8);
        return b;
    };
    std::vector<HlodCellPlan> out;
    for (auto& [address, members] : cells) {
        HlodCellPlan plan;
        plan.x = address.first; plan.z = address.second;
        std::vector<std::pair<std::array<std::uint8_t, 112>, std::uint32_t>> keyed;
        keyed.reserve(members.size());
        for (const std::uint32_t m : members) keyed.emplace_back(member_bytes(m), m);
        std::sort(keyed.begin(), keyed.end());
        core::Sha256Stream h;
        h.update("jage-hlod");
        update_u32(h, assets::kHlodBakeVersion);
        update_u32(h, static_cast<std::uint32_t>(plan.x)); update_u32(h, static_cast<std::uint32_t>(plan.z));
        update_f32(h, settings.cell_size); update_u32(h, settings.triangle_budget); update_u32(h, settings.samples_per_triangle);
        update_u32(h, static_cast<std::uint32_t>(keyed.size()));
        for (const auto& [bytes, m] : keyed) { h.update(std::span<const std::uint8_t>(bytes.data(), bytes.size())); plan.parts.push_back(m); }
        plan.digest = h.finish();
        out.push_back(std::move(plan));
    }
    return out;
}

bool bake_hlod_plans(std::span<const assets::ImpostorPart> sources, std::span<const HlodPart> parts, std::span<const HlodCellPlan> plans, const assets::HlodSettings& settings, std::vector<assets::HlodProxy>& out, std::vector<double>& ms, std::string& error) {
    JAGE_PROFILE_ZONE("hlod-bake", "renderer");
    if (!assets::valid_hlod_settings(settings, error)) return false;
    // the sources the plans name, each sampled once on the job system
    std::vector<char> needed(sources.size(), 0);
    for (const HlodCellPlan& p : plans) for (const std::uint32_t m : p.parts) { if (m >= parts.size() || parts[m].source >= sources.size()) { error = "hlod: a plan names no part or source"; return false; } needed[parts[m].source] = 1; }
    std::vector<assets::HlodSource> prepared(sources.size());
    for (std::size_t i = 0; i < sources.size(); ++i) prepared[i].part = &sources[i];
    std::vector<std::uint32_t> rebake;
    for (std::uint32_t i = 0; i < sources.size(); ++i) if (needed[i] != 0) rebake.push_back(i);
    if (!jobs::started()) jobs::start();
    {
        jobs::Counter done;
        jobs::ParallelForDesc pf;
        pf.name = "hlod-sample";
        pf.subsystem = "renderer";
        pf.count = rebake.size();
        pf.batch = 1;
        pf.signal = &done;
        pf.fn = [&](std::size_t begin, std::size_t end) { for (std::size_t i = begin; i < end; ++i) assets::prepare_hlod_source(sources[rebake[i]], settings, prepared[rebake[i]]); };
        jobs::parallel_for(std::move(pf));
        jobs::wait(done);
    }
    return bake_prepared_hlod_plans(prepared, parts, plans, settings, out, ms, error);
}

bool bake_prepared_hlod_plans(std::span<const assets::HlodSource> prepared, std::span<const HlodPart> parts, std::span<const HlodCellPlan> plans, const assets::HlodSettings& settings, std::vector<assets::HlodProxy>& out, std::vector<double>& ms, std::string& error) {
    if (!assets::valid_hlod_settings(settings, error)) return false;
    if (!jobs::started()) jobs::start();
    out.assign(plans.size(), assets::HlodProxy{});
    ms.assign(plans.size(), 0.0);
    std::vector<std::string> errors(plans.size());
    std::vector<char> ok(plans.size(), 0);
    {
        jobs::Counter done;
        jobs::ParallelForDesc pf;
        pf.name = "hlod-bake-cell";
        pf.subsystem = "renderer";
        pf.count = plans.size();
        pf.batch = 1;
        pf.signal = &done;
        pf.fn = [&](std::size_t begin, std::size_t end) {
            for (std::size_t c = begin; c < end; ++c) {
                const auto start = std::chrono::steady_clock::now();
                std::vector<assets::HlodInstance> instances;
                instances.reserve(plans[c].parts.size());
                for (const std::uint32_t m : plans[c].parts) {
                    const HlodPart& p = parts[m];
                    assets::HlodInstance in;
                    in.source = p.source; in.world = p.world; in.layers = p.layers; in.casts = p.casts; in.receive_shadows = p.receive_shadows; in.geometry = p.geometry;
                    instances.push_back(in);
                }
                ok[c] = assets::bake_hlod_cell(prepared, instances, plans[c].x, plans[c].z, settings, plans[c].digest, out[c], errors[c]) ? 1 : 0;
                for (const std::uint32_t m : plans[c].parts) if (parts[m].stable != 0) out[c].member_ids.push_back(parts[m].stable);
                std::sort(out[c].member_ids.begin(), out[c].member_ids.end());
                out[c].member_ids.erase(std::unique(out[c].member_ids.begin(), out[c].member_ids.end()), out[c].member_ids.end());
                ms[c] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            }
        };
        jobs::parallel_for(std::move(pf));
        jobs::wait(done);
    }
    for (std::size_t c = 0; c < plans.size(); ++c) if (ok[c] == 0) { error = errors[c]; return false; }
    return true;
}

bool hlod_folder(const scene::Project& project, std::string_view scene, std::string& folder, std::string& error) { return project.scene_path(scene, "hlod", folder, error); }

namespace {

// What the bake reads of one renderer slot: its source (mesh, primitive, material) and the source's digest
struct SourceKey {
    std::uint64_t mesh = 0, material = 0;
    std::uint32_t primitive = 0;
    bool operator<(const SourceKey& o) const noexcept { return std::tie(mesh, primitive, material) < std::tie(o.mesh, o.primitive, o.material); }
};

bool read_hlod_material(assets::Database& db, std::uint64_t id, MaterialAsset& asset, std::string& text, std::vector<std::shared_ptr<const assets::Model>>& held_models,
                        std::string* source, std::string& reason, std::set<std::uint64_t>& warned, bool& keep_source) {
    const assets::AssetId material{id};
    if (material.valid() && !db.find(material) && !db.find_subasset_owner(material)) {
        if (warned.insert(id).second) core::emit(core::Severity::Warning, "renderer", "HLOD proxy: unknown material " + material.str() + ", using the default Lit material");
        id = 0;
    }
    bool graph = false;
    if (!read_bake_material(db, id, asset, text, held_models, source, reason, &graph)) return false;
    keep_source = graph || !Renderer::hlod_member_shader(asset.shader);
    return true;
}

assets::Mat4 to_assets(const Mat4& m) { assets::Mat4 o; std::memcpy(o.m, m.m, 64); return o; }

constexpr std::string_view kNoBakeFrame = "the WorldOrigin has no authored frame_ecef: write the ECEF frame its document was authored in (manual 18, \"The authored frame\")";

// The authored frame of a document's first WorldOrigin; `has` false without one, false with `error` when it has no frame.
bool hlod_frame_of(const scene::Document& doc, bool& has, double out[3], std::string& error) {
    has = false;
    // a Flat world is authored in world coordinates
    const auto flat = [&] { has = true; out[0] = out[1] = out[2] = 0; return true; };
    if (doc.space() == scene::WorldSpace::Flat) return flat();
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* entity = doc.find(id);
        const auto it = entity->components.find("WorldOrigin");
        if (it == entity->components.end()) continue;
        if (scene::said_space(it->second) == scene::WorldSpace::Flat) return flat();
        const core::json::Value* frame = it->second.find("frame_ecef");
        bool good = frame != nullptr && frame->type() == core::json::Type::Array && frame->as_array().size() == 3;
        for (std::size_t k = 0; good && k < 3; ++k) {
            const core::json::Value& v = frame->as_array()[k];
            good = v.is_number() && std::isfinite(v.as_double());
            if (good) out[k] = v.as_double();
        }
        if (!good || (out[0] == 0 && out[1] == 0 && out[2] == 0)) {
            error = entity->name + ": " + std::string(kNoBakeFrame);
            core::emit(core::Severity::Error, "renderer", error);
            return false;
        }
        has = true;
        return true;
    }
    return true;
}

}  // namespace

bool bake_scene_hlod(assets::Database& db, const scene::Document& expanded, std::string_view folder, const RenderSettings& settings, ProjectHlodBake& out, std::string& error, const platform::ResolvedRoot* root) {
    JAGE_PROFILE_ZONE("hlod-bake-scene", "renderer");
    link_renderer_components();
    out = ProjectHlodBake{};
    out.folder = std::string(folder);
    out.settings = hlod_settings(settings);
    if (!assets::valid_hlod_settings(out.settings, error)) return false;
    assets::HlodIndex index;
    if (!hlod_frame_of(expanded, index.has_frame, index.frame_ecef, error)) return false;
    const schema::Type* renderer_type = schema::find_type("MeshRenderer");
    if (renderer_type == nullptr) { error = "the MeshRenderer component is not registered"; return false; }
    const auto read_start = std::chrono::steady_clock::now();
    std::vector<std::shared_ptr<const assets::Model>> held_models;
    const assets::KeepModels keep;
    std::map<std::uint64_t, std::pair<std::vector<assets::MeshPrimitive>, core::Sha256>> meshes;  // by mesh id: primitives, model hash
    std::map<SourceKey, std::uint32_t> source_index;
    std::set<std::uint64_t> warned_materials;
    std::vector<assets::ImpostorPart> sources;
    std::vector<core::Sha256> source_digests;
    std::vector<HlodPart> parts;
    bool ok = true;
    for (const scene::LocalId id : expanded.all()) {
        const scene::Entity* e = expanded.find(id);
        const auto rit = e->components.find("MeshRenderer");
        if (rit == e->components.end() || !scene::enabled_in_hierarchy(expanded, id)) continue;
        MeshRenderer mr;
        std::vector<schema::Issue> si;
        if (!schema::from_json(*renderer_type, rit->second, &mr, si, scene::scene_ref_codec())) { error += e->name + ": the MeshRenderer does not read; "; ok = false; continue; }
        if (!mr.is_static || mr.mesh.id == 0) continue;
        auto mit = meshes.find(mr.mesh.id);
        if (mit == meshes.end()) {
            std::vector<assets::MeshPrimitive> prims;
            core::Sha256 hash;
            std::string why;
            if (!assets::load_model_primitives(db, assets::AssetId{mr.mesh.id}, prims, hash, why, assets::AssetRequester::engine("renderer", "hlod"))) { error += e->name + ": " + why + "; "; ok = false; continue; }
            mit = meshes.emplace(mr.mesh.id, std::make_pair(std::move(prims), hash)).first;
        }
        const std::vector<assets::MeshPrimitive>& prims = mit->second.first;
        // the finest LOD group levels, ShadowsOnly and unseen weather proxies hide behind the proxy without drawing in it
        bool geometry = mr.shadow_casting_mode != ShadowCastingMode::ShadowsOnly && mr.weather_cover != WeatherCover::Only;
        if (const auto lit = e->components.find("LodMember"); lit != e->components.end()) {
            const core::json::Value* group = lit->second.find("group");
            const core::json::Value* level = lit->second.find("level");
            const scene::Entity* g = group != nullptr && group->type() == core::json::Type::String ? expanded.find(scene::LocalId::parse(group->as_string())) : nullptr;
            const core::json::Value* levels = nullptr;
            if (g != nullptr) if (const auto git = g->components.find("LodGroup"); git != g->components.end()) levels = git->second.find("levels");
            if (levels != nullptr && levels->type() == core::json::Type::Array && level != nullptr && level->is_number() && level->as_double() + 1 < static_cast<double>(levels->as_array().size())) geometry = false;
        }
        // the slots the extractor draws: slot 0, a later slot with a material (a slot past the primitives the last again)
        std::vector<std::size_t> slots{0};
        for (std::size_t s = 1; s < material_count(mr); ++s) if (material_of(mr, s) != 0) slots.push_back(s);
        for (const std::size_t slot : slots) {
            const SourceKey key{mr.mesh.id, material_of(mr, slot), static_cast<std::uint32_t>(std::min(slot, prims.size() - 1))};
            auto sit = source_index.find(key);
            if (sit == source_index.end()) {
                MaterialAsset asset;
                std::string text, why;
                bool keep_source = false;
                if (!read_hlod_material(db, key.material, asset, text, held_models, nullptr, why, warned_materials, keep_source)) { error += e->name + ": " + why + "; "; ok = false; break; }
                if (keep_source) { sit = source_index.emplace(key, 0xFFFFFFFFu).first; }
                else {
                    // the source: the renderer's lowest mesh LOD with its material, hashed with everything the bake reads
                    const assets::MeshPrimitive& prim = prims[key.primitive];
                    assets::MeshBlob blob;
                    const assets::MeshTarget target;
                    if (!assets::derive_mesh(db.derivations(), prim, mit->second.second, target, blob, why) || blob.lods.empty()) { error += e->name + ": " + why + "; "; ok = false; break; }
                    assets::ImpostorPart part;
                    part.mesh = blob.lods.back().mesh;
                    if (part.mesh.tangents.size() != part.mesh.positions.size()) assets::generate_tangents(part.mesh);
                    core::Sha256Stream h;
                    h.update("mesh");
                    h.update(assets::mesh_derivation_key(mit->second.second, prim.name, target).hex());
                    h.update("material");
                    h.update(text);
                    const MaterialTextureLoader load = bake_texture_loader(db, h);
                    const MaterialTextureImportLoader load_import = bake_import_loader(db, h);
                    if (!impostor_surface(asset, load, part.surface, out.issues, why, load_import)) { error += e->name + ": " + why + "; "; ok = false; break; }
                    if (asset.transparent()) out.issues.push_back(e->name + ": a transparent surface bakes opaque into its cell's proxy");
                    sit = source_index.emplace(key, static_cast<std::uint32_t>(sources.size())).first;
                    sources.push_back(std::move(part));
                    source_digests.push_back(db.derivations().relaxed_key(h.finish()));
                }
            }
            if (sit->second == 0xFFFFFFFFu) { ++out.kept_sources; continue; }
            HlodPart p;
            p.source = sit->second;
            p.world = to_assets(scene::document_world_matrix(expanded, id));
            p.layers = mr.layers;
            p.casts = mr.shadow_casting_mode != ShadowCastingMode::Off;
            p.receive_shadows = mr.receive_shadows;
            p.geometry = geometry;
            p.stable = e->stable;
            parts.push_back(p);
        }
    }
    out.read_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - read_start).count();
    if (!ok) return false;
    out.static_parts = static_cast<std::uint32_t>(parts.size());
    out.sources = static_cast<std::uint32_t>(sources.size());
    // the plan, against the files of the last bake: a cell whose file carries its digest stays
    const std::vector<HlodCellPlan> plans = plan_hlod_cells(parts, source_digests, out.settings);
    std::vector<HlodCellPlan> rebake;
    std::vector<std::size_t> rebake_index;
    for (std::size_t c = 0; c < plans.size(); ++c) {
        std::vector<std::uint8_t> bytes;
        core::Sha256 existing;
        std::string kept_path, refused;
        // a kept cell is read through the project root; one it refuses is baked again
        const bool same = platform::checked_child(root, out.folder, assets::hlod_cell_file(plans[c].x, plans[c].z), kept_path, refused) && platform::read_file(kept_path, bytes) && assets::hlod_digest(bytes, existing) && existing == plans[c].digest;
        ProjectHlodCell cell;
        cell.x = plans[c].x; cell.z = plans[c].z;
        cell.digest = plans[c].digest;
        cell.members = static_cast<std::uint32_t>(plans[c].parts.size());
        if (same) {
            assets::HlodProxy kept;
            std::string why;
            if (!assets::deserialize_hlod(bytes, kept, why)) { rebake.push_back(plans[c]); rebake_index.push_back(c); }
            else { cell.triangles = static_cast<std::uint32_t>(kept.indices.size() / 3); cell.source_triangles = kept.source_triangles; cell.max_error = kept.max_error; }
        } else { rebake.push_back(plans[c]); rebake_index.push_back(c); }
        out.cells.push_back(cell);
    }
    std::vector<assets::HlodProxy> baked;
    std::vector<double> ms;
    const auto bake_start = std::chrono::steady_clock::now();
    core::Work work("Bake far-field proxies", true);
    constexpr std::size_t kCells = 4;  // between two looks at a cancel; nothing is written before all are baked
    for (std::size_t b = 0; b < rebake.size(); b += kCells) {
        work.step("cells", b, rebake.size());
        if (work.cancelled()) { error = "cancelled: the proxies of the last bake stay"; return false; }
        std::vector<assets::HlodProxy> some;
        std::vector<double> some_ms;
        if (!bake_hlod_plans(sources, parts, std::span(rebake).subspan(b, std::min(kCells, rebake.size() - b)), out.settings, some, some_ms, error)) return false;
        std::move(some.begin(), some.end(), std::back_inserter(baked));
        ms.insert(ms.end(), some_ms.begin(), some_ms.end());
        work.advance(std::min(b + kCells, rebake.size()));
    }
    work.step("write");
    if (work.cancelled()) { error = "cancelled: the proxies of the last bake stay"; return false; }
    out.bake_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - bake_start).count();
    if (!platform::create_directories(out.folder)) { error = "cannot create " + out.folder; return false; }
    for (std::size_t t = 0; t < rebake.size(); ++t) {
        ProjectHlodCell& cell = out.cells[rebake_index[t]];
        cell.baked = true;
        cell.bake_ms = ms[t];
        cell.triangles = static_cast<std::uint32_t>(baked[t].indices.size() / 3);
        cell.source_triangles = baked[t].source_triangles;
        cell.max_error = baked[t].max_error;
        const std::string path = platform::join(out.folder, assets::hlod_cell_file(cell.x, cell.z));
        if (!platform::write_file(path, assets::serialize_hlod(baked[t]))) { error = "cannot write " + path; return false; }
    }
    // the index, and the files of cells this bake has no more
    index.settings = out.settings;
    for (std::size_t c = 0; c < plans.size(); ++c) {
        assets::HlodIndexCell ic;
        ic.x = plans[c].x; ic.z = plans[c].z;
        ic.file = assets::hlod_cell_file(ic.x, ic.z);
        ic.digest = plans[c].digest;
        ic.members = out.cells[c].members;
        ic.triangles = out.cells[c].triangles;
        std::vector<std::uint8_t> bytes;
        assets::HlodProxy p;
        std::string why;
        if (std::string cell_path; platform::checked_child(root, out.folder, ic.file, cell_path, why) && platform::read_file(cell_path, bytes) && assets::deserialize_hlod(bytes, p, why)) for (int k = 0; k < 3; ++k) { ic.bounds_min[k] = p.bounds_min[k]; ic.bounds_max[k] = p.bounds_max[k]; }
        index.cells.push_back(ic);
    }
    std::vector<platform::FileInfo> files;
    (void)platform::list_directory(out.folder, files);
    for (const platform::FileInfo& f : files) {
        if (f.directory || platform::extension(f.name) != ".jagehlod") continue;
        if (std::none_of(index.cells.begin(), index.cells.end(), [&](const assets::HlodIndexCell& c) { return c.file == f.name; })) { (void)platform::remove_file(platform::join(out.folder, f.name)); ++out.removed; }
    }
    const std::string index_path = platform::join(out.folder, "index.json");
    if (!platform::write_text(index_path, core::json::write(assets::hlod_index_json(index)) + "\n")) { error = "cannot write " + index_path; return false; }
    return true;
}

bool load_scene_hlod(std::string_view folder, std::vector<assets::HlodProxy>& out, std::string& error, const platform::ResolvedRoot* root) {
    JAGE_PROFILE_ZONE("hlod-load", "renderer");
    out.clear();
    std::string index_path;
    if (!platform::checked_child(root, folder, "index.json", index_path, error)) return false;
    if (!platform::exists(index_path)) return true;
    std::string text;
    core::json::Value v;
    core::json::ParseError perr;
    assets::HlodIndex index;
    if (!platform::read_text(index_path, text) || !core::json::parse(text, v, perr)) { error = index_path + ": not readable JSON"; return false; }
    if (!assets::parse_hlod_index(v, index, error)) { error = index_path + ": " + error; return false; }
    for (const assets::HlodIndexCell& c : index.cells) {
        std::vector<std::uint8_t> bytes;
        assets::HlodProxy p;
        std::string path;
        if (!platform::checked_child(root, folder, c.file, path, error)) return false;
        if (!platform::read_file(path, bytes) || !assets::deserialize_hlod(bytes, p, error)) { error = path + ": " + (error.empty() ? std::string("missing") : error); return false; }
        if (p.cell_x != c.x || p.cell_z != c.z || !(p.digest == c.digest) || p.members != c.members || p.cell_size != index.settings.cell_size) { error = path + ": does not match its index entry; bake the scene again"; return false; }
        p.has_frame = index.has_frame;
        std::copy(std::begin(index.frame_ecef), std::end(index.frame_ecef), std::begin(p.frame_ecef));
        out.push_back(std::move(p));
    }
    return true;
}

namespace {

// A world bake's shared inputs: each mesh primitive's lowest LOD once, each map decoded once, each source sampled once.
struct WorldSources {
    assets::Database& db;
    const assets::HlodSettings& settings;
    std::map<std::uint64_t, std::pair<std::vector<assets::MeshPrimitive>, core::Sha256>> meshes;
    std::map<std::pair<std::uint64_t, std::uint32_t>, std::pair<std::unique_ptr<assets::ImpostorPart>, std::string>> geometry;  // the lowest LOD, its derivation key
    std::map<std::string, std::pair<assets::Image, core::Sha256>> maps;  // reference: the decoded map and the digest of what loading it read
    std::map<std::string, bool> unreadable;
    std::map<SourceKey, std::uint32_t> index;
    std::vector<assets::HlodSource> sources;
    std::vector<core::Sha256> digests;
    std::vector<std::vector<std::string>> carried;  // per source: the assets below assets/ whose data it samples
    std::vector<std::shared_ptr<const assets::Model>> held_models;
    std::set<std::uint64_t> warned_materials;
    double sample_ms = 0;
};

MaterialTextureLoader cached_maps(WorldSources& w, core::Sha256Stream& h) {
    return [&w, &h](const std::string& reference, assets::Image& img) {
        std::string cache_key = reference;
        if (const BakeTextureSlot* slot = active_bake_texture_slot(); slot != nullptr)
            cache_key += "|" + std::to_string(static_cast<int>(slot->family)) + "|" + slot->property + (slot->is_graph ? "g" : "m") + (slot->graph_linear ? "l" : "s") + (slot->explicit_srgb ? (*slot->explicit_srgb ? "1" : "0") : "-") + std::to_string(static_cast<int>(slot->graph_default));
        auto it = w.maps.find(cache_key);
        if (it == w.maps.end()) {
            if (w.unreadable.contains(cache_key)) return false;
            core::Sha256Stream inner;
            assets::Image decoded;
            if (!bake_texture_loader(w.db, inner)(reference, decoded)) { w.unreadable[cache_key] = true; return false; }
            it = w.maps.emplace(cache_key, std::make_pair(std::move(decoded), inner.finish())).first;
        }
        h.update(std::span<const std::uint8_t>(it->second.second.bytes.data(), 32));
        img = it->second.first;
        return true;
    };
}

// The static renderers of one chunk document as parts; a new (mesh, primitive, material) becomes a sampled source.
bool collect_world_parts(WorldSources& w, const scene::Document& expanded, const schema::Type& renderer_type, std::vector<HlodPart>& parts, WorldHlodBake& out, std::string& error) {
    bool ok = true;
    for (const scene::LocalId id : expanded.all()) {
        const scene::Entity* e = expanded.find(id);
        const auto rit = e->components.find("MeshRenderer");
        if (rit == e->components.end() || !scene::enabled_in_hierarchy(expanded, id)) continue;
        MeshRenderer mr;
        std::vector<schema::Issue> si;
        if (!schema::from_json(renderer_type, rit->second, &mr, si, scene::scene_ref_codec())) { error += e->name + ": the MeshRenderer does not read; "; ok = false; continue; }
        if (!mr.is_static || mr.mesh.id == 0) continue;
        auto mit = w.meshes.find(mr.mesh.id);
        if (mit == w.meshes.end()) {
            std::vector<assets::MeshPrimitive> prims;
            core::Sha256 hash;
            std::string why;
            if (!assets::load_model_primitives(w.db, assets::AssetId{mr.mesh.id}, prims, hash, why, assets::AssetRequester::engine("renderer", "hlod"))) { error += e->name + ": " + why + "; "; ok = false; continue; }
            mit = w.meshes.emplace(mr.mesh.id, std::make_pair(std::move(prims), hash)).first;
        }
        const std::vector<assets::MeshPrimitive>& prims = mit->second.first;
        bool geometry = mr.shadow_casting_mode != ShadowCastingMode::ShadowsOnly && mr.weather_cover != WeatherCover::Only;
        if (const auto lit = e->components.find("LodMember"); lit != e->components.end()) {
            const core::json::Value* group = lit->second.find("group");
            const core::json::Value* level = lit->second.find("level");
            const scene::Entity* g = group != nullptr && group->type() == core::json::Type::String ? expanded.find(scene::LocalId::parse(group->as_string())) : nullptr;
            const core::json::Value* levels = nullptr;
            if (g != nullptr) if (const auto git = g->components.find("LodGroup"); git != g->components.end()) levels = git->second.find("levels");
            if (levels != nullptr && levels->type() == core::json::Type::Array && level != nullptr && level->is_number() && level->as_double() + 1 < static_cast<double>(levels->as_array().size())) geometry = false;
        }
        std::vector<std::size_t> slots{0};
        for (std::size_t s = 1; s < material_count(mr); ++s) if (material_of(mr, s) != 0) slots.push_back(s);
        for (const std::size_t slot : slots) {
            const SourceKey key{mr.mesh.id, material_of(mr, slot), static_cast<std::uint32_t>(std::min(slot, prims.size() - 1))};
            auto sit = w.index.find(key);
            if (sit == w.index.end()) {
                MaterialAsset asset;
                std::string text, why, material_source;
                bool keep_source = false;
                if (!read_hlod_material(w.db, key.material, asset, text, w.held_models, &material_source, why, w.warned_materials, keep_source)) { error += e->name + ": " + why + "; "; ok = false; break; }
                if (keep_source) { sit = w.index.emplace(key, 0xFFFFFFFFu).first; }
                else {
                    auto git = w.geometry.find({key.mesh, key.primitive});
                    if (git == w.geometry.end()) {
                        const assets::MeshPrimitive& prim = prims[key.primitive];
                        assets::MeshBlob blob;
                        const assets::MeshTarget target;
                        if (!assets::derive_mesh(w.db.derivations(), prim, mit->second.second, target, blob, why) || blob.lods.empty()) { error += e->name + ": " + why + "; "; ok = false; break; }
                        auto part = std::make_unique<assets::ImpostorPart>();
                        part->mesh = blob.lods.back().mesh;
                        if (part->mesh.tangents.size() != part->mesh.positions.size()) assets::generate_tangents(part->mesh);
                        git = w.geometry.emplace(std::make_pair(key.mesh, key.primitive), std::make_pair(std::move(part), assets::mesh_derivation_key(mit->second.second, prim.name, target).hex())).first;
                    }
                    core::Sha256Stream h;
                    h.update("mesh");
                    h.update(git->second.second);
                    h.update("material");
                    h.update(text);
                    // the source sampled through its material at once; its maps drop with it, the shared geometry stays
                    assets::ImpostorPart sampled;
                    sampled.mesh = git->second.first->mesh;
                    std::vector<std::string> carried;
                    if (const auto mesh = w.db.find(assets::AssetId{key.mesh}); mesh != nullptr) carried.push_back(mesh->path);
                    else if (const auto owner = w.db.find_subasset_owner(assets::AssetId{key.mesh}); owner != nullptr) carried.push_back(owner->path);
                    if (!material_source.empty()) carried.push_back(material_source);
                    const MaterialTextureLoader load = [&carried, &w, maps = cached_maps(w, h)](const std::string& reference, assets::Image& img) {
                        for (std::string& src : bake_reference_sources(w.db, reference)) carried.push_back(std::move(src));
                        return maps(reference, img);
                    };
                    const MaterialTextureImportLoader load_import = bake_import_loader(w.db, h);
                    if (!impostor_surface(asset, load, sampled.surface, out.issues, why, load_import)) { error += e->name + ": " + why + "; "; ok = false; break; }
                    if (asset.transparent()) out.issues.push_back(e->name + ": a transparent surface bakes opaque into its cell's proxy");
                    const auto sample_start = std::chrono::steady_clock::now();
                    assets::HlodSource source;
                    assets::prepare_hlod_source(sampled, w.settings, source);
                    source.part = git->second.first.get();
                    w.sample_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sample_start).count();
                    sit = w.index.emplace(key, static_cast<std::uint32_t>(w.sources.size())).first;
                    w.sources.push_back(std::move(source));
                    w.digests.push_back(w.db.derivations().relaxed_key(h.finish()));
                    w.carried.push_back(std::move(carried));
                }
            }
            if (sit->second == 0xFFFFFFFFu) { ++out.kept_sources; continue; }
            HlodPart p;
            p.source = sit->second;
            p.world = to_assets(scene::document_world_matrix(expanded, id));
            p.layers = mr.layers;
            p.casts = mr.shadow_casting_mode != ShadowCastingMode::Off;
            p.receive_shadows = mr.receive_shadows;
            p.geometry = geometry;
            p.stable = e->stable;
            parts.push_back(p);
        }
    }
    return ok;
}

struct ChunkBake {
    std::string key, folder;
    core::Sha256 digest;
    std::vector<std::string> sources;  // what its parts' sources carry, sorted
    std::vector<HlodCellPlan> plans;
    std::vector<assets::HlodIndexCell> cells;  // per plan
    std::vector<char> kept;                    // per plan: its file carries its digest
};

}  // namespace

bool bake_world_hlod(assets::Database& db, const scene::Project& project, std::string_view world, const RenderSettings& settings, WorldHlodBake& out, std::string& error) {
    JAGE_PROFILE_ZONE("hlod-bake-world", "renderer");
    link_renderer_components();
    out = WorldHlodBake{};
    out.settings = hlod_settings(settings);
    if (!assets::valid_hlod_settings(out.settings, error)) return false;
    const schema::Type* renderer_type = schema::find_type("MeshRenderer");
    if (renderer_type == nullptr) { error = "the MeshRenderer component is not registered"; return false; }
    std::string chunks_dir;
    if (!project.scene_path(world, "hlod", out.folder, error) || !project.scene_path(world, "chunks", chunks_dir, error)) return false;
    const auto read_start = std::chrono::steady_clock::now();
    std::vector<platform::FileInfo> listed;
    if (!platform::list_directory(chunks_dir, listed)) { error = "world " + std::string(world) + " has no chunks folder"; return false; }
    std::vector<std::string> keys;
    for (const platform::FileInfo& f : listed) if (f.directory) keys.push_back(f.name);
    std::sort(keys.begin(), keys.end());
    scene::PrefabCache prefabs;
    const scene::PrefabLoader loader = scene::project_prefab_loader(project, prefabs);
    bool has_frame = false;
    double frame_ecef[3]{};
    {
        scene::Document root;
        std::vector<scene::Issue> issues;
        std::string why;
        if (project.load_document(world, root, issues, why)) {
            scene::Document expanded;
            (void)scene::expand_prefabs(root, loader, expanded, issues, prefabs);
            if (!hlod_frame_of(expanded, has_frame, frame_ecef, error)) { error = std::string(world) + ": " + error; return false; }
        }
    }
    WorldSources w{db, out.settings, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, 0};
    std::vector<HlodPart> parts;
    std::vector<ChunkBake> chunks;
    const assets::KeepModels keep;
    for (const std::string& key : keys) {
        scene::Document doc;
        std::vector<scene::Issue> issues;
        std::string dir;
        if (!project.scene_path(std::string(world) + "/" + key, "", dir, error) || !project.load_document(std::string(world) + "/" + key, doc, issues, error)) { out.issues.push_back(std::string(world) + "/" + key + ": does not load, no far-field proxies"); continue; }
        scene::Document expanded;
        (void)scene::expand_prefabs(doc, loader, expanded, issues, prefabs);
        double chunk_frame[3]{};
        bool chunk_has_frame = false;
        if (!hlod_frame_of(expanded, chunk_has_frame, chunk_frame, error)) { error = std::string(world) + "/" + key + ": " + error; return false; }
        if (chunk_has_frame) {
            if (has_frame && !std::equal(std::begin(frame_ecef), std::end(frame_ecef), std::begin(chunk_frame))) { error = std::string(world) + "/" + key + ": its WorldOrigin differs from the world frame"; return false; }
            std::copy(std::begin(chunk_frame), std::end(chunk_frame), std::begin(frame_ecef));
            has_frame = true;
        }
        const std::size_t begin = parts.size();
        if (!collect_world_parts(w, expanded, *renderer_type, parts, out, error)) { error = std::string(world) + "/" + key + ": " + error; return false; }
        ChunkBake c;
        c.key = key;
        if (!project.scene_path(world, "hlod/" + key, c.folder, error)) return false;
        c.digest = scene::directory_digest(dir, project.resolved_root().get());
        for (std::size_t i = begin; i < parts.size(); ++i) c.sources.insert(c.sources.end(), w.carried[parts[i].source].begin(), w.carried[parts[i].source].end());
        std::sort(c.sources.begin(), c.sources.end());
        c.sources.erase(std::unique(c.sources.begin(), c.sources.end()), c.sources.end());
        c.plans = plan_hlod_cells(std::span<const HlodPart>(parts).subspan(begin), w.digests, out.settings);
        for (HlodCellPlan& p : c.plans) for (std::uint32_t& m : p.parts) m += static_cast<std::uint32_t>(begin);
        chunks.push_back(std::move(c));
    }
    out.chunks = static_cast<std::uint32_t>(chunks.size());
    out.static_parts = static_cast<std::uint32_t>(parts.size());
    out.sources = static_cast<std::uint32_t>(w.sources.size());
    out.sample_ms = w.sample_ms;
    // what the last bake left: a cell whose file carries its digest stays
    std::vector<std::pair<std::size_t, std::size_t>> rebake;  // chunk, plan
    for (std::size_t k = 0; k < chunks.size(); ++k) {
        ChunkBake& c = chunks[k];
        c.cells.resize(c.plans.size());
        c.kept.assign(c.plans.size(), 0);
        for (std::size_t i = 0; i < c.plans.size(); ++i) {
            assets::HlodIndexCell& ic = c.cells[i];
            ic.x = c.plans[i].x; ic.z = c.plans[i].z;
            ic.file = assets::hlod_cell_file(ic.x, ic.z);
            ic.digest = c.plans[i].digest;
            ic.members = static_cast<std::uint32_t>(c.plans[i].parts.size());
            std::vector<std::uint8_t> bytes;
            assets::HlodProxy kept;
            std::string why;
            // the kept cell is read through the project root; one it refuses is baked again
            std::string cell_path;
            if (project.scene_path(world, "hlod/" + c.key + "/" + ic.file, cell_path, why) && platform::read_file(cell_path, bytes) && assets::deserialize_hlod(bytes, kept, why) && kept.digest == ic.digest) {
                c.kept[i] = 1;
                ic.triangles = static_cast<std::uint32_t>(kept.indices.size() / 3);
                for (int a = 0; a < 3; ++a) { ic.bounds_min[a] = kept.bounds_min[a]; ic.bounds_max[a] = kept.bounds_max[a]; }
                out.triangles += ic.triangles;
                out.source_triangles += kept.source_triangles;
                out.bytes += bytes.size();
            } else {
                rebake.emplace_back(k, i);
            }
        }
        out.cells += static_cast<std::uint32_t>(c.plans.size());
    }
    out.read_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - read_start).count() - out.sample_ms;
    // the cells in batches, each written as it is baked, so the proxies of a whole world are never in memory at once
    constexpr std::size_t kBatch = 256;
    core::Work work("Bake far-field proxies", true);
    for (std::size_t b = 0; b < rebake.size(); b += kBatch) {
        work.step("cells", b, rebake.size());
        if (work.cancelled()) { error = "cancelled: the cells baked so far stay, the next bake goes on"; return false; }
        const std::size_t e = std::min(rebake.size(), b + kBatch);
        std::vector<HlodCellPlan> plans;
        for (std::size_t i = b; i < e; ++i) plans.push_back(chunks[rebake[i].first].plans[rebake[i].second]);
        std::vector<assets::HlodProxy> baked;
        std::vector<double> ms;
        const auto bake_start = std::chrono::steady_clock::now();
        if (!bake_prepared_hlod_plans(w.sources, parts, plans, out.settings, baked, ms, error)) return false;
        out.bake_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - bake_start).count();
        work.advance(e);
        if (work.cancelled()) { error = "cancelled: the cells baked so far stay, the next bake goes on"; return false; }
        const auto write_start = std::chrono::steady_clock::now();
        for (std::size_t i = b; i < e; ++i) {
            ChunkBake& c = chunks[rebake[i].first];
            const assets::HlodProxy& p = baked[i - b];
            assets::HlodIndexCell& ic = c.cells[rebake[i].second];
            ic.triangles = static_cast<std::uint32_t>(p.indices.size() / 3);
            for (int a = 0; a < 3; ++a) { ic.bounds_min[a] = p.bounds_min[a]; ic.bounds_max[a] = p.bounds_max[a]; }
            const std::vector<std::uint8_t> bytes = assets::serialize_hlod(p);
            std::string path;
            if (!project.scene_path(world, "hlod/" + c.key, c.folder, error) || !project.scene_path(world, "hlod/" + c.key + "/" + ic.file, path, error)) return false;
            if (!platform::create_directories(c.folder)) { error = "cannot create " + c.folder; return false; }
            if (!platform::write_file(path, bytes)) { error = "cannot write " + path; return false; }
            ++out.cells_baked;
            out.triangles += ic.triangles;
            out.source_triangles += p.source_triangles;
            out.bytes += bytes.size();
        }
        out.write_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - write_start).count();
    }
    work.step("write");
    if (work.cancelled()) { error = "cancelled: the cells baked so far stay, the next bake goes on"; return false; }
    // each chunk's index with the digest it was baked from; files of cells and folders of chunks the world has no more go
    const auto write_start = std::chrono::steady_clock::now();
    for (ChunkBake& c : chunks) {
        if (!project.scene_path(world, "hlod/" + c.key, c.folder, error)) return false;
        std::vector<platform::FileInfo> files;
        (void)platform::list_directory(c.folder, files);
        for (const platform::FileInfo& f : files)
            if (!f.directory && platform::extension(f.name) == ".jagehlod" && std::none_of(c.cells.begin(), c.cells.end(), [&](const assets::HlodIndexCell& x) { return x.file == f.name; })) { (void)platform::remove_file(platform::join(c.folder, f.name)); ++out.removed; }
        if (c.cells.empty()) {
            if (platform::exists(c.folder)) (void)platform::remove_directory(c.folder);
            continue;
        }
        assets::HlodIndex index;
        index.settings = out.settings;
        index.cells = c.cells;
        index.has_frame = has_frame;
        std::copy(std::begin(frame_ecef), std::end(frame_ecef), std::begin(index.frame_ecef));
        index.has_chunk = true;
        index.chunk = c.digest;
        index.has_sources = true;
        index.sources = c.sources;
        const std::string text = core::json::write(assets::hlod_index_json(index)) + "\n";
        std::string index_path;
        if (!project.scene_path(world, "hlod/" + c.key + "/index.json", index_path, error)) return false;
        std::string old;
        if (platform::read_text(index_path, old) && old == text) continue;
        if (!platform::create_directories(c.folder) || !platform::write_text(index_path, text)) { error = "cannot write " + index_path; return false; }
        ++out.chunks_written;
    }
    std::vector<platform::FileInfo> folders;
    if (!project.scene_path(world, "hlod", out.folder, error)) return false;
    (void)platform::list_directory(out.folder, folders);
    // a listed folder goes only when it is no link, or a link the project root accepts
    for (const platform::FileInfo& f : folders) {
        if (!f.directory || std::binary_search(keys.begin(), keys.end(), f.name)) continue;
        std::string stale, refused;
        if (!project.scene_path(world, "hlod/" + f.name, stale, refused)) { out.issues.push_back("hlod/" + f.name + " kept: " + refused); continue; }
        (void)platform::remove_directory(stale);
        ++out.removed;
    }
    out.write_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - write_start).count();
    return true;
}

namespace {

core::json::Value bake_json(const ProjectHlodBake& b) {
    using core::json::Value;
    core::json::Object o;
    o.emplace_back("folder", Value(b.folder));
    o.emplace_back("cell_size", Value(static_cast<double>(b.settings.cell_size)));
    o.emplace_back("triangle_budget", Value(static_cast<std::int64_t>(b.settings.triangle_budget)));
    o.emplace_back("static_parts", Value(static_cast<std::int64_t>(b.static_parts)));
    o.emplace_back("kept_sources", Value(static_cast<std::int64_t>(b.kept_sources)));
    o.emplace_back("sources", Value(static_cast<std::int64_t>(b.sources)));
    o.emplace_back("removed", Value(static_cast<std::int64_t>(b.removed)));
    o.emplace_back("read_ms", Value(b.read_ms));
    o.emplace_back("bake_ms", Value(b.bake_ms));
    core::json::Array cells;
    for (const ProjectHlodCell& c : b.cells) {
        core::json::Object e;
        e.emplace_back("x", Value(static_cast<std::int64_t>(c.x)));
        e.emplace_back("z", Value(static_cast<std::int64_t>(c.z)));
        e.emplace_back("digest", Value(c.digest.hex()));
        e.emplace_back("members", Value(static_cast<std::int64_t>(c.members)));
        e.emplace_back("triangles", Value(static_cast<std::int64_t>(c.triangles)));
        e.emplace_back("source_triangles", Value(static_cast<std::int64_t>(c.source_triangles)));
        e.emplace_back("max_error", Value(static_cast<double>(c.max_error)));
        e.emplace_back("baked", Value(c.baked));
        e.emplace_back("bake_ms", Value(c.bake_ms));
        cells.emplace_back(std::move(e));
    }
    o.emplace_back("cells", Value(std::move(cells)));
    core::json::Array issues;
    for (const std::string& i : b.issues) issues.emplace_back(i);
    o.emplace_back("issues", Value(std::move(issues)));
    return Value(std::move(o));
}

int cmd_hlod_run(std::span<const std::string_view> args, core::Progress& progress) {
    static const char* const kUsage = "usage: jage hlod bake|info <project> <scene|world> [--profile <name>] [--report <file>] [--progress]\n";
    if (args.empty()) { std::printf("%s", kUsage); return 2; }
    if (const auto part = core::command_part("hlod", args)) return part(args);
    if ((args[0] != "bake" && args[0] != "info") || args.size() < 3) { std::printf("%s", kUsage); return 2; }
    std::string report, profile_name;
    for (std::size_t i = 3; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        if (args[i] == "--progress") continue;
        if (args[i] == "--report" && has) report = std::string(args[++i]);
        else if (args[i] == "--profile" && has) profile_name = std::string(args[++i]);
        else { std::printf("unknown argument %s\n%s", std::string(args[i]).c_str(), kUsage); return 2; }
    }
    scene::Project project;
    std::string error;
    if (!project.open(args[1], error)) { progress.print("%s\n", error.c_str()); return 1; }
    const shaders::ProjectRootScope root_scope(project.resolved_root());
    const std::string scene_name(args[2]);
    std::string folder;
    if (!hlod_folder(project, scene_name, folder, error)) { progress.print("%s\n", error.c_str()); return 1; }
    const bool is_world = std::any_of(project.documents().begin(), project.documents().end(), [&](const scene::DocumentEntry& d) { return d.kind == "world" && d.name == scene_name; });
    if (args[0] == "info" && is_world) {
        // a world: each chunk's folder through the checked reader
        std::vector<platform::FileInfo> folders;
        (void)platform::list_directory(folder, folders);
        std::uint64_t tris = 0, members = 0, cells = 0, chunks = 0;
        for (const platform::FileInfo& f : folders) {
            if (!f.directory) continue;
            std::vector<assets::HlodProxy> proxies;
            std::string chunk;
            if (!project.below(folder, f.name, chunk, error) || !load_scene_hlod(chunk, proxies, error, project.resolved_root().get())) { progress.print("%s\n", error.c_str()); return 1; }
            ++chunks;
            for (const assets::HlodProxy& p : proxies) { ++cells; tris += p.indices.size() / 3; members += p.members; }
        }
        progress.print("%llu chunks, %llu cells, %llu members, %llu proxy triangles in %s\n", static_cast<unsigned long long>(chunks), static_cast<unsigned long long>(cells), static_cast<unsigned long long>(members), static_cast<unsigned long long>(tris), folder.c_str());
        return 0;
    }
    if (args[0] == "info") {
        std::vector<assets::HlodProxy> proxies;
        if (!load_scene_hlod(folder, proxies, error, project.resolved_root().get())) { progress.print("%s\n", error.c_str()); return 1; }
        std::uint64_t tris = 0, members = 0;
        for (const assets::HlodProxy& p : proxies) {
            tris += p.indices.size() / 3; members += p.members;
            progress.print("cell (%d, %d): %u members, %zu triangles from %llu, error %.3f m, %s\n", static_cast<int>(p.cell_x), static_cast<int>(p.cell_z), p.members, p.indices.size() / 3, static_cast<unsigned long long>(p.source_triangles), static_cast<double>(p.max_error), p.digest.hex().c_str());
        }
        progress.print("%zu cells, %llu members, %llu proxy triangles in %s\n", proxies.size(), static_cast<unsigned long long>(members), static_cast<unsigned long long>(tris), folder.c_str());
        return 0;
    }
    RenderSettings settings;
    {
        const core::json::Value* profile_settings = nullptr;
        for (const scene::Profile& pr : project.profiles()) if (pr.name == profile_name) profile_settings = &pr.settings;
        std::vector<std::string> issues;
        render_settings_from_json(project_renderer_json(project.settings(), profile_settings, profile_name), settings, issues);
        for (const std::string& i : issues) progress.print("%s\n", i.c_str());
    }
    if (is_world) {
        assets::Database db(project.resolved_root());
        if (!db.open()) { progress.print("the project's asset database did not open\n"); return 1; }
        db.set_listing(assets::Listing::Refuse);
        if (const std::string refusal = assets::unlisted_refusal(db); !refusal.empty()) { progress.print("%s\n", refusal.c_str()); return 1; }
        db.scan();
        const jobs::ScopedStart pool;
        WorldHlodBake bake;
        const auto start = std::chrono::steady_clock::now();
        const bool ok = bake_world_hlod(db, project, scene_name, settings, bake, error);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (!ok) progress.print("%s\n", error.c_str());
        for (std::size_t i = 0; i < bake.issues.size() && i < 20; ++i) progress.print("  %s\n", bake.issues[i].c_str());
        if (ok) progress.print("world %s: %u chunks, %u cells of %.0f m (%u baked, %u kept, %u removed), %u indexes written, %u static parts of %u sources, %u left as sources, %llu proxy triangles from %llu, %.1f MiB; read %.1f ms, sampled %.1f ms, baked %.1f ms, written %.1f ms, %.1f s in all\n",
                            scene_name.c_str(), bake.chunks, bake.cells, static_cast<double>(bake.settings.cell_size), bake.cells_baked, bake.cells - bake.cells_baked, bake.removed, bake.chunks_written, bake.static_parts, bake.sources, bake.kept_sources,
                            static_cast<unsigned long long>(bake.triangles), static_cast<unsigned long long>(bake.source_triangles), static_cast<double>(bake.bytes) / 1048576.0, bake.read_ms, bake.sample_ms, bake.bake_ms, bake.write_ms, seconds);
        if (!report.empty()) {
            using core::json::Value;
            const auto u = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
            core::json::Object o{{"ok", Value(ok)}, {"world", Value(scene_name)}, {"folder", Value(bake.folder)}, {"cell_size", Value(static_cast<double>(bake.settings.cell_size))}, {"triangle_budget", u(bake.settings.triangle_budget)},
                                 {"chunks", u(bake.chunks)}, {"chunks_written", u(bake.chunks_written)}, {"cells", u(bake.cells)}, {"cells_baked", u(bake.cells_baked)}, {"removed", u(bake.removed)},
                                 {"static_parts", u(bake.static_parts)}, {"sources", u(bake.sources)}, {"kept_sources", u(bake.kept_sources)}, {"triangles", u(bake.triangles)}, {"source_triangles", u(bake.source_triangles)},
                                 {"bytes", u(bake.bytes)}, {"read_ms", Value(bake.read_ms)}, {"sample_ms", Value(bake.sample_ms)}, {"bake_ms", Value(bake.bake_ms)}, {"write_ms", Value(bake.write_ms)}, {"seconds", Value(seconds)}};
            if (!ok) o.emplace_back("error", Value(error));
            if (!platform::write_text(report, core::json::write(Value(std::move(o))) + "\n")) { progress.print("cannot write %s\n", report.c_str()); return 1; }
        }
        return ok ? 0 : 1;
    }
    scene::Document doc;
    std::vector<scene::Issue> issues;
    if (!project.load_document(scene_name, doc, issues, error)) { progress.print("cannot load scene %s: %s\n", scene_name.c_str(), error.c_str()); return 1; }
    scene::PrefabCache loaded;
    const scene::PrefabLoader loader = scene::project_prefab_loader(project, loaded);
    scene::Document expanded;
    (void)scene::expand_prefabs(doc, loader, expanded, issues, loaded);
    assets::Database db(project.resolved_root());
    if (!db.open()) { progress.print("the project's asset database did not open\n"); return 1; }
    db.set_listing(assets::Listing::Refuse);
    if (const std::string refusal = assets::unlisted_refusal(db); !refusal.empty()) { progress.print("%s\n", refusal.c_str()); return 1; }
    db.scan();
    const jobs::ScopedStart pool;
    ProjectHlodBake bake;
    const bool ok = bake_scene_hlod(db, expanded, folder, settings, bake, error, project.resolved_root().get());
    if (!ok) progress.print("%s\n", error.c_str());
    std::uint32_t baked = 0;
    std::uint64_t tris = 0, source = 0;
    for (const ProjectHlodCell& c : bake.cells) {
        if (c.baked) ++baked;
        tris += c.triangles; source += c.source_triangles;
        progress.print("cell (%d, %d): %u members, %u triangles from %llu, error %.3f m, %s\n", static_cast<int>(c.x), static_cast<int>(c.z), c.members, c.triangles, static_cast<unsigned long long>(c.source_triangles), static_cast<double>(c.max_error), c.baked ? "baked" : "kept");
    }
    for (const std::string& i : bake.issues) progress.print("  %s\n", i.c_str());
    if (ok) progress.print("%zu cells (%u baked, %zu kept, %u removed) of %.0f m, %u static parts of %u sources, %u static parts left as sources, %llu proxy triangles from %llu; read %.1f ms, baked %.1f ms\n", bake.cells.size(), baked, bake.cells.size() - baked, bake.removed,
                        static_cast<double>(bake.settings.cell_size), bake.static_parts, bake.sources, bake.kept_sources, static_cast<unsigned long long>(tris), static_cast<unsigned long long>(source), bake.read_ms, bake.bake_ms);
    if (!report.empty()) {
        core::json::Value j = bake_json(bake);
        (void)j.set("ok", core::json::Value(ok));
        if (!ok) (void)j.set("error", core::json::Value(error));
        if (!platform::write_text(report, core::json::write(j) + "\n")) { progress.print("cannot write %s\n", report.c_str()); return 1; }
    }
    return ok ? 0 : 1;
}

int cmd_hlod(std::span<const std::string_view> args) {
    core::Progress progress(core::Progress::progress_requested(args));
    const core::WorkRecords records(progress);
    const int code = cmd_hlod_run(args, progress);
    if (!progress.on() || code == 2) return code;  // a usage error begins no record
    return code == 0 ? progress.succeed(core::json::Value(core::json::Object{{"text", core::json::Value(progress.last_line())}})) : progress.refuse(progress.last_line(), code);
}

}  // namespace

}  // namespace jage::renderer

JAGE_COMMAND("hlod", "renderer", "bake (incremental by each cell's input digest) and read the far-field proxies of a scene's static renderers or of each chunk of a world", "bake|info <project> <scene|world> [--profile <name>] [--report <file>] [--progress]", &jage::renderer::cmd_hlod, None,
             {.values = "profile", .paths = "report", .flags = "progress"});
