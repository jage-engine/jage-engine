#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/core/registry.hpp"
#include "jage/core/work.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/shaders/compiler.hpp"

// Everything a project or one of its worlds needs, derived into the project's cache before anything loads (manual 10, "Deriving ahead").
namespace jage::player {

enum class DeriveKind : std::uint8_t { World, Texture, TerrainSlice, Sprite, Mesh, Impostor, Clip, PoseDatabase, Audio, GlyphPages, Shader, Document, Count };
[[nodiscard]] std::string_view derive_kind_name(DeriveKind kind) noexcept;

// The stages a view compiles as it opens, beside those of its materials: a program's view registers its list, and opens with the same one.
struct DeriveViewShaders {
    std::string_view name;
    std::vector<shaders::CompileRequest> (*requests)(renderer::Renderer& renderer, rhi::Device& device);
};
extern core::Registry<DeriveViewShaders> derive_view_shaders;

// From the editor's background writer. The list belongs to this project, engine and graphics backend.
void store_play_pipelines(std::string_view project, rhi::Device& device, std::span<const std::uint8_t> list);
// The list stored for them; empty when there is none, when it is cut off or of another format, and when `device` takes no pipeline of it.
[[nodiscard]] std::vector<std::uint8_t> play_pipelines(std::string_view project, const rhi::Device& device);

struct DeriveCount { std::uint32_t derived = 0, present = 0, failed = 0; };
struct DeriveFailure { DeriveKind kind = DeriveKind::Document; std::string asset, reason; };

struct DeriveAheadDesc {
    std::string project;          // the project folder
    std::string world;            // empty: the whole project with every world
    std::string platform;         // an exporter's name; empty: this machine's
    bool shaders_only = false;    // the shader programs alone: nothing below the project is written, so an open editor keeps it
    unsigned threads = 0;         // at most so many at once; 0: the machine's
    core::Work* work = nullptr;   // told each item, asked for a cancel between items
};
struct DeriveAheadResult {
    std::array<DeriveCount, static_cast<std::size_t>(DeriveKind::Count)> counts{};
    std::vector<DeriveFailure> failures;  // by kind, then asset
    std::vector<DeriveFailure> notes;     // said, and nothing failed: a component type no loaded code declares
    bool cancelled = false;               // what was finished stays in the cache; the next run goes on from there
    bool store_failed = false;            // the shader store did not take every program: the same run again ends the same
    double seconds = 0;
    std::uint64_t cache_bytes = 0, cache_limit = 0, cache_used = 0;  // cache_used: what the project's last sessions use, this run with them
    std::string cache_over;  // when that is over the limit, what to write into project.json
    [[nodiscard]] DeriveCount total() const noexcept;
};
// False with `error` when nothing could start; an item that fails is in `failures` and the others go on.
[[nodiscard]] bool derive_ahead(const DeriveAheadDesc& desc, DeriveAheadResult& out, std::string& error);
[[nodiscard]] core::json::Value derive_ahead_json(const DeriveAheadDesc& desc, const DeriveAheadResult& result);

// What a project or a world needs, each thing once, found from its documents and the assets they name.
struct DeriveNeeds {
    struct ModelMeshes { std::string path; assets::AssetId model; bool first = false; std::vector<std::string> meshes; };  // first: the model id itself names its first mesh
    struct Motion { std::string path; std::uint64_t id = 0; };
    struct Scene { std::string name; scene::Document expanded; };
    std::vector<renderer::DerivedTexturePlan> textures;
    std::vector<renderer::TerrainSlicePlan> slices;
    std::vector<Motion> sprites;       // one id per page
    std::vector<ModelMeshes> meshes;
    std::vector<Motion> clips, poses;
    std::vector<std::string> audio, fonts;  // below assets/
    std::vector<Scene> impostors;      // the documents that hold an Impostor
    std::vector<DeriveFailure> failures;
};
struct DeriveNeedsDesc {
    const scene::Project* project = nullptr;
    assets::Database* db = nullptr;    // scanned
    std::string_view profile;          // the texture profile
    bool whole = true;                 // every asset and document; false: what `documents` reach, and every font
    std::vector<std::string> documents;
    core::Work* work = nullptr;
};
void list_derive_needs(const DeriveNeedsDesc& desc, DeriveNeeds& out);

}  // namespace jage::player
