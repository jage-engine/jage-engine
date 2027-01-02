#pragma once
// Which bodies a sync plans (manual 35, "Standing colliders"): those that move, and a standing one when something its plan reads changed.
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>
#include <vector>

#include "jage/ecs/ecs.hpp"

namespace jage::physics::detail {

// Sees a write by its chunk's stamps, then by the values of that chunk's rows; hierarchy and bodies as the last look read them.
class Standing {
public:
    // The next look reads every collider again.
    void forget() noexcept;
    // Takes in what was written since the last look; `materials` and `meshes` count the changes of what colliders name. True: it read every collider.
    bool look(ecs::World& world, std::uint64_t materials, std::uint64_t meshes);

    // The bodies to plan, by entity id: each stays one until it is settled.
    [[nodiscard]] const std::set<std::uint64_t>& due() const noexcept { return due_; }
    // The body entity has enabled colliders.
    [[nodiscard]] bool holds(std::uint64_t body) const { return bodies_.contains(body); }
    // The bodies whose last collider went in this look, by entity id.
    [[nodiscard]] const std::vector<std::uint64_t>& gone() const noexcept { return gone_; }
    // The standing bodies with a Csg collider: no stamp tells when a result changes.
    [[nodiscard]] const std::set<std::uint64_t>& csg() const noexcept { return csg_; }
    template <typename Fn> void each_collider(std::uint64_t body, Fn&& fn) const {
        if (const auto b = bodies_.find(body); b != bodies_.end())
            for (const std::uint32_t n : b->second) fn(nodes_[n].entity);
    }

    // A standing body that was planned and stands as its plan says; `of_mesh` and `of_csg`: it has such colliders.
    void settle(std::uint64_t body, bool of_mesh, bool of_csg);
    void touch(std::uint64_t body);              // plans it again
    void touch_collider(ecs::Entity collider);   // the body it belongs to
    void touch_all();

private:
    static constexpr std::uint32_t none = UINT32_MAX;
    // An enabled collider, its body or an ancestor of either.
    struct Node {
        ecs::Entity entity{};
        std::uint32_t above = none, first = none, next = none, before = none;
        std::uint32_t chunk = none;
        std::uint32_t place = 0;  // in its body's list
        std::uint64_t body = 0;   // of an enabled collider with an enabled body, else 0
        std::uint64_t pass = 0;   // the look that touched what hangs below
        bool collider = false;
    };
    struct Column {
        ecs::TypeId type{};
        std::uint32_t size = 0;
        bool link = false;  // Parent
        std::uint64_t stamp = 0;
        std::vector<std::uint8_t> values;
    };
    struct Chunk {
        ecs::Archetype* archetype = nullptr;  // null: the chunk is gone
        std::uint32_t index = 0, nodes = 0;
        std::uint64_t serial = 0, stamp = 0;
        bool colliders = false, free = false;
        std::vector<ecs::Entity> rows;
        std::vector<std::uint64_t> enabled;
        std::vector<Column> columns;
    };

    [[nodiscard]] std::uint32_t find(ecs::Entity e) const noexcept;
    std::uint32_t chunk_at(const ecs::ChunkView& view);
    void read(Chunk& chunk);
    void read_rows(Chunk& chunk, const ecs::ChunkView& view);
    void leave(Chunk& chunk);
    void sweep();
    std::uint32_t make(const ecs::World& world, ecs::Entity e);
    std::uint32_t chain(const ecs::World& world, ecs::Entity e);
    void link(ecs::World& world, ecs::Entity e);
    void unlink(std::uint32_t node);
    void unlink_below(std::uint32_t node);
    void touch_below(std::uint32_t node);

    std::unique_ptr<ecs::Query> query_;
    std::uint64_t world_ = 0, structure_ = 0, restores_ = 0, materials_ = 0, meshes_ = 0, pass_ = 0;
    std::vector<Node> nodes_;
    std::vector<std::uint32_t> free_nodes_, node_of_;  // node_of_ by entity index
    std::vector<Chunk> chunks_;
    std::vector<std::uint32_t> free_chunks_;
    std::unordered_map<std::uint64_t, std::uint32_t> by_serial_;
    std::map<std::uint64_t, std::vector<std::uint32_t>> bodies_;  // the collider nodes of each body
    std::set<std::uint64_t> due_, meshed_, csg_;
    std::vector<std::uint64_t> gone_, emptied_;
    std::vector<ecs::Entity> moved_, written_, links_;
    std::vector<std::uint32_t> walk_, leaves_;
};

}  // namespace jage::physics::detail
