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
    // As many users more for each candidate as `users_of(id)` says.
    template <typename Fn> void add_each(Fn&& users_of) { for (std::size_t i = 0; i < ids_.size(); ++i) counts_[i] += users_of(ids_[i]); }
    [[nodiscard]] std::uint32_t users(std::uint64_t id) const noexcept;
    [[nodiscard]] bool used(std::uint64_t id) const noexcept { return users(id) != 0; }
    [[nodiscard]] std::span<const std::uint64_t> candidates() const noexcept { return ids_; }
    [[nodiscard]] bool candidate(std::uint64_t id) const noexcept;
    // An unused candidate: what a release may free. An id that is no candidate is never unused.
    [[nodiscard]] bool unused(std::uint64_t id) const noexcept { return candidate(id) && !used(id); }
    [[nodiscard]] bool empty() const noexcept { return ids_.empty(); }
    std::uint64_t rows = 0;  // entity rows the counts had to read
private:
    std::vector<std::uint64_t> ids_;
    std::vector<std::uint32_t> counts_;
};

// The id a loaded scene's own data (its far-field proxies) is counted by.
[[nodiscard]] std::uint64_t scene_asset_id(std::string_view scene_name) noexcept;

// One user per asset reference of every live entity's components, enabled or not: AssetRef fields, in arrays, buffers and structs.
// Kept per world: a call reads the chunks whose rows came, left or were written since the last one, none without a candidate.
void count_asset_users(ecs::World& world, AssetUsers& users);
// Refresh chunks that gained or lost rows after the tick that wrote them. Return the number of rows read.
std::uint64_t note_asset_users(ecs::World& world);
// Every asset id a document saves, sorted and unique: each 16-hex-digit text of its components and prefab overrides.
[[nodiscard]] std::vector<std::uint64_t> document_asset_ids(const Document& document);

}  // namespace jage::scene
