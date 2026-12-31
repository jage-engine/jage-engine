#pragma once
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"

// Fields that name an object (manual 11, "Names of objects that are gone").
namespace jage::scene {

struct NamedField {
    LocalId entity;           // none for a singleton
    std::string name;         // the entity's, or "scene settings" for a singleton
    std::string field;        // "LodMember.group", an override's path, a list entry as "Joint.others.2"
    std::string target;       // what the field holds: a local id or a stable one
    bool component_goes = false;  // a Joint, which would hold its other body to the world: the component is removed
    [[nodiscard]] std::string text() const { return name + " " + field + (component_goes ? " (the joint goes with it)" : ""); }
};

using NameTest = std::function<bool(const Entity* holder, std::string_view target)>;  // no holder: a scene setting

// Every field of the document that names what `test` accepts, components, prefab overrides and singletons; `commands` gets what empties
// them, whose undo puts each value back as it was. A component type that is not registered has no fields to look at.
[[nodiscard]] std::vector<NamedField> empty_names(const Document& doc, const NameTest& test, std::vector<Command>& commands);

// The way back for a document edited since: `commands` put the name of each of `fields`, of a component or a scene setting, where that
// field is still empty and leave the rest of the value as it is. Answers how many it fills. Overrides and removed components are the caller's.
[[nodiscard]] std::size_t fill_names(const Document& doc, std::span<const NamedField> fields, std::vector<Command>& commands);

}  // namespace jage::scene
