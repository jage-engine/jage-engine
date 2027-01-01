#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>

#include "jage/core/lifetime.hpp"
#include "jage/editor/session.hpp"
#include "jage/physics/tiles.hpp"
#include "jage/scene/prefab.hpp"

// The edit mirror (manual 14, "Viewport"): the active document, prefabs expanded, instantiated into an ECS world of its own,
// synced once per edit and read by every editor view that draws Edit Mode; it holds no renderer.
namespace jage::editor {

class EditMirror final : public CommandState {
public:
    struct Stats { std::uint64_t rebuilds = 0, in_place = 0, unchanged = 0; };

    explicit EditMirror(Session& session);
    ~EditMirror() override;
    EditMirror(const EditMirror&) = delete;
    EditMirror& operator=(const EditMirror&) = delete;

    void refresh_scene_files();
    bool sync(std::string& error);                                   // nothing to do when document and undo sequence stand
    // Streams tile layer sprites visually around the Scene view rect in Edit Mode without bodies, scripts or prefab instances.
    bool stream_edit_tiles(const physics::TileViewRect& view, bool show, physics::TileStats& stats, std::string& error);

    // A reader takes up world() again whenever structure() moved and keeps no pointer across a frame; readers extract on the
    // editor thread one after another, since a renderer's extract composes LocalToWorld into the world it reads.
    [[nodiscard]] ecs::World* world() noexcept JAGE_LIFETIMEBOUND { return world_.get(); }
    [[nodiscard]] const scene::Document* expanded() const noexcept JAGE_LIFETIMEBOUND { return expanded_.get(); }  // whose assets a renderer binds
    // The counters are unique in the process: a new mirror (after release_edit_mirror) never repeats an earlier one's values.
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }      // moves with every sync that changed the world
    [[nodiscard]] std::uint64_t structure() const noexcept { return structure_; }    // moves when the world was rebuilt
    [[nodiscard]] std::uint64_t binding() const noexcept { return binding_; }        // moves on a rebuild and when a component other than a transform changed
    [[nodiscard]] std::uint64_t transforms() const noexcept { return transforms_; }  // moves when a transform changed in place
    [[nodiscard]] ecs::Entity entity(scene::LocalId id) const noexcept;
    [[nodiscard]] scene::LocalId owner_of(std::uint64_t world_entity) const noexcept;
    [[nodiscard]] const std::unordered_map<std::uint64_t, scene::LocalId>& owners() const noexcept JAGE_LIFETIMEBOUND { return owner_; }  // world entity id -> owner
    [[nodiscard]] const Stats& stats() const noexcept JAGE_LIFETIMEBOUND { return stats_; }

    // One observer, called on the editor thread once the new world stands and before the old one goes (a rebuild: both; the mirror's
    // end: the old and null), so a holder of the world (the audition) moves over; an empty function removes it.
    using WorldObserver = std::function<void(ecs::World* before, ecs::World* after)>;
    void set_world_observer(WorldObserver observer) { observer_ = std::move(observer); }
    [[nodiscard]] bool observed() const noexcept { return static_cast<bool>(observer_); }

private:
    void rebuild(std::unique_ptr<scene::Document> expanded);
    [[nodiscard]] bool types_moved();  // a component type of the document came or changed since the world was made

    Session& s_;
    std::unique_ptr<ecs::World> world_;
    std::unique_ptr<physics::TileStreamer> tile_streamer_;  // destroyed before world_ so its queries never dangle
    std::unique_ptr<scene::Document> expanded_;
    std::unique_ptr<scene::PrefabCache> prefabs_;  // without a window: prefab documents read for the mirror, until it rebuilds
    std::map<scene::LocalId, ecs::Entity> entities_;
    std::map<std::string, ecs::Entity> singletons_;
    std::unordered_map<std::uint64_t, scene::LocalId> owner_;  // world entity id -> the active document's entity it belongs to
    const void* doc_ = nullptr;
    std::uint64_t sequence_ = ~std::uint64_t{0}, project_ = ~std::uint64_t{0};
    std::uint64_t content_ = ~std::uint64_t{0};  // the document's content revision the world shows (OpenDocument::revision)
    std::uint64_t prefab_revision_ = ~std::uint64_t{0};
    std::unordered_map<std::string, std::uint64_t> types_;  // the document's component types and their revisions in the world, 0 for an unknown one
    std::uint64_t registered_ = 0;                          // schema::registration_revision they were last compared at
    std::uint64_t revision_, structure_, binding_, transforms_;
    Stats stats_;
    WorldObserver observer_;
};

[[nodiscard]] EditMirror& edit_mirror(Session& session);  // command_state "editor.edit_mirror", made on first use
[[nodiscard]] EditMirror* find_edit_mirror(Session& session);  // the same when it exists, else null
void release_edit_mirror(Session& session);                // its world goes with the session's documents, never at static destruction
// The entity of `active` an entity of an expanded or play document belongs to: itself, or its nearest ancestor `active` holds.
[[nodiscard]] scene::LocalId document_owner(const scene::Document& active, const scene::Document& expanded, scene::LocalId id);

}  // namespace jage::editor
