// The active document as physics and navigation see it (manuals 35 and 47, "Editor"): physics_editor_commands.cpp builds it.
#pragma once
#include <cstdint>
#include <map>
#include <string>

#include "jage/ecs/ecs.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"

namespace jage::editor {

// The active document expanded and instantiated into a world of its own, CSG results and colliders built: what physics sees.
struct DocumentWorld {
    ecs::World world;
    scene::Document doc;
    scene::Instantiated inst;
    std::map<std::uint64_t, scene::LocalId> local_of;  // entity id to the document's id
    DocumentWorld() = default;
    DocumentWorld(const DocumentWorld&) = delete;
    DocumentWorld& operator=(const DocumentWorld&) = delete;
    ~DocumentWorld();
    [[nodiscard]] bool build(Session& s, std::string& error);
    [[nodiscard]] std::string local(ecs::Entity e) const;
};

}  // namespace jage::editor
