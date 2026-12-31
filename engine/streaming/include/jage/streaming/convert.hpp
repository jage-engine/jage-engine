#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/geo.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/index.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Convert to World (manual 41, "Converting scenes into a world"): one scene split by position, or a set of per-cell scenes merged,
// into a world document with chunk directories, layers and terrain tiles.
namespace jage::streaming {

// The steps of moving a converted world into place (manual 41, "The swap and its recovery"); Staged: index and round trip passed.
enum class ConvertStep : std::uint8_t { Written, Staged, OldMoved, NewMoved, Registered, OldRemoved };
// Crash: the run stops after the step as a killed process would; Fail: the step's operation fails.
enum class ConvertFault : std::uint8_t { None, Crash, Fail };

struct ConvertOptions {
    std::vector<std::string> scenes;                               // the first layer's sources: registered scene names, `*` matches any run
    std::vector<std::pair<std::string, std::string>> layer_scenes; // (layer, pattern): sources of a further layer, in order of first naming
    std::string world;                                             // the world written under scenes/<world> and registered in project.json
    std::string base_layer = "base";
    double cell = 512;
    bool grid_set = false;                                         // origin and count given; otherwise the cells around every placed root and terrain sample
    double origin_x = 0, origin_z = 0;
    std::uint32_t count_x = 0, count_z = 0;
    std::string key = "{x:03}_{z:03}";
    unsigned workers = 0;                                          // writer threads; 0: every CPU the process may use
    bool replace = false;                                          // an existing world of that name is replaced at the swap
    bool fill_set = false;                                         // terrain samples no source covers get `fill`; otherwise they refuse the conversion
    double fill = 0;
    bool grid_heights_set = false;                                 // the world's u16 height grid; otherwise from the lowest and highest height
    double base = 0, quantum = 0;
    bool verify = false;                                           // instantiate the sources and the converted world, compare their content hashes
    std::function<ConvertFault(ConvertStep)> fault;                // tests: a crash or a failure at a step of the swap
};

// Where a root of a source went and why.
enum class Placement : std::uint8_t { Position = 0, Outlier = 1, NoTransform = 2, NotFinite = 3, Referenced = 4, Origin = 5 };
[[nodiscard]] const char* placement_name(Placement p) noexcept;

struct ConvertMove {
    std::uint64_t stable = 0;
    std::string name, scene, unit;  // unit: "<key>", "<key>@<layer>", or empty for the always-loaded set
    Placement placement = Placement::Position;
    double x = 0, z = 0;            // the root's world position (NaN when it has none)
    std::uint32_t entities = 0;     // the root and its subtree
};

struct ConvertResult {
    std::vector<std::string> sources;          // as read, layer by layer
    std::vector<ConvertMove> moves;            // one per root, in the order written
    std::vector<std::string> warnings;         // source issues, outliers, roots that could not be placed, conflicting singletons
    scene::WorldGrid grid;
    std::vector<std::string> layers;
    std::uint64_t entities = 0, roots = 0, always_loaded = 0, outliers = 0, unplaced = 0, referenced = 0;
    std::uint32_t units = 0;                   // chunk and layer directories written
    std::uint32_t tiles = 0, tiles_kept = 0;   // terrain tiles written; of them, a source tile copied with its head
    std::uint64_t filled = 0;                  // terrain samples given the fill height
    std::uint64_t bytes = 0, files = 0;        // the world directory as written
    double load_seconds = 0, place_seconds = 0, write_seconds = 0, seconds = 0;  // writing includes cutting the tiles
    BuildResult index;                         // the index built over the new world (its issues are the validator's)
    bool verified = false;                     // verify ran; `source_hash` and `world_hash` hold the two content hashes
    core::Sha256 source_hash, world_hash;
    std::uint64_t source_entities = 0, world_entities = 0;
    std::uint64_t terrain_checked = 0, terrain_wrong = 0;  // tile samples and quads compared with the sources; of them, different
    double verify_seconds = 0;
};

// Stages, indexes and verifies the world, then swaps it in; false with `error` on any failure, after the swap too (manual 41).
[[nodiscard]] bool convert_to_world(scene::Project& project, const ConvertOptions& options, ConvertResult& out, std::string& error);

// Repairs what an interrupted conversion of `world` left (manual 41, "The swap and its recovery"); `notes`: what it repaired.
// cache/streaming/<world>/convert.lock: held by a conversion of the world and by the editor's save of it.
[[nodiscard]] bool world_lock_path(const scene::Project& project, std::string_view world, std::string& path, std::string& error);
[[nodiscard]] std::string world_lock_path(const scene::Project& project, std::string_view world);  // empty on a refusal
[[nodiscard]] bool recover_world_swap(scene::Project& project, std::string_view world, std::vector<std::string>& notes, std::string& error);

// SHA-256 over every entity with a stable id, by stable id: enabled, then every schema component but SceneOwner as JSON with
// references as the target's stable id. Equal for a scene and the world converted from it, both instantiated whole.
[[nodiscard]] core::Sha256 stable_content_hash(ecs::World& world);

// The ownership rule of the conversion and of the editor's re-home (manual 41, "Converting scenes into a world").

// The prefab documents of a project, each loaded once; safe to share between threads.
class PrefabSource {
public:
    explicit PrefabSource(const scene::Project& project, scene::PrefabLoader live = {}) : project_(&project), live_(std::move(live)) {}
    [[nodiscard]] const scene::Document* get(std::string_view path);  // null when it leaves the project or does not load
    [[nodiscard]] const scene::PrefabCache& cache() const noexcept JAGE_LIFETIMEBOUND { return cache_; }
private:
    const scene::Project* project_;
    scene::PrefabLoader live_;
    scene::PrefabCache cache_;
};

// The level frame positions on the Earth (WorldPosition) are placed in: the world's WorldOrigin as written, or Flat world coordinates.
struct EarthFrame {
    bool set = false;
    bool flat = false;
    core::geo::LocalFrame frame;
};
// The first WorldOrigin among the document's entities in id order, a prefab's included; false when it holds none.
[[nodiscard]] bool earth_frame_of(PrefabSource& prefabs, const scene::Document& doc, EarthFrame& out);

// A component as an entity expands: its own, else its prefab's first root's (nested prefabs too), with the instance's overrides of it.
[[nodiscard]] bool merged_component(PrefabSource& prefabs, const scene::Entity& e, std::string_view type, core::json::Value& out);

// Unframed: a WorldPosition and no WorldOrigin to place it in.
enum class RootPosition : std::uint8_t { None, Finite, NotFinite, Unframed };
// A root's world x and z: its WorldPosition in the Earth frame (as the floating origin writes its Transform), else its Transform.
[[nodiscard]] RootPosition root_position(PrefabSource& prefabs, const scene::Entity& root, const EarthFrame& earth, double& x, double& z);

[[nodiscard]] GridLookup grid_lookup(const scene::WorldGrid& grid) noexcept;
// The cell owning a position: its cell, or outside the grid the nearest one (`outlier`); kNoChunk for a non-finite position.
[[nodiscard]] std::uint32_t owning_cell(const GridLookup& grid, double x, double z, bool& outlier) noexcept;

// Calls `fn` on every non-empty EntityRef text of a component value, nested structs, arrays and buffers included.
void each_ref(const schema::Type& type, core::json::Value& value, const std::function<void(core::json::Value&)>& fn);
// The same for the value of a prefab override, whose path names an EntityRef field or a struct holding some.
void each_override_ref(scene::Override& override_, const std::function<void(core::json::Value&)>& fn);

}  // namespace jage::streaming

JAGE_FP_STRICT_END
