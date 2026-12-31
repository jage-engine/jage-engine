#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/animation/skeleton.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/mat4.hpp"

namespace jage::editor {

class Session;

// One thumbnail-relevant asset record captured for worker-thread thumbnail rendering.
struct ThumbAssetEntry {
    assets::AssetId id;
    assets::Kind kind = assets::Kind::Other;
    bool is_material = false;
    bool imported = false;
    bool in_flight = false;
    bool import_settings_known = false;
    std::uint32_t importer_version = 0;
    std::uint32_t key_version = 0;
    std::string path;
    std::string intermediate_model;
    std::string import_settings;
    core::Sha256 content_hash;
    std::vector<std::string> dependencies;
    std::vector<std::pair<assets::AssetId, std::string>> subassets;
};

struct ThumbPathHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};

// Immutable snapshot of project assets needed by background thumbnail jobs with no Session pointers.
struct ThumbDbSnapshot {
    std::string project_root;
    std::string assets_dir;
    std::string thumbs_dir;
    std::shared_ptr<const platform::ResolvedRoot> resolved_root;
    std::uint64_t db_revision = 0;
    std::vector<ThumbAssetEntry> entries;
    std::unordered_map<std::string, std::size_t, ThumbPathHash, std::equal_to<>> by_path;
    std::unordered_map<std::uint64_t, std::size_t> by_id;
    std::unordered_map<std::uint64_t, std::pair<std::size_t, std::string>> subasset_owner;
    std::unordered_map<std::string, std::vector<std::size_t>, ThumbPathHash, std::equal_to<>> textures_by_name;
    std::unordered_map<std::string, core::Sha256, ThumbPathHash, std::equal_to<>> all_hashes;

    [[nodiscard]] const ThumbAssetEntry* find_path(std::string_view path) const noexcept;
    [[nodiscard]] const ThumbAssetEntry* find_id(assets::AssetId id) const noexcept;
    [[nodiscard]] const ThumbAssetEntry* find_texture_ref(std::string_view ref, std::string_view model_dir = {}) const noexcept;
};

struct ThumbRenderResult {
    core::Sha256 hash;
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> rgba;
    bool unchanged = false;
};

// Builds an immutable snapshot on the window thread once per database revision.
[[nodiscard]] std::shared_ptr<const ThumbDbSnapshot> build_thumb_db_snapshot(Session& s);

// Clears process-wide decoded thumbnail texture caches when switching or closing projects.
void clear_thumb_render_caches();

// Renders or loads from cache/thumbnails on any thread; returns true when unchanged or RGBA is filled.
[[nodiscard]] bool render_material_thumb(const ThumbDbSnapshot& snap, const ThumbAssetEntry& entry, std::uint32_t size,
                                         const core::Sha256* prev_hash, ThumbRenderResult& out);
[[nodiscard]] bool render_model_thumb(const ThumbDbSnapshot& snap, const ThumbAssetEntry& entry, std::uint32_t size,
                                      const core::Sha256* prev_hash, ThumbRenderResult& out);
[[nodiscard]] bool render_prefab_thumb(const ThumbDbSnapshot& snap, std::string_view prefab_path,
                                       const std::shared_ptr<const scene::Document>& dirty_raw,
                                       std::uint32_t size, const core::Sha256* prev_hash, ThumbRenderResult& out);

// A mesh of a posed figure as its renderer names it: the mesh or model with the materials in place of the model's own, and for a mesh
// without joints the bone that carries it.
struct FigureMesh {
    std::string mesh, material, bone;
    std::vector<std::string> materials;
    scene::Mat4 under{};
};
// Where a posed figure is seen from: around the middle of the picture, which shows `height` metres of it, the ground at `ground`.
struct FigureView {
    float yaw = 0.55f, pitch = 0.16f;
    float x = 0, y = 0.9f, z = 0, height = 1.8f, ground = 0;
};
// A figure that is drawn in any pose; loaded once and drawn one picture at a time, on any thread.
class PosedFigure {
public:
    struct Data;
    explicit PosedFigure(std::unique_ptr<Data> data);
    ~PosedFigure();
    // Null when nothing of `meshes` can be drawn; without any mesh the bones are drawn.
    [[nodiscard]] static std::shared_ptr<PosedFigure> load(const ThumbDbSnapshot& snap, std::span<const FigureMesh> meshes);
    // `bones` stand in the world, named by `names`, each with the index of its parent or -1.
    [[nodiscard]] bool draw(std::span<const std::string> names, std::span<const int> parents, std::span<const scene::Mat4> bones, const FigureView& view,
                            std::uint32_t size, std::vector<std::uint8_t>& rgba);
    // The skeleton of its first mesh with joints; empty without one.
    [[nodiscard]] const animation::Skeleton& skeleton() const noexcept JAGE_LIFETIMEBOUND;
private:
    std::unique_ptr<Data> data_;
};

}  // namespace jage::editor
