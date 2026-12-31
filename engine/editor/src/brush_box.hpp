#pragma once
// Greybox parts: the box of a CSG brush, which the chunk boxes and the terrain copy measure, and the collider a part gives up.
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "jage/csg/brush.hpp"
#include "jage/csg/csg.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor {

// In the brush's own space; false for one that takes away.
[[nodiscard]] inline bool brush_box(const scene::Document& doc, scene::LocalId id, double lo[3], double hi[3]) {
    csg::CsgBrush brush;
    csg::Solid solid;
    std::string error;
    if (!csg::read_brush(doc, id, brush) || brush.operation != csg::CsgBrushOp::Add || !csg::brush_solid(brush, {}, {}, solid, error)) return false;
    const csg::Bounds b = solid.bounds();
    lo[0] = b.min.x; lo[1] = b.min.y; lo[2] = b.min.z;
    hi[0] = b.max.x; hi[1] = b.max.y; hi[2] = b.max.z;
    return true;
}

// What lies below a combine or a brush is a part of its greybox, whose root holds the solid result.
[[nodiscard]] inline bool greybox_part_of(const scene::Entity* parent) {
    return parent != nullptr && (parent->components.contains("CsgCombine") || parent->components.contains("CsgBrush"));
}
// A shape gives the collider of its own form up on its way below another greybox, and has it again when it comes out.
enum class PartCollider : std::uint8_t { Stays, Goes, Comes };
[[nodiscard]] inline PartCollider part_collider(const core::json::Value* combine, const core::json::Value* collider, bool was, bool is) {
    const auto says = [](const core::json::Value& c, const char* field) {
        const core::json::Value* v = c.find(field);
        return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
    };
    if (was == is || combine == nullptr) return PartCollider::Stays;
    if (is) return collider != nullptr && says(*collider, "shape") == "Csg" ? PartCollider::Goes : PartCollider::Stays;
    const std::string solid = says(*combine, "collider");
    return collider == nullptr && !solid.empty() && solid != "None" ? PartCollider::Comes : PartCollider::Stays;
}
inline void append_part(std::vector<scene::Command>& steps, const scene::Document& doc, const scene::Entity& moved, scene::LocalId parent) {
    const auto own = [&](const char* type) { const auto it = moved.components.find(type); return it != moved.components.end() ? &it->second : nullptr; };
    if (moved.prefab != nullptr) return;
    const PartCollider then = part_collider(own("CsgCombine"), own("Collider"), greybox_part_of(doc.find(moved.parent)), greybox_part_of(doc.find(parent)));
    if (then == PartCollider::Goes) steps.push_back(scene::cmd_remove_component(moved.id, "Collider"));
    if (then == PartCollider::Comes) steps.push_back(scene::cmd_set_component(moved.id, "Collider", core::json::Value(core::json::Object{{"shape", core::json::Value("Csg")}})));
}
// The same for a shape that is made anew from its text, in another scene or out of the clipboard.
inline void fit_part(core::json::Value& entity, bool was, bool is) {
    core::json::Value* const own = entity.find("components");
    if (own == nullptr || entity.find("prefab") != nullptr) return;
    const PartCollider then = part_collider(own->find("CsgCombine"), own->find("Collider"), was, is);
    if (then == PartCollider::Goes) std::erase_if(own->as_object(), [](const auto& one) { return one.first == "Collider"; });
    if (then != PartCollider::Comes) return;
    core::json::Value collider(core::json::Object{{"shape", core::json::Value("Csg")}});
    if (const schema::Type* type = schema::find_type("Collider")) (void)schema::stamp_version(*type, collider);
    own->set("Collider", std::move(collider));
}

}  // namespace jage::editor
