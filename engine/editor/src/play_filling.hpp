#pragma once
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/scene_hooks.hpp"

namespace jage::editor {
inline constexpr std::string_view kTilesStep = "making the scene's navigation tiles", kCodeLeavesStep = "unloading the last game's code",
                                  kPersistentStep = "reading the persistent scenes";
}  // namespace jage::editor

// The plain play's world as it comes up: the persistent scenes and the open document expanded, then a world filled with them in the player's
// order, one entity a step.
struct jage::editor::Session::PlayFilling {
    PlayFilling(const Session& s, const OpenDocument& d, bool beside = false);
    ~PlayFilling();
    [[nodiscard]] bool is_of(const OpenDocument& d) const noexcept;  // no edit and no new type since
    [[nodiscard]] bool step();                                       // true once the world is full
    [[nodiscard]] bool expanded() const noexcept;                    // every document
    [[nodiscard]] std::uint64_t done() const noexcept;               // of `count`: half for the expansion, half for the world
    [[nodiscard]] bool lacks_types() const noexcept;
    [[nodiscard]] bool waits() const noexcept { return !waits_for().empty(); }  // step() does nothing now
    [[nodiscard]] std::string_view waits_for() const noexcept;                  // the job it waits for, empty: none

    struct Reading;  // a persistent scene no tab holds, read on a job where one runs beside
    struct Scene {
        std::string name;
        bool open = false;                                    // the open document
        std::uint32_t owner = 0;                              // the persistent scope, the first scene, or 0: a streamed world is no scene of the flow
        std::uint64_t opened = 0, revision = 0;               // of the tab that holds it
        const scene::Document* from = nullptr;
        std::shared_ptr<Reading> reading;
        std::shared_ptr<scene::Document> doc = std::make_shared<scene::Document>();
        std::vector<scene::Issue> issues;
        std::set<std::string, std::less<>> prefabs;           // the documents its expansion took
        std::unique_ptr<scene::PrefabExpansion> expansion;    // null: not begun, or over
        std::shared_ptr<scene::SceneAhead> ahead;             // what the scene's listeners read or derive
        std::unique_ptr<scene::Instantiation> entities;
        std::unique_ptr<scene::DocumentAssetIds> assets;
        bool expanded = false, full = false;
    };
    std::uint64_t types, count;  // count: the open document's entities
    const Session& session;
    const scene::Project& project;
    scene::PrefabCache prefabs;
    std::list<Scene> scenes;  // as they enter the world
    std::vector<std::string> unread;  // why a persistent scene is not in the play
    std::shared_ptr<player::WorldChunks> chunks;      // of a streamed world played as a scene; a job counts them where one runs beside
    std::shared_ptr<std::atomic_bool> counted;
    bool beside;  // whether jobs read beside the frames
    std::unique_ptr<ecs::World> world;
    bool full = false;

private:
    void begin_expansion(Scene& s);
};
