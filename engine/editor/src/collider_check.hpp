#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"

// Colliders whose mesh gives physics no shape (manual 14) and bodies without a Collider (manual 35), said in the Inspector.
namespace jage::scene { class Document; struct LocalId; }
namespace jage::ui { class Element; }
namespace jage::editor {
class Session;

// Why physics cannot build the Collider's shape; empty when it can or needs no mesh. Kept per mesh until the asset index changes.
[[nodiscard]] std::string collider_issue(Session& s, const core::json::Value& collider);
// The same for a picture of the frame loop: a mesh that is not cooked yet is cooked beside the frame, and the answer before stays until then.
[[nodiscard]] std::string shown_collider_issue(Session& s, const core::json::Value& collider, bool* pending = nullptr);
// Whether the RigidBody of `id` has no Collider a step would find, in the running world of Play or as the active document has the object.
[[nodiscard]] bool body_lacks_collider(Session& s, scene::LocalId id);
void add_body_shape_notice(Session& s, ui::Element& card, scene::LocalId id);  // the RigidBody card's line about it with the button Add Collider
// One Error per reason that objects of the document share, once their meshes are cooked: beside the frame with a frame loop, else at once.
void log_collider_issues(Session& s, const scene::Document& doc, std::string_view document);
// `fields` holds one field a caller sets; a Collider's new `shape` adds the `size` and `center` that go with it: metres for the box and
// its kin, a scale and a shift of the mesh for Convex and Mesh.
using FieldValues = std::vector<std::pair<std::string, core::json::Value>>;
void append_shape_fields(Session& s, const scene::Document& doc, scene::LocalId id, std::string_view type, FieldValues& fields);
// The Collider physics.collider.add gives the entity when its caller names no value.
[[nodiscard]] core::json::Value collider_that_fits(Session& s, const scene::Document& doc, scene::LocalId id);
}  // namespace jage::editor
