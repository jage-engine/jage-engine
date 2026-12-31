#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scripting/host.hpp"

JAGE_FP_STRICT_BEGIN

// The game's presentation systems in the Scene view while editing (manual 14, "Systems in Edit Mode").
namespace jage::scripting {

struct EditFrame {
    double view[8] = {0, 0, 0, 0, 0, 0, 1, 60};  // position, rotation, vertical field of view in degrees
    double elapsed = 0, delta = 0;               // the view's clock
    std::uint64_t frame = 0, colliders = 0, changes = 0;
};

struct EditSystem {
    std::string name;
    std::uint32_t group = 0;
    std::int32_t order = 0;
    std::vector<ecs::TypeId> writes;
    std::uint32_t index = 0;  // in the order the setup added them
    bool on = true;
    bool failed = false;
    std::string reason;       // why it is off: what it threw, or the call Edit Mode refuses
    double cpu_ms = 0;        // its last frame
};

// What the systems wrote, next to what the user edited: in a frame the world holds the first, between frames the second.
class EditedValues {
public:
    EditedValues();
    ~EditedValues();
    EditedValues(const EditedValues&) = delete;
    EditedValues& operator=(const EditedValues&) = delete;

    // Before a system writes: the edited values of the chunk's rows are kept.
    void hold(ecs::ChunkView& chunk, ecs::TypeId type);
    void hold(ecs::World& world, ecs::Entity entity, ecs::TypeId type);
    // Before the systems: each finds what it left; a row the user edited since keeps the edit. True when placements changed.
    bool show(ecs::World& world);
    bool hide(ecs::World& world);     // after the frame: the edited values
    bool restore(ecs::World& world);  // the edited values for good
    void forget();
    [[nodiscard]] bool shown() const noexcept { return shown_; }
    [[nodiscard]] std::size_t rows() const noexcept;
private:
    struct Block;
    struct Key { std::uint64_t chunk = 0; ecs::TypeId type = 0; bool operator==(const Key&) const noexcept = default; };
    struct KeyHash { std::size_t operator()(const Key& k) const noexcept { return static_cast<std::size_t>(k.chunk * 0x9e3779b97f4a7c15ull ^ k.type); } };
    [[nodiscard]] std::vector<ecs::TypeId> types() const;
    std::unordered_map<Key, std::unique_ptr<Block>, KeyHash> blocks_;
    std::uint64_t world_ = 0;
    std::uint32_t round_ = 0;
    bool shown_ = false;
};

// Whether an assembly names an Edit Mode setup and its reachable code writes nothing; on any thread. False with `reason` when it may not run.
[[nodiscard]] bool check_edit_setup(std::string_view assembly, bool& marked, std::string& reason);

// One setup's systems on one world.
class EditSystems {
public:
    EditSystems() = default;
    ~EditSystems() { stop(); }
    EditSystems(const EditSystems&) = delete;
    EditSystems& operator=(const EditSystems&) = delete;

    // Runs the setup of the unit's assemblies for `world`; false with the reason. A unit without a setup leaves it empty and is no failure.
    bool start(const SchemaUnit& unit, ecs::World& world, std::string& error);
    // Every system's OnDestroy; the resources they made stay the caller's to release.
    void stop();
    // One system's OnCreate, before the first update of any; and its update. False when it threw or made a refused call, which switches it off.
    bool create(EditSystem& system, EditedValues& values) { return run(system, EditFrame{}, values, true); }
    bool update(EditSystem& system, const EditFrame& frame, EditedValues& values) { return run(system, frame, values, false); }

    [[nodiscard]] bool running() const noexcept { return handle_ > 0; }
    [[nodiscard]] ecs::World* world() const noexcept { return world_; }
    [[nodiscard]] std::uint32_t settle_frames() const noexcept { return settle_frames_; }  // a still view draws on after a change
    [[nodiscard]] std::span<EditSystem> systems() noexcept { return systems_; }              // in the order they run
    [[nodiscard]] const std::vector<ecs::TypeId>& writes() const noexcept { return writes_; }  // of every system

private:
    bool run(EditSystem& system, const EditFrame& frame, EditedValues& values, bool create);
    std::int32_t handle_ = 0;
    std::uint32_t settle_frames_ = 0;
    ecs::World* world_ = nullptr;
    std::vector<EditSystem> systems_;
    std::vector<ecs::TypeId> writes_;
};

// Called before the first physics query of a system's update: brings the world's bodies up to its colliders.
void set_edit_physics(std::function<void(ecs::World&)> prepare);

}  // namespace jage::scripting

JAGE_FP_STRICT_END
