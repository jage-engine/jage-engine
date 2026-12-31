#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/streaming/package.hpp"

// A package's baked rows into the live world, its references into the always-loaded set resolved (server and client packages).
namespace jage::streaming::detail {

// `names_taken`: ecs::read_baked_names took the entities' names when the package was decoded.
[[nodiscard]] bool commit_baked_rows(ecs::World& world, std::span<const std::uint8_t> entities, bool names_taken, std::span<const StableEntry> stable, std::span<const std::uint32_t> referrers,
                                     std::uint32_t externals, std::uint32_t row_count, std::vector<ecs::Entity>& rows, std::string& error);

// Binds the meshes the document's colliders name; one whose mesh does not read, or gives a moving body or a trigger no shape, is an entry and leaves the document.
void bind_colliders(const scene::Project& project, scene::Document& doc, std::string_view chunk_dir, std::vector<LeftOut>& left_out);
// Puts the first entries before the others, one per object and part.
void join_left_out(std::vector<LeftOut> first, std::vector<LeftOut>& out);
// Removes from an expanded document what neither bake takes: components that do not read, references to nothing, objects without a placement.
void leave_out_broken(scene::Document& doc, std::string_view chunk_dir, std::vector<LeftOut>& left_out);
// The prefab expansion's issues as entries; an instance without its prefab stays as an empty object.
void leave_out_prefabs(std::string_view chunk_dir, std::span<const scene::Issue> issues, std::vector<LeftOut>& left_out);
// Reads a chunk and bakes its server package, once more without what does not read; `kept` gets the document the package holds.
[[nodiscard]] bool bake_read_chunk(const scene::Project& project, std::string_view chunk_dir, const ChunkSlot& slot, std::span<const std::uint8_t> navigation, std::vector<std::uint8_t>& out,
                                   PackageStats& stats, std::vector<scene::Issue>& issues, scene::Document* kept = nullptr);
// A Collider the server bakes into a static block: a static shape, no trigger (both packages' bakers ask this).
[[nodiscard]] bool static_collider(const core::json::Value& collider, bool& is_static, std::string& error);

}  // namespace jage::streaming::detail
