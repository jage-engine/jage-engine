#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace jage::ecs { class World; }

// The users of the assets a release may free (manual 11, "Releasing assets"): what the renderer and physics release by.
namespace jage::scene {

class Document;

// Users of the candidate assets only, in a flat sorted list: a reference to any other id costs one comparison.
class AssetUsers {
public:
    AssetUsers() = default;
    explicit AssetUsers(std::vector<std::uint64_t> candidates);
    void add(std::uint64_t id) noexcept;
    void add(std::span<const std::uint64_t> ids) noexcept;
    [[nodiscard]] std::uint32_t users(std::uint64_t id) const noexcept;
    [[nodiscard]] bool used(std::uint64_t id) const noexcept { return users(id) != 0; }
    [[nodiscard]] std::span<const std::uint64_t> candidates() const noexcept { return ids_; }
    [[nodiscard]] bool candidate(std::uint64_t id) const noexcept;
    // An unused candidate: what a release may free. An id that is no candidate is never unused.
    [[nodiscard]] bool unused(std::uint64_t id) const noexcept { return candidate(id) && !used(id); }
    [[nodiscard]] bool empty() const noexcept { return ids_.empty(); }
    void clear_counts() noexcept;
    std::uint64_t rows = 0;  // entity rows the world walks visited
private:
    std::vector<std::uint64_t> ids_;
    std::vector<std::uint32_t> counts_;
};

// The id a loaded scene's own data (its far-field proxies) is counted by.
[[nodiscard]] std::uint64_t scene_asset_id(std::string_view scene_name) noexcept;

// Where a world walk over frames stands: whole chunks at a time, by identity, so a row a destroy moved is never skipped.
struct AssetWalk {
    std::uint32_t since = 0;              // the world tick it began at
    std::uint64_t structure = 0;          // World::structure when it began
    std::uint64_t layout = 0;             // the component types with asset references when it began
    std::size_t type = 0;                 // the component type it stands at
    std::vector<std::uint64_t> visited;   // the chunks of that type counted, by serial, sorted
    std::uint32_t calls = 0;
    bool done = false;
};

// One user per asset reference of every live entity's components, enabled or not: AssetRef fields, in arrays, buffers and structs.
// Nothing to count when no id is a candidate.
void count_asset_users(ecs::World& world, AssetUsers& users);
// The same walk over frames, `max_rows` a call: a walk of several calls recounts the chunks written since it began at its end,
// and a world a restore or relayout replaced meanwhile whole (a reference made meanwhile keeps its asset).
void count_asset_users(ecs::World& world, AssetUsers& users, AssetWalk& walk, std::size_t max_rows);
// Every asset id a document saves, sorted and unique: each 16-hex-digit text of its components and prefab overrides.
[[nodiscard]] std::vector<std::uint64_t> document_asset_ids(const Document& document);

}  // namespace jage::scene
