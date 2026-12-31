#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/scene/project.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/far_terrain.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/package.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// A world's packages for a run on the project folder (manual 41, "Packages of a project run"): what `jage build` ships, written
// under the project's cache, each chunk baked again only when its directory, the prefabs or the bake context changed.
namespace jage::streaming {

// The client packages a pack left to bake beside the frames (pack_world with `later`): background jobs make them, the nearest to
// look_from's place first, and one a reader asks for at once. It holds the pack's lock until the keys and the index are written.
class PendingBakes {
public:
    struct Impl;
    explicit PendingBakes(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
    ~PendingBakes();  // stops
    PendingBakes(const PendingBakes&) = delete;
    PendingBakes& operator=(const PendingBakes&) = delete;
    void start();                                       // once
    void stop() noexcept;                               // no further chunk begins; what is made is kept for the next pack
    void look_from(double x, double z) noexcept;        // any thread
    // Any thread: true when the unit's package is on the disk, baked here where no job has it; true at once for one the pack did not leave.
    [[nodiscard]] bool ensure(std::uint32_t unit, std::string& error);
    [[nodiscard]] std::uint32_t left() const noexcept;  // still to bake
    [[nodiscard]] std::vector<std::uint32_t> made() const;  // the units, in the order their bakes ended
    [[nodiscard]] std::vector<LeftOut> take_left_out();     // what the bakes since the last call left out, reported already
    [[nodiscard]] bool closed() const;                  // no job of it runs or will: never started, or the keys are written
    void wait();                                        // until then, once started; for a caller without frames

private:
    std::shared_ptr<Impl> impl_;
};

struct PackResult {
    std::uint32_t chunks = 0, baked = 0, reused = 0;  // baked: with `later`, what `pending` bakes
    std::uint64_t bytes = 0;     // every package's bytes
    std::string index;           // path of the version 5 index naming the packages and materials
    double seconds = 0;
    std::string times;           // the same with its parts of 10 ms and more, for a log line
    // a client pack's proxy packages, from the world's far-field bake: packed, reused, and chunks without a bake or baked from other files
    std::uint32_t proxies = 0, proxies_packed = 0, proxies_reused = 0, proxies_absent = 0, proxies_stale = 0;
    std::uint64_t proxy_bytes = 0;
    std::vector<std::string> stale;  // the chunks whose far-field bake is older than their files
    FarTerrainResult far;            // a client pack's terrain.jagefar
    std::vector<LeftOut> left_out;   // what did not bake and the validator's errors about single objects, reported by the pack
    std::vector<std::string> outside;  // a line for each graph chunk or layer of one whose objects stand outside its box; a client pack warns of them
    WorldNames names;                // of the world as packed
    std::vector<std::vector<std::uint64_t>> collider_meshes;  // per unit, the mesh assets its colliders name
    std::vector<core::Sha256> mesh_digests;                   // and what they held, by collider_mesh_digests
    bool busy = false;               // refused: another process packs the world
    std::shared_ptr<PendingBakes> pending;  // with `later`, when a chunk has to bake: `index` is written behind the last one
    std::vector<std::uint8_t> index_bytes;  // the index until then, its lengths of what is not baked guessed
    std::string newer;               // `leave_out_newer`: what the packages lack because a newer engine wrote it, empty for a whole world
};

// Adds the validator's errors about single objects to `left_out`, except of objects it names already.
void add_object_issues(std::string_view world, const BuildResult& built, std::vector<LeftOut>& left_out);

// <cache>/streaming/<world>/<target>.jageworld, checked by the cache root; the string forms are empty on a refusal
[[nodiscard]] bool packed_index_path(const scene::Project& project, std::string_view world, PackageTarget target, std::string& path, std::string& error);
[[nodiscard]] std::string packed_index_path(const scene::Project& project, std::string_view world, PackageTarget target);
// <cache>/streaming/<world>/<target>/<chunk>.jagechunk
[[nodiscard]] bool packed_package_path(const scene::Project& project, std::string_view world, PackageTarget target, std::string_view chunk, std::string& path, std::string& error);
[[nodiscard]] std::string packed_package_path(const scene::Project& project, std::string_view world, PackageTarget target, std::string_view chunk);
// terrain.jagefar beside an index: `<index dir>/terrain.jagefar`, for a project run's packed index and a built game's alike.
[[nodiscard]] std::string far_terrain_path(std::string_view index_path);
// <cache>/streaming/<world>/terrain.jagefar, beside the client index of a project run
[[nodiscard]] bool far_terrain_path(const scene::Project& project, std::string_view world, std::string& path, std::string& error);
[[nodiscard]] std::string far_terrain_path(const scene::Project& project, std::string_view world);
// Indexes the world, bakes the packages of `target` and writes them with their index; a client pack adds the proxy packages of the
// chunks `jage hlod bake` baked and writes the world's far terrain when it changed. False when the world does not validate or a chunk does not bake. `workers` 0: every CPU the process may use.
[[nodiscard]] bool pack_world(const scene::Project& project, std::string_view world, PackageTarget target, unsigned workers, PackResult& out, std::string& error,
                              double wait_seconds = 600,  // for another process's pack of the world, then refused with `busy`; an editor waits 0. The bakes `pending`
                                                          // of this process runs are waited for without limit by a thread outside the job pool
                              const std::atomic<bool>* stop = nullptr,  // once true: no wait for another pack, no further directory read nor chunk baked, and false with "stopped"
                              bool later = false,  // a client pack while the job pool runs: it bakes no chunk, `pending` does
                              bool leave_out_newer = false);  // the editor, which shows such a world read only: chunks of a newer engine are left out instead of refusing the pack
// Whether another process packs the world now.
[[nodiscard]] bool pack_running(const scene::Project& project, std::string_view world);

// The world grid an index names, as every bake keys and places its chunks with.
[[nodiscard]] scene::WorldGrid index_grid(const WorldIndex& index);
// A unit's slot as every bake makes it (pack, jage build, jage streaming package, the soak): a grid chunk's own unit copies its apron
// under the world's terrain block. `grid` and `built` outlive the slot.
[[nodiscard]] ChunkSlot unit_slot(const WorldIndex& index, std::uint32_t unit, const scene::WorldGrid& grid, const BuildResult& built) noexcept;
// Fills `built.mesh_digests` and `built.csg_mesh_digests` through the registered digester, before the first unit_package_key: a collider's
// saved shape holds its mesh, and the section baker's tiles hold a CsgBody's.
void digest_collider_meshes(const scene::Project& project, BuildResult& built);
// What each unit's collider meshes hold now, one digest a unit, zero without any or without a digester: another digest, and its colliders bake again.
[[nodiscard]] std::vector<core::Sha256> collider_mesh_digests(const scene::Project& project, std::span<const std::vector<std::uint64_t>> units);
// A unit's derivation key under `context`: its directory's digest, the prefabs and physics materials it uses and what its colliders' meshes hold; a grid chunk's own unit with terrain adds the terrain block and its apron's
// digest, a client package the paint and holes digests of the 3 x 3 chunks, a server package with `world` the section baker's key (manual 41).
[[nodiscard]] core::Sha256 unit_package_key(const core::Sha256& context, const WorldIndex& index, std::uint32_t unit, const BuildResult& built, PackageTarget target, const BakeWorld* world = nullptr);

// Another unit as a section baker reads it: its expanded document and its server package without section 7, decoded.
struct BakeUnit {
    std::uint32_t unit = 0;
    scene::Document expanded;
    std::vector<std::uint8_t> package;
    ServerPackage view;
};

// The world a section baker sees while one of its units bakes (manual 41, "Section bakers"): the project, the world document, the
// index, the build result with the unit folders and digests, and every other unit, made once per bake run under a lock.
class BakeWorld {
public:
    BakeWorld(const scene::Project& project, std::string_view world, const WorldIndex& index, const BuildResult& built);
    ~BakeWorld();
    BakeWorld(const BakeWorld&) = delete;
    BakeWorld& operator=(const BakeWorld&) = delete;
    [[nodiscard]] const scene::Project& project() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::string_view world() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const WorldIndex& index() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const BuildResult& built() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const scene::WorldGrid& grid() const noexcept JAGE_LIFETIMEBOUND;
    // The world document as loaded (its singletons, the always-loaded set) and its digest; null when it does not load.
    [[nodiscard]] const scene::Document* world_document() const JAGE_LIFETIMEBOUND;
    // The same with its prefabs expanded, made once; of a set that holds CSG the meshes are bound (set_bake_mesh_binder).
    [[nodiscard]] const scene::Document* always_loaded() const JAGE_LIFETIMEBOUND;
    [[nodiscard]] core::Sha256 world_digest() const;
    // A unit's expanded document and decoded package, on any thread; null with the reason when it is absent or does not bake.
    [[nodiscard]] const BakeUnit* unit(std::uint32_t k, std::string& error) const JAGE_LIFETIMEBOUND;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// What a library adds to every server package: a key mixed into the unit's derivation key and section 7's bytes. One baker per process,
// registered at static initialisation by a library that reads projects (jage_navigation_assets); none: no section 7.
struct SectionBaker {
    core::Sha256 (*key)(const BakeWorld& world, std::uint32_t unit) = nullptr;
    bool (*bake)(const BakeWorld& world, std::uint32_t unit, std::vector<std::uint8_t>& section, std::string& error) = nullptr;  // true with a reason in `error`: the section has gaps
};
void set_section_baker(SectionBaker baker) noexcept;
[[nodiscard]] SectionBaker section_baker() noexcept;
// Section 9 of the index from the server packages' section 7 heads, by profile (a package that does not decode adds nothing); false
// with the reason when two packages name two settings.
[[nodiscard]] bool navigation_summary(std::span<const std::vector<std::uint8_t>> packages, std::vector<NavigationEntry>& out, std::string& error);
[[nodiscard]] bool add_navigation_summary(std::span<const std::uint8_t> package, std::vector<NavigationEntry>& out, std::string& error);

}  // namespace jage::streaming

JAGE_FP_STRICT_END
