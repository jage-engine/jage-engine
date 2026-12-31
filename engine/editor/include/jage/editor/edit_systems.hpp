#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <utility>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/edit_mode.hpp"

// The game's presentation systems in the Scene view while editing (manual 14, "Systems in Edit Mode").
namespace jage::rhi { class Device; }
namespace jage::renderer { class Renderer; }
namespace jage::scene { class Document; }

namespace jage::editor {

class Session;

class EditSystemsRun final {
public:
    explicit EditSystemsRun(Session& session);
    ~EditSystemsRun();
    EditSystemsRun(const EditSystemsRun&) = delete;
    EditSystemsRun& operator=(const EditSystemsRun&) = delete;

    // A frame of `world` in `renderer`: the systems run between the two calls; after_draw puts the edited values back.
    // `frame.changes` moves with every edit and every chunk, `frame.colliders` is any value that moves when colliders may have; `document`: the scene the world was made from, null for a streamed world.
    void before_draw(ecs::World& world, renderer::Renderer& renderer, rhi::Device& device, const scripting::EditFrame& frame, const scene::Document* document);
    void after_draw();
    void while_edited(ecs::World& world, const std::function<void()>& read);  // within a frame too: the document's values for the call
    // The systems end and what they made goes: before the scripts, the world or the renderer they run on.
    void stop();
    void world_leaves(const ecs::World& world);  // stop() when they run on it, called while it still stands
    void restart();  // a switch changed: the next frame sets the systems up again, a failed one too
    void changed();  // the scripts were built or left: checked again

    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }  // moves when a still view has to draw again
    [[nodiscard]] bool asks_physics() const noexcept { return asks_physics_; }   // a system asked a collider query on this world
    [[nodiscard]] bool reads_components() const;                                 // a system runs or starts with the next frame
    [[nodiscard]] bool due() const;                                              // the next frame starts or takes a check
    [[nodiscard]] bool comes() const;                                            // they do not draw yet: checked, or waiting for a frame or for the last game's code to go
    [[nodiscard]] bool wrote() const noexcept { return values_.rows() != 0; }    // a frame holds values that are not the edited ones
    [[nodiscard]] double cpu_ms() const noexcept { return cpu_ms_; }             // of the last frame, 0 without systems
    struct Row { std::string name, state, reason; double cpu_ms = 0; std::size_t objects = 0; bool on = true; };
    [[nodiscard]] std::vector<Row> rows() const;
    [[nodiscard]] std::string state() const;  // "running", "off", "checking", "none" or why the setup does not run
    [[nodiscard]] bool has(std::string_view name) const;
    void wait_checked();  // for commands and tests

private:
    struct Check;
    struct MeshRead;
    void physics_asked(ecs::World& world);
    void sync_physics(ecs::World& world);
    void read_meshes();
    void check();
    [[nodiscard]] bool set_up(ecs::World& world);
    void fail(const scripting::EditSystem& system);

    Session& s_;
    std::shared_ptr<Check> check_;
    scripting::EditSystems systems_;
    scripting::EditedValues values_;
    std::vector<std::pair<std::string, std::string>> failed_;  // system and reason, until changed()
    std::vector<std::string> names_;                           // the setup's systems as last listed
    std::string refused_;                                      // why the setup as a whole does not run
    renderer::Renderer* renderer_ = nullptr;
    ecs::World* drawing_ = nullptr;                            // between before_draw and after_draw
    std::uint64_t world_ = 0, revision_ = 1, frame_ = 0;
    std::uint64_t colliders_ = 0, ground_seen_ = 0, synced_ = 0;  // ctx.CollidersRevision, the frame's value it moved with, the one the bodies follow
    std::uint64_t changes_ = 0;
    std::uint32_t settle_ = 0;                                    // frames a still view draws on, for systems that look again only now and then
    bool asks_physics_ = false;
    scene::TransformSystem transforms_;
    const scene::Document* document_ = nullptr;                   // within before_draw
    std::shared_ptr<MeshRead> meshes_;                            // collider meshes on their way
    std::set<std::uint64_t> bound_;                               // those bound for this project
    double cpu_ms_ = 0;
};

[[nodiscard]] EditSystemsRun& edit_systems(Session& s);       // the Scene view's
[[nodiscard]] EditSystemsRun* find_edit_systems(Session& s);  // null without a Scene view

}  // namespace jage::editor
