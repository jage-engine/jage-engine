#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::sim { class Simulation; }

// The transform system (manual chapter 11, "Transforms"): LocalToWorld from Transform along Parent.
namespace jage::scene {

// The world matrix of an entity with a Transform (Unity's LocalToWorld), written by the transform system.
struct LocalToWorld {
    Mat4 value{};
    [[nodiscard]] schema::Vec3 position() const noexcept { return {value.m[12], value.m[13], value.m[14]}; }
    [[nodiscard]] schema::Vec3 right() const noexcept { return {value.m[0], value.m[1], value.m[2]}; }
    [[nodiscard]] schema::Vec3 up() const noexcept { return {value.m[4], value.m[5], value.m[6]}; }
    [[nodiscard]] schema::Vec3 forward() const noexcept { return {-value.m[8], -value.m[9], -value.m[10]}; }  // the camera's -z
};

[[nodiscard]] inline Mat4 local_matrix(const Transform& t) noexcept { return Mat4::trs(t.position, t.rotation, t.scale); }
[[nodiscard]] inline Mat4 local_matrix(const AffineTransform& a) noexcept {
    Mat4 r;
    for (int col = 0; col < 4; ++col) {
        r.at(0, col) = static_cast<float>(a.matrix[col * 3 + 0]);
        r.at(1, col) = static_cast<float>(a.matrix[col * 3 + 1]);
        r.at(2, col) = static_cast<float>(a.matrix[col * 3 + 2]);
    }
    return r;
}
[[nodiscard]] double affine_linear_det(const double m[12]) noexcept;
[[nodiscard]] double affine_linear_shear(const double m[12]) noexcept;
[[nodiscard]] bool affine_matrix_valid(const double m[12]) noexcept;
[[nodiscard]] Transform nearest_trs(const double m[12]) noexcept;
[[nodiscard]] bool read_affine_json(const core::json::Value& v, double out[12]) noexcept;

struct TransformStats {
    std::uint32_t levels = 0;        // hierarchy levels visited (roots are level 0)
    std::uint32_t chunks = 0;        // chunks holding a Transform and a LocalToWorld
    std::uint32_t dirty_chunks = 0;  // chunks with rows to recompose
    std::uint64_t visited = 0;       // distinct rows examined for hierarchy or composition
    std::uint64_t composed = 0;      // rows recomposed
    std::uint64_t written = 0;       // rows whose value moved, so their chunk's version was stamped
    std::uint64_t added = 0;         // entities that got their LocalToWorld in this update
    bool unchanged = false;          // no write to what the system reads since its last update: it returned at once
};

// LocalToWorld level by level, each level one run_systems phase, from the change versions (manual 11).
class TransformSystem {
public:
    TransformSystem();
    ~TransformSystem();
    TransformSystem(const TransformSystem&) = delete;
    TransformSystem& operator=(const TransformSystem&) = delete;
    TransformStats update(ecs::World& w);
    void reset() noexcept;
    struct State;
private:
    struct Seen { std::uint64_t transform = 0, affine = 0, parent = 0, local_to_world = 0; std::uint32_t update = 0; };
    // The world's write counts of what the system reads, after its last update (ecs::World::writes).
    struct Writes {
        std::uint64_t world = 0, structure = 0, transform = 0, affine = 0, parent = 0, local_to_world = 0;
        std::size_t archetypes = 0;
        friend bool operator==(const Writes&, const Writes&) = default;
    };
    [[nodiscard]] static Writes writes_of(const ecs::World& w) noexcept;
    Writes writes_seen_{};
    std::unique_ptr<State> s_;
    std::uint64_t world_id_ = 0;
    bool updated_ = false;
    std::unordered_map<std::uint64_t, Seen> seen_;  // key: ChunkView::chunk_serial
};

// Adds the transform system to a Simulation, after the game's late-simulation systems; every Simulation gets it.
std::shared_ptr<void> attach_transform_system(sim::Simulation& sim);
// A Simulation of `w` runs the transform system: readers take LocalToWorld as it is and never compose.
[[nodiscard]] bool transforms_scheduled(const ecs::World& w) noexcept;
// One more update on the state the world's Simulation runs, for writes after its systems (the game's frame end); nothing without one.
TransformStats compose_scheduled(ecs::World& w);
// The most recent scheduled pass, including one that returned at once.
[[nodiscard]] TransformStats scheduled_transform_stats(const ecs::World& w);

// The world matrix composed on demand along Parent, the same arithmetic as the system (tools between updates).
[[nodiscard]] Mat4 world_matrix(const ecs::World& w, ecs::Entity e);
// LocalToWorld of `e` when it has one, else the on-demand composition: what readers after an update use.
[[nodiscard]] Mat4 world_of(const ecs::World& w, ecs::Entity e);
// The world matrix of a document entity from the Transform JSON of it and its parents (edit mode).
[[nodiscard]] Mat4 document_world_matrix(const Document& doc, LocalId id);
// The local matrix of one entity's components: its AffineTransform, else its Transform, else identity.
[[nodiscard]] Mat4 components_local_matrix(const std::map<std::string, core::json::Value>& components);

}  // namespace jage::scene

JAGE_SCHEMA_TRAITS_NAMED(jage::scene::LocalToWorld, "LocalToWorld");

JAGE_FP_STRICT_END
