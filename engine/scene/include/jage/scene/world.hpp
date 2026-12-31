#pragma once
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"

namespace jage::scene {

// Multi-scene editing: several documents in one world, exactly one active scene, ownership keyed by stable id.

struct CrossReference { std::string scene, entity, component, field; std::string target_scene; };

class EditWorld {
public:
    [[nodiscard]] std::size_t open(std::unique_ptr<Document> doc);  // returns the slot
    [[nodiscard]] Document& scene(std::size_t slot) JAGE_LIFETIMEBOUND { return *docs_[slot]; }
    [[nodiscard]] const Document& scene(std::size_t slot) const JAGE_LIFETIMEBOUND { return *docs_[slot]; }
    [[nodiscard]] std::size_t scene_count() const noexcept { return docs_.size(); }
    void set_active(std::size_t slot) { active_ = slot; }
    [[nodiscard]] std::size_t active() const noexcept { return active_; }
    [[nodiscard]] Document& active_scene() JAGE_LIFETIMEBOUND { return *docs_[active_]; }
    // The ledger: which scene owns the entity with this stable id (npos when none).
    [[nodiscard]] std::size_t owner_of(std::uint64_t stable) const noexcept;
    [[nodiscard]] LocalId local_of(std::uint64_t stable, std::size_t& slot) const noexcept;
    // Applies a command to the active scene (or to the scene that owns `target` when given).
    [[nodiscard]] Result apply(const Command& command);
    // The subtree gets fresh local ids in the target scene and keeps its stable ids; the inverse moves it back.
    [[nodiscard]] Result move_entity(std::uint64_t stable, std::size_t to_scene, LocalId new_parent = {}, std::uint32_t index = 0xFFFFFFFFu);
    [[nodiscard]] std::vector<CrossReference> cross_references() const;
    [[nodiscard]] bool save_all(std::vector<Issue>& issues) const;

private:
    std::vector<std::unique_ptr<Document>> docs_;
    std::size_t active_ = 0;
};

}  // namespace jage::scene
