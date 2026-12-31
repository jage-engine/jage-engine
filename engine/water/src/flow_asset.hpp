#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/scene/components.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/lake.hpp"
#include "jage/water/water.hpp"
#include "water_asset.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::water::detail {

struct FlowView {
    std::shared_ptr<const StoredFlowField> data;
    core::geo::Mat3d to_field{};
    core::Vec3d shift{};
};
struct WaterRow {
    ecs::Entity entity;
    Water water;
    scene::Transform transform;
    FlowView flow{}, sheet{};
    std::shared_ptr<const RiverFalls> falls{};  // a river's, null without one
    std::shared_ptr<const LakeShape> outline{};
};
struct RiverBox {
    std::size_t row;
    Vec3 lo{}, hi{};
    std::uint64_t curve = 0, sweep = 0, mesh = 0;
};
struct BodyRows {
    std::vector<WaterRow> rows, channels;
    std::vector<std::size_t> lakes;
    std::vector<RiverBox> rivers;
    std::unordered_map<std::uint64_t, std::size_t> by_id;
};
[[nodiscard]] std::shared_ptr<const BodyRows> indexed_bodies(ecs::World& world, bool view = false);
[[nodiscard]] std::vector<WaterRow> sea_channels(ecs::World& world, std::span<const WaterRow> rows);
[[nodiscard]] std::shared_ptr<const DryVolumes> dry_for_channels(ecs::World& world, std::span<const WaterRow> channels);
struct BodyIndex;
struct BodyCache {
    std::mutex mutex;
    std::shared_ptr<const BodyIndex> index;
    std::atomic<std::uint64_t> flows{0};
    std::uint64_t pose = 0;
};
BodyCache& body_cache(ecs::World& world);
[[nodiscard]] std::uint64_t rivers_tested() noexcept;
// A river's place for its falls: upright within two degrees, one scale. Its own frame has its axes and origin, in metres.
struct RiverPlace {
    core::Vec3d at{};
    core::geo::Mat3d turn{};
    double scale = 1;
    [[nodiscard]] core::Vec3d out(core::Vec3d p) const noexcept { return core::geo::add(at, core::geo::mul(turn, p)); }
    [[nodiscard]] core::Vec3d way(core::Vec3d d) const noexcept { return core::geo::mul(turn, d); }
    [[nodiscard]] core::Vec3d into(core::Vec3d p) const noexcept { return core::geo::mul_transposed(turn, core::geo::sub(p, at)); }
    [[nodiscard]] core::Vec3d back(core::Vec3d d) const noexcept { return core::geo::mul_transposed(turn, d); }
};
[[nodiscard]] std::optional<RiverPlace> river_place(const scene::Transform& transform) noexcept;
void read_flows(ecs::World& world, std::span<WaterRow> rows);
void read_falls(ecs::World& world, std::span<WaterRow> rows);
// Whether a fall of the river has the bands k - 1 and k of its baked sheet: those the bake marks as falling from the fall's edge, and
// where the bake marks no drop those that lie whole between the edge and the foot. Every other pair is the sheet's.
[[nodiscard]] bool fall_takes(const FlowView& sheet, const RiverFalls& falls, const scene::Transform& transform, std::size_t k);
// The corners in the world of the bands k - 1 and k of a river's baked sheet, each band's left bank first; false for a pair nothing
// draws: a dry one, or one a fall has.
[[nodiscard]] bool sheet_corners(const FlowView& sheet, const RiverFalls* falls, const scene::Transform& transform, std::size_t k, core::Vec3d (&out)[4]);
// Every lake and river of the world with its flow field and its falls.
[[nodiscard]] std::vector<WaterRow> water_rows(ecs::World& world);
// A river's or a lake's own velocity with its flow field's current at the point.
void apply_current(const WaterRow& row, Vec3 point, Vec3& velocity);
[[nodiscard]] FlowView placed_flow(ecs::World& world, ecs::Entity entity, const Water& water);
[[nodiscard]] bool valid_rectangle(const FlowField& field);
using Current = WaterAsset<StoredFlowField>;
using MakeTexture = std::vector<std::uint16_t> (*)(const FlowField&);
void set_texture_builder(MakeTexture make);
bool validate_flow_header(const FlowField& field, std::size_t mask, std::size_t strokes, std::size_t drops, std::size_t bands, std::string& error);
bool validate_flow(FlowField& field, std::string& error);
std::uint64_t next_flow_generation();
inline constexpr std::size_t kReachBands = 16;
// The rectangle of every kReachBands band pairs of a sheet, a millimetre wider than their corners.
[[nodiscard]] std::vector<RiverReach> sheet_reaches(std::span<const RiverBand> sheet);
// The band pairs this thread's samples of baked rivers have tested since it started.
[[nodiscard]] std::uint64_t sheet_bands_tested() noexcept;
// For a test that compares: false lets this thread's samples test every band.
void skip_sheet_reaches(bool on) noexcept;
void bind_flow(ecs::World& world, ecs::Entity entity, std::shared_ptr<Current> asset);
void register_flows();
// Lifts each point under the still surface of a lake or a river back along `fall` onto the highest one; `lifted` says which.
void lift_onto_bodies(ecs::World& world, const core::Vec3d& fall, std::span<core::Vec3d> points, std::span<std::uint8_t> lifted);

}  // namespace jage::water::detail

JAGE_FP_STRICT_END
