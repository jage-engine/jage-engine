// Project tilesets (*.tileset.json) from assets.manifest.json, mirroring project_materials.cpp.
#include "jage/physics/project_tilesets.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"

namespace jage::physics {
namespace {

constexpr std::string_view kEnding = ".tileset.json";

bool read_tileset_file(const std::string& assets_dir, const assets::ManifestEntry& e, ProjectTileSet& out) {
    JAGE_PROFILE_ZONE("read-tileset", "physics");
    out.id = e.id.value;
    out.path = e.path;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(assets_dir + "/" + e.path, bytes)) { out.error = "cannot read assets/" + e.path; return false; }
    auto parsed = std::make_shared<TileSetData>();
    std::string error;
    if (!parse_tileset(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), *parsed, error)) {
        out.error = "assets/" + e.path + ": " + error;
        return false;
    }
    out.data = std::move(parsed);
    return true;
}

bool paths(const scene::Project& project, std::string& manifest, std::string& assets_dir) {
    std::string error;
    return project.below(project.folder(), "assets.manifest.json", manifest, error) &&
           project.below(project.folder(), "assets", assets_dir, error);
}

std::vector<assets::ManifestEntry> tileset_entries(const std::string& manifest_path) {
    assets::Manifest manifest;
    if (!manifest.load(manifest_path)) return {};
    std::vector<assets::ManifestEntry> out;
    for (const assets::ManifestEntry& e : manifest.entries()) if (e.path.ends_with(kEnding)) out.push_back(e);
    return out;
}

}  // namespace

std::vector<ProjectTileSet> project_tilesets(const scene::Project& project) {
    std::vector<ProjectTileSet> out;
    std::string manifest_path, assets_dir;
    if (!paths(project, manifest_path, assets_dir)) return out;
    for (const assets::ManifestEntry& e : tileset_entries(manifest_path)) {
        ProjectTileSet ts;
        (void)read_tileset_file(assets_dir, e, ts);
        out.push_back(std::move(ts));
    }
    std::sort(out.begin(), out.end(), [](const ProjectTileSet& a, const ProjectTileSet& b) { return a.path < b.path; });
    return out;
}

std::size_t bind_project_tilesets(const scene::Project& project, std::vector<std::string>& problems) {
    std::size_t bound = 0;
    for (const ProjectTileSet& ts : project_tilesets(project)) {
        if (!ts.error.empty() || !ts.data) { problems.push_back(ts.error); continue; }
        bind_tileset(ts.id, ts.data);
        ++bound;
    }
    return bound;
}

std::function<bool(std::uint64_t)> project_tileset_binder(const scene::Project& project) {
    std::string manifest_path, assets_dir;
    if (!paths(project, manifest_path, assets_dir)) return {};
    return [manifest_path, assets_dir](std::uint64_t id) {
        const std::vector<assets::ManifestEntry> entries = tileset_entries(manifest_path);
        const auto e = std::find_if(entries.begin(), entries.end(), [id](const assets::ManifestEntry& entry) { return entry.id.value == id; });
        ProjectTileSet ts;
        if (e == entries.end() || !read_tileset_file(assets_dir, *e, ts) || !ts.data) return false;
        bind_tileset(ts.id, ts.data);
        return true;
    };
}

void use_project_tilesets(const scene::Project& project) {
    std::vector<std::string> problems;
    (void)bind_project_tilesets(project, problems);
    for (const std::string& problem : problems) core::emit(core::Severity::Error, "physics", problem);
    set_tileset_binder(project_tileset_binder(project));
}

namespace {
void load_tilesets(const scene::ProjectLoad& p, std::vector<std::string>&) {
    if (p.project != nullptr) use_project_tilesets(*p.project);
    else set_tileset_binder({});
}
JAGE_PROJECT_LOADER("physics.tilesets", std::span<const std::string_view>{}, scene::kAllHosts, "", &load_tilesets, nullptr);
}  // namespace

}  // namespace jage::physics
