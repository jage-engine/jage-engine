// `jage nav bake`: a world's navigation tiles per unit at its NavSettings, timed, written as tile sets on request (manual 47).
#include <cstdio>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/navigation/bake_world.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/streaming/builder.hpp"

namespace jage::navigation {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
bool has_flag(std::span<const std::string_view> args, std::string_view name) {
    for (const std::string_view a : args) if (a == name) return true;
    return false;
}
Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

// a scene outside a world: the tiles a build ships beside it
int bake_scene_command(std::span<const std::string_view> args, const scene::Project& project, const std::string& name, bool json, const scene::FileStepSnapshot& file_step_snap) {
    const std::int64_t start = platform::monotonic_ns();
    scene::Document doc, expanded;
    std::vector<scene::Issue> issues;
    std::string error;
    if (!project.load_document(name, doc, issues, error)) { std::printf("scene %s: %s\n", name.c_str(), error.c_str()); return 1; }
    scene::PrefabCache prefabs;
    (void)scene::expand_prefabs(doc, scene::project_prefab_loader(project, prefabs), expanded, issues, prefabs);
    std::vector<std::uint8_t> bytes;
    std::vector<MissingTile> missing;
    bool present = false;
    if (!bake_scene_tiles(project, expanded, bytes, present, missing, error)) { std::printf("scene %s: %s\n", name.c_str(), error.c_str()); return 1; }
    if (!present) { std::printf("scene %s has no NavSettings singleton: it bakes no navigation\n", name.c_str()); return json ? 0 : 1; }
    TileSet set;
    if (!read_tile_set(bytes, set, error)) { std::printf("scene %s: %s\n", name.c_str(), error.c_str()); return 1; }
    std::uint64_t tiles = 0, polygons = 0;
    for (const TileSetProfile& p : set.profiles)
        for (const BakedTile& t : p.tiles) { ++tiles; polygons += t.polygons; }
    {
        std::vector<std::string> step_changed;
        if (!scene::end_project_read(file_step_snap, step_changed, error)) { std::printf("%s\n", error.c_str()); return 1; }
    }
    const std::string out_dir = option(args, "--out", "");
    const std::string file = platform::join(out_dir, name + ".jagenav");
    if (!out_dir.empty() && (!platform::create_directories(std::string(platform::parent_path(file))) || !platform::write_file(file, bytes))) { std::printf("cannot write %s\n", file.c_str()); return 1; }
    Array gaps;
    for (const MissingTile& m : missing) {
        if (!json) std::printf("missing %s%s\n", m.reason.c_str(), m.profile != 0 ? (" (profile " + std::to_string(m.profile) + ")").c_str() : "");
        gaps.emplace_back(Value(Object{{"x", Value(static_cast<std::int64_t>(m.tile.x))}, {"z", Value(static_cast<std::int64_t>(m.tile.z))}, {"profile", whole(m.profile)}, {"reason", Value(m.reason)}}));
    }
    const double seconds = static_cast<double>(platform::monotonic_ns() - start) / 1e9;
    if (json) std::printf("%s\n", core::json::write(Value(Object{{"scene", Value(name)}, {"tiles", whole(tiles)}, {"polygons", whole(polygons)}, {"bytes", whole(bytes.size())}, {"seconds", Value(seconds)}, {"missing", Value(std::move(gaps))}})).c_str());
    else std::printf("scene %s: %llu tiles, %llu polygons, %zu bytes, %.3f s\n", name.c_str(), static_cast<unsigned long long>(tiles), static_cast<unsigned long long>(polygons), bytes.size(), seconds);
    return missing.empty() ? 0 : 1;
}

int bake_command(std::span<const std::string_view> args) {
    if (args.size() < 2 || args[0].starts_with("--") || args[1].starts_with("--")) { std::printf("usage: jage nav bake <project> <world or scene> [--chunk name] [--profile n] [--out dir] [--json]\n"); return 2; }
    const bool json = has_flag(args, "--json");
    scene::Project project;
    scene::FileStepSnapshot file_step_snap;
    std::string error;
    if (!scene::begin_project_read(args[0], file_step_snap, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (!project.open(args[0], error)) { std::printf("%s\n", error.c_str()); return 1; }
    const std::string world(args[1]);
    if (const scene::DocumentEntry* d = project.document(world); d != nullptr && d->kind == "scene") return bake_scene_command(args, project, world, json, file_step_snap);
    streaming::BuildResult built;
    if (!streaming::build_world_index(project, world, streaming::BuildOptions{}, built, error)) { std::printf("%s is not a world of the project: %s\n", world.c_str(), error.c_str()); return 1; }
    streaming::WorldIndex index;
    if (!streaming::WorldIndex::parse(built.bytes, index, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const streaming::BakeWorld bake_world(project, world, index, built);
    const std::string only = option(args, "--chunk", ""), out_dir = option(args, "--out", "");
    const std::string profile_text = option(args, "--profile", "");
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> pending_outputs;
    Array units;
    std::uint64_t tiles = 0, polygons = 0, bytes = 0, missing_tiles = 0;
    bool present = false;
    const std::int64_t start = platform::monotonic_ns();
    for (std::uint32_t k = 0; k < index.chunk_count(); ++k) {
        if (!index.unit_present(k) || (!only.empty() && index.unit_name(k) != only)) continue;
        const std::int64_t t0 = platform::monotonic_ns();
        TileSet set;
        std::vector<MissingTile> missing;
        if (!bake_unit_tiles(bake_world, k, set, present, missing, error)) { std::printf("chunk %s: %s\n", index.unit_name(k).c_str(), error.c_str()); return 1; }
        if (!present) break;
        if (!profile_text.empty()) {
            const std::size_t p = static_cast<std::size_t>(std::strtoul(profile_text.c_str(), nullptr, 10));
            if (p >= set.profiles.size()) { std::printf("no profile %zu\n", p); return 2; }
            set.profiles = {set.profiles[p]};
        }
        const std::vector<std::uint8_t> written = write_tile_set(set);
        std::uint64_t unit_tiles = 0, unit_polys = 0;
        for (const TileSetProfile& p : set.profiles)
            for (const BakedTile& t : p.tiles) { ++unit_tiles; unit_polys += t.polygons; }
        Array gaps;
        for (const MissingTile& m : missing) {
            if (!json) std::printf("chunk %s: missing %s%s\n", index.unit_name(k).c_str(), m.reason.c_str(), m.profile != 0 ? (" (profile " + std::to_string(m.profile) + ")").c_str() : "");
            gaps.emplace_back(Value(Object{{"x", Value(static_cast<std::int64_t>(m.tile.x))}, {"z", Value(static_cast<std::int64_t>(m.tile.z))}, {"profile", whole(m.profile)}, {"reason", Value(m.reason)}}));
        }
        missing_tiles += missing.size();
        tiles += unit_tiles;
        polygons += unit_polys;
        bytes += written.size();
        if (!out_dir.empty()) pending_outputs.emplace_back(index.unit_name(k) + ".jagenav", written);
        units.emplace_back(Value(Object{{"chunk", Value(index.unit_name(k))}, {"tiles", whole(unit_tiles)}, {"polygons", whole(unit_polys)}, {"bytes", whole(written.size())},
                                        {"seconds", Value(static_cast<double>(platform::monotonic_ns() - t0) / 1e9)}, {"missing", Value(std::move(gaps))}}));
    }
    {
        std::vector<std::string> step_changed;
        if (!scene::end_project_read(file_step_snap, step_changed, error)) { std::printf("%s\n", error.c_str()); return 1; }
    }
    if (!out_dir.empty() && !pending_outputs.empty()) {
        if (!platform::create_directories(out_dir)) { std::printf("cannot create %s\n", out_dir.c_str()); return 1; }
        for (const auto& [fname, data] : pending_outputs) {
            if (!platform::write_file(platform::join(out_dir, fname), data)) { std::printf("cannot write into %s\n", out_dir.c_str()); return 1; }
        }
    }
    if (!present) { std::printf("world %s has no NavSettings singleton: it bakes no navigation\n", world.c_str()); return json ? 0 : 1; }
    const double seconds = static_cast<double>(platform::monotonic_ns() - start) / 1e9;
    if (json) std::printf("%s\n", core::json::write(Value(Object{{"world", Value(world)}, {"tiles", whole(tiles)}, {"polygons", whole(polygons)}, {"bytes", whole(bytes)}, {"seconds", Value(seconds)}, {"missing", whole(missing_tiles)}, {"units", Value(std::move(units))}})).c_str());
    else std::printf("world %s: %zu chunks, %llu tiles, %llu polygons, %llu bytes of section 7, %.3f s\n", world.c_str(), units.size(), static_cast<unsigned long long>(tiles), static_cast<unsigned long long>(polygons), static_cast<unsigned long long>(bytes), seconds);
    if (missing_tiles != 0 && !json) std::printf("%llu tiles could not be baked and are missing\n", static_cast<unsigned long long>(missing_tiles));
    return missing_tiles != 0 ? 1 : 0;
}

const schema::Registration g_bake_command{[] { set_bake_command(&bake_command); }};

}  // namespace
}  // namespace jage::navigation
