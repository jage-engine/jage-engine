#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/scene/document.hpp"

// What a user hid or locked against picking while editing (manual 14, "Hide and lock"): stable ids kept with the preferences of the
// project, never in a document, read by the Scene view alone; a mark covers the entity's children.
namespace jage::editor {

class Session;
class MarksStep;

// One material slot of an object, by its stable id.
struct SlotMark {
    std::uint64_t stable = 0;
    std::uint32_t slot = 0;
    auto operator<=>(const SlotMark&) const = default;
};
struct EditMarks {
    std::set<std::uint64_t> hidden, locked;
    std::map<std::uint64_t, std::string> hidden_by;  // the client that hid it; no entry: the window
    std::map<SlotMark, std::string> slots;           // material slots hidden while the rest of their object shows, with the client that hid each; empty: the window
    std::uint64_t revision = 0;                      // moves with every change
    std::weak_ptr<MarksStep> newest;                 // the last change's undo step
    std::uint64_t shown_revision = 0;                // the revision a Show All of the window made, which its line offers to undo
    std::size_t shown = 0;                           // how many it showed
};

enum class Mark : std::uint8_t { None, Own, Parent };  // not marked, marked itself, under a marked entity
[[nodiscard]] Mark mark_of(const std::set<std::uint64_t>& marks, const scene::Document& doc, scene::LocalId id);
// Each is one undo step of the caller, which marks no scene as changed.
void set_hidden(Session& s, scene::LocalId id, bool on);
void set_locked(Session& s, scene::LocalId id, bool on);
// Everything but the entity, its parents and its children hidden; again on an isolated entity shows everything.
void isolate(Session& s, scene::LocalId id);

// What is hidden in the open scenes, by who hid it: the window's group first.
struct HiddenEntity { std::uint64_t stable = 0; std::string name, document; std::optional<std::uint32_t> slot = std::nullopt; };  // slot: that material slot alone
struct HiddenGroup { std::string by; std::vector<HiddenEntity> entities; };  // by: empty for the window
[[nodiscard]] std::vector<HiddenGroup> hidden_groups(const Session& s);
[[nodiscard]] std::size_t material_slots(const scene::Entity& e);               // of its mesh renderer, 0 without one
[[nodiscard]] bool all_slots_hidden(const EditMarks& m, const scene::Entity& e);  // one after another, so nothing of it shows
[[nodiscard]] bool shown_step_is_next(Session& s);  // the window's next undo takes back its last Show All

// The Hierarchy's eye: whether it hides in the editor or switches the saved Enabled flag is this one line.
inline constexpr bool kEyeHides = true;
struct EyeState { bool open = true, inherited = false; const char* tooltip = ""; };
[[nodiscard]] EyeState eye_of(const Session& s, const scene::Document& doc, scene::LocalId id);
void press_eye(Session& s, scene::LocalId id, bool alt);

[[nodiscard]] bool entity_enabled(const scene::Document& doc, scene::LocalId id);  // the saved Enabled flag
void set_entity_enabled(Session& s, scene::LocalId id, bool on);                  // one undo step

}  // namespace jage::editor
