#include "jage/assets/level_meshes.hpp"

#include <algorithm>
#include <string_view>

namespace jage::assets {
namespace {
constexpr std::string_view kMesh = "mesh:";
constexpr std::size_t kEnding = 5;  // _LOD and one digit

// The level a name ends in, -1 without an ending; `name` is what stands before it.
int level_in(std::string_view full, std::string_view& name) noexcept {
    if (full.size() <= kEnding) return -1;
    const std::string_view end = full.substr(full.size() - kEnding);
    const auto same = [](char c, char want) { return (c | 0x20) == want; };
    if (end[0] != '_' || !same(end[1], 'l') || !same(end[2], 'o') || !same(end[3], 'd') || end[4] < '0' || end[4] > '9') return -1;
    name = full.substr(0, full.size() - kEnding);
    return end[4] - '0';
}

AssetId mesh_at(const AssetRecord& model, std::string_view name, int level) {
    for (const SubAsset& s : model.subassets) {
        std::string_view stem;
        if (s.name.starts_with(kMesh) && level_in(std::string_view(s.name).substr(kMesh.size()), stem) == level && stem == name) return s.id;
    }
    return {};
}
AssetId first_mesh(const AssetRecord& model) {
    for (const SubAsset& s : model.subassets) if (s.name.starts_with(kMesh)) return s.id;
    return {};
}
}  // namespace

std::vector<LevelMeshes> level_meshes(const AssetRecord& model) {
    std::vector<LevelMeshes> out;
    for (const SubAsset& s : model.subassets) {
        std::string_view name;
        if (!s.name.starts_with(kMesh) || level_in(std::string_view(s.name).substr(kMesh.size()), name) != 0) continue;
        LevelMeshes set{std::string(name), {s.id}};
        for (int l = 1; l <= 9; ++l) {
            const AssetId next = mesh_at(model, name, l);
            if (next.value == 0) break;
            set.meshes.push_back(next);
        }
        if (set.meshes.size() > 1) out.push_back(std::move(set));
    }
    return out;
}

LevelMeshes level_meshes_of(const Database& db, AssetId mesh) {
    std::shared_ptr<const AssetRecord> model = db.find_subasset_owner(mesh);
    if (model == nullptr) model = db.find(mesh);
    if (model == nullptr) return {};
    auto sets = level_meshes(*model);
    if (mesh == model->id && sets.size() > 1) return {};
    for (LevelMeshes& set : sets)
        if (mesh == model->id || std::find(set.meshes.begin(), set.meshes.end(), mesh) != set.meshes.end()) return std::move(set);
    const std::size_t dot = model->path.rfind('.');
    const std::string_view path = std::string_view(model->path).substr(0, dot), extension = dot == std::string::npos ? std::string_view{} : std::string_view(model->path).substr(dot);
    std::string_view stem;
    if (level_in(path, stem) < 0) return {};
    LevelMeshes set;
    set.name = std::string(stem.substr(stem.rfind('/') + 1));
    const std::string ending(path.substr(stem.size(), kEnding - 1));
    for (int l = 0; l <= 9; ++l) {
        const std::shared_ptr<const AssetRecord> file = db.find_path(std::string(stem) + ending + std::to_string(l) + std::string(extension));
        const AssetId first = file != nullptr ? first_mesh(*file) : AssetId{};
        if (first.value == 0) break;
        set.meshes.push_back(first);
    }
    if (mesh != model->id && std::find(set.meshes.begin(), set.meshes.end(), mesh) == set.meshes.end()) return {};
    return set.meshes.size() > 1 ? set : LevelMeshes{};
}

std::uint64_t mesh_triangles(const Database& db, AssetId mesh) {
    std::shared_ptr<const AssetRecord> model;
    if (!db.try_published(mesh, model) || !model) return 0;
    const auto* report = model->metadata.find("report");
    const auto* meshes = report ? report->find("meshes") : nullptr;
    if (!meshes || meshes->type() != core::json::Type::Array) return 0;
    if (mesh == model->id) mesh = first_mesh(*model);
    for (const SubAsset& part : model->subassets) {
        if (part.id != mesh || !part.name.starts_with(kMesh)) continue;
        const auto name = std::string_view(part.name).substr(kMesh.size());
        for (const auto& entry : meshes->as_array()) {
            const auto* label = entry.find("name");
            const auto* count = entry.find("triangles");
            if (label && label->as_string() == name && count && count->as_int() > 0) return static_cast<std::uint64_t>(count->as_int());
        }
    }
    return 0;
}

std::string level_meshes_text(const AssetRecord& model) {
    std::string out;
    for (const LevelMeshes& set : level_meshes(model)) out += (out.empty() ? "" : ", ") + set.name + "_LOD0 to " + set.name + "_LOD" + std::to_string(set.meshes.size() - 1);
    return out;
}

}  // namespace jage::assets
