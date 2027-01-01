#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/scene/document.hpp"
#include "jage/schema/schema.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/drag.hpp"
#include "jage/ui/element.hpp"

// What a drop of assets does in the Scene view, the Hierarchy and an Inspector field (manual 14, "Dragging assets").
// Payload types: "assets" (paths below assets/, a folder ends in a slash), "prefabs" (prefabs/<name>), "entities" (local ids of the active scene).
namespace jage::editor {

class Session;

// The id an asset field of `tag` takes from the asset at `path`: its own, or the first sub-asset of that tag (a model's mesh); empty: it takes none.
[[nodiscard]] std::string field_asset(Session& s, std::string_view path, std::uint64_t tag);
// The id an asset field of `tag` takes from an asset path below assets/ (a sub-asset as <path>#<name>) or an asset id; empty with `why`.
[[nodiscard]] std::string asset_reference(Session& s, std::string_view item, std::uint64_t tag, std::string& why);
// The local id an entity field takes from an entity of the active scene; `origin` is the scene the item comes from (empty: the active one).
[[nodiscard]] std::string entity_reference(Session& s, std::string_view item, std::string_view origin, std::string& name, std::string& why);

// Turns every asset the value of a field names by its path below assets/ into its id; an empty `field` takes the whole component. Ids and empty texts
// stay; false with `why` for a text that names no asset the field takes.
[[nodiscard]] bool take_asset_names(Session& s, std::string_view type, std::string_view field, core::json::Value& value, std::string& why);

// Whether a dotted path of a component type names a reference field property.assign edits (a graph's exposed property does not).
[[nodiscard]] bool reference_field(std::string_view type, std::string_view path);
// Whether it is one of sprites, alone, an entry or the whole list.
[[nodiscard]] bool sprite_field(std::string_view type, std::string_view path);

// What a payload gives a reference field (manual 14, "References by drag and drop"): `kind` is AssetRef or EntityRef, `tag` an AssetRef's tag.
struct FieldReferences {
    std::vector<std::string> values;  // asset ids or local ids, in the payload's order
    std::vector<std::string> names;   // what the field shows for each
    std::size_t skipped = 0;          // items that do not fit
    std::string refusal;              // why no item fits; empty while values holds one
};
[[nodiscard]] FieldReferences field_references(Session& s, const ui::DragData& data, schema::Kind kind, std::uint64_t tag);

// What a payload would add to the scene: models, prefabs and (in 2D or Hierarchy) images; empty when it holds anything else.
struct Placeables { std::vector<std::string> models, prefabs, images; [[nodiscard]] bool any() const { return !models.empty() || !prefabs.empty() || !images.empty(); } };
[[nodiscard]] Placeables placeables(Session& s, const ui::DragData& data, bool accept_images = false);
// The one material of a payload; empty when it holds anything else.
// What takes a material dropped on an entity: itself, or a greybox's outermost combine; invalid with the reason.
[[nodiscard]] scene::LocalId material_target(const scene::Document& doc, scene::LocalId id, std::string& why);
[[nodiscard]] std::string material_drop(Session& s, const ui::DragData& data);

// The world point under a window point of the Scene view's canvas: what is drawn there, else the ground, else the camera's focus. `on` takes the entity there.
[[nodiscard]] std::array<float, 3> scene_point(Session& s, const ui::Rect& view, float x, float y, scene::LocalId* on = nullptr, std::string* in = nullptr);

// The Scene view's side of a drag: where the model would stand, drawn over the picture until the drop places it.
class SceneDrop {
public:
    void over(Session& s, const ui::Rect& view, ui::DragEvent& e);
    void drop(Session& s, const ui::Rect& view, const ui::DragEvent& e);
    void leave() { *this = SceneDrop{}; }
    void paint(Session& s, ui::DrawList& out, const ui::Rect& view) const;
    [[nodiscard]] bool active() const noexcept { return shown_; }

private:
    struct Preview;
    scene::LocalId material_on_;         // what a dragged material would colour, framed in the picture
    void aim(Session& s, const ui::Rect& view, float x, float y);
    std::shared_ptr<Preview> preview_;   // the triangles of the first model, read on a job
    std::string model_;
    std::vector<std::string> images_;
    std::array<float, 2> drop_size_{1.0f, 1.0f};
    float x_ = -1, y_ = -1;
    std::array<float, 3> at_{0, 0, 0};
    scene::LocalId entity_;              // what the pointer is on
    std::string in_;                     // the document that holds it: in a streamed world not always the active one, and ids repeat there
    bool shown_ = false, placing_ = false;
};

}  // namespace jage::editor
