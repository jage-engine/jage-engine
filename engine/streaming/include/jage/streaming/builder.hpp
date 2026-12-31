#pragma once
#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/streaming/paths.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::streaming {

struct BuildOptions {
    unsigned workers = 0;  // threads summarising chunks; 0: every CPU the process may use
    std::string state;     // the incremental state file (chunk digests and summaries); empty: none read or written
    std::string directory; // the world's directory, not yet registered (a conversion's staging); empty: the project's
    const std::atomic<bool>* stop = nullptr;  // once true the build ends before its next directory and answers false
};

// One finding of the build: an error refuses the world (jage streaming validate exits 1), a warning is reported only.
struct BuildIssue {
    std::string chunk;  // "<world>/<key>", or the world's name for its always-loaded set
    bool error = true;
    scene::Issue issue;
    bool names_nothing = false;  // a field names an object that was not found
    [[nodiscard]] std::string text() const;
};

// Which object is in which document of a world and which documents name it, for an editor that has most chunks closed.
struct WorldNames {
    struct At { std::uint64_t stable = 0; std::uint32_t document = 0; };
    std::vector<std::string> documents;  // the world, then "<world>/<folder>"
    std::vector<At> objects;             // by stable id, each object with its document
    std::vector<At> named;               // by stable id, each one a document names
    std::vector<std::string> gone;       // the documents with a name whose object is no more
    std::vector<std::string> partly;     // the documents with an object file that was not read or a component no code knows: `named` lacks what stands there
    bool whole = false;                  // every object of the world was read: only then is an id nobody holds gone
    std::vector<core::Sha256> stamps;    // by document: scene::directory_stamps of its folder as it was read; zero: read it again
    [[nodiscard]] static std::span<const At> of(const std::vector<At>& list, std::uint64_t stable) noexcept;
    // One document as it is now. `there`: its folder exists; `whole`: nothing of it was left out.
    struct Part {
        std::string document;
        core::Sha256 stamps;
        bool there = true, whole = true;
        std::vector<std::uint64_t> objects, named;
    };
    void take(std::vector<Part> parts);  // in place of what the lists have of these documents; `gone` stays what the pack found
};
[[nodiscard]] WorldNames::Part names_in(std::string document, const scene::Document& doc);
// The chunks of `world` whose folders are new, gone or have other stamps than `known`, read from their files. `cache_dir`: on the project's volume, for its clock.
[[nodiscard]] std::vector<WorldNames::Part> changed_names(const scene::Project& project, const std::string& world, const WorldNames& known, const std::string& cache_dir, const std::atomic<bool>& stop);

struct BuildResult {
    std::vector<std::uint8_t> bytes;   // world.jageworld
    std::vector<BuildIssue> issues;    // by chunk index, the always-loaded set first, then the reference checks
    std::vector<std::string> newer;    // the directories under chunks/ a newer engine wrote; one error issue names them all
    std::vector<core::Sha256> digests; // per unit (WorldIndex::unit_count): its directory's SHA-256, zero when the unit holds nothing
    std::vector<std::string> unit_dirs; // per unit: its directory's name under chunks/, empty when the unit holds nothing
    std::vector<std::vector<std::uint64_t>> meshes;  // per unit: baked collider meshes and water fields, ascending, with prefabs
    std::vector<core::Sha256> mesh_digests;          // per unit, by digest_collider_meshes: what the sources hold now, zero without any
    std::vector<std::uint8_t> enabled;               // per unit: 1 when an object of it or of its prefabs has an Enabled
    std::vector<std::uint8_t> flows;                 // per unit: 1 when a Water of it or of its prefabs names a flow field
    std::vector<std::uint8_t> csg;                   // per unit, then the always-loaded set: 1 when an object of it or of its prefabs has a CsgBody or a CsgCombine
    std::vector<std::vector<std::uint64_t>> csg_meshes;  // as `csg`: the meshes its CsgBodies start as, ascending; the always-loaded set's with its colliders'
    std::vector<core::Sha256> csg_mesh_digests;      // as `csg`, by digest_collider_meshes
    std::vector<core::Sha256> uses;                  // per unit: the prefabs it holds, nested ones included, and its colliders' physics materials; zero without any
    core::Sha256 world_uses;                         // the same of the always-loaded set
    core::Sha256 ground_materials;                   // the values of the terrain layers' physics materials, zero when no layer names one
    WorldNames names;
    std::uint32_t chunks = 0, parsed = 0, reused = 0, failed = 0, absent = 0, outliers = 0, far_reaching = 0, graph = 0, portals = 0, layer_units = 0;
    std::uint64_t entities = 0, shapes = 0;
    std::uint32_t hashed = 0;          // directories whose files were read for their digest: the others' settled stamps were as last time
    std::uint32_t tiles_read = 0;      // terrain tiles whose files were read; the others came from the state's .tiles beside it
    bool terrain_reused = false;       // the terrain report came from the state, its tiles' settled stamps as last time
    unsigned workers = 0;
    double seconds = 0;
    terrain::ValidateReport terrain;   // the border validator over the world's tiles; `terrain.terrain` false without a terrain block
    [[nodiscard]] std::size_t errors() const noexcept;
    // The errors no one object is at fault for: the world does not open with them, while an object's own leave only it or its part out.
    [[nodiscard]] std::size_t refusals() const noexcept;
};

// Indexes the world document `world` of the project: its grid, its always-loaded set, every directory under chunks/ and their portals.
// The bytes are a pure function of the files, whatever the worker count and the state; false only when the world itself does not load.
[[nodiscard]] bool build_world_index(const scene::Project& project, std::string_view world, const BuildOptions& options, BuildResult& out, std::string& error);

}  // namespace jage::streaming

JAGE_FP_STRICT_END
