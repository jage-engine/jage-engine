// The Scene view's helper wires (manual 14, "Helpers"): which are drawn, the preferences' form and the command.
#include "jage/editor/helpers.hpp"

#include <algorithm>

#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"

namespace jage::editor {
using core::json::Object;
using core::json::Value;

bool helper_kind_on(const Session& s, HelperKind kind) { return s.helpers.show != HelperShow::None && s.helpers.on[static_cast<std::size_t>(kind)]; }

bool helper_shown(const Session& s, HelperKind kind, const scene::Document& doc, scene::LocalId id, const std::unordered_set<std::uint32_t>* selection) {
    if (!helper_kind_on(s, kind)) return false;
    if (s.helpers.show == HelperShow::All) return true;
    const std::vector<scene::LocalId>& selected = s.selection();
    for (const scene::Entity* e = selected.empty() ? nullptr : doc.find(id); e != nullptr; e = e->parent.valid() ? doc.find(e->parent) : nullptr)
        if (selection ? selection->contains(e->id.value) : std::find(selected.begin(), selected.end(), e->id) != selected.end()) return true;
    return false;
}

namespace {
void changed(Session& s) { ++s.helpers.revision; s.touch("tool"); }
}  // namespace

void set_helper_kind(Session& s, HelperKind kind, bool on) {
    s.helpers.on[static_cast<std::size_t>(kind)] = on;
    changed(s);
}

Value helpers_to_json(const Helpers& h) {
    Object o;
    o.emplace_back("show", Value(std::string(kHelperShows[static_cast<std::size_t>(h.show)])));
    for (std::size_t i = 0; i < kHelperKinds.size(); ++i) o.emplace_back(std::string(kHelperKinds[i].id), Value(static_cast<bool>(h.on[i])));
    return Value(std::move(o));
}

void helpers_from_json(Helpers& h, const Value& v) {
    if (const Value* show = v.find("show"); show != nullptr && show->type() == core::json::Type::String)
        for (std::size_t i = 0; i < kHelperShows.size(); ++i) if (show->as_string() == kHelperShows[i]) h.show = static_cast<HelperShow>(i);
    for (std::size_t i = 0; i < kHelperKinds.size(); ++i)
        if (const Value* on = v.find(kHelperKinds[i].id); on != nullptr && on->type() == core::json::Type::Bool) h.on[i] = on->as_bool();
}

namespace {
CommandResult view_helpers(Session& s, const CommandArgs& a) {
    Helpers next = s.helpers;
    if (a.get("show") != nullptr) {
        const auto at = std::find(kHelperShows.begin(), kHelperShows.end(), a.str("show"));
        if (at == kHelperShows.end()) return CommandResult::fail("show is selected, all or none");
        next.show = static_cast<HelperShow>(at - kHelperShows.begin());
    }
    const Value* on = a.get("on");
    if (on != nullptr && on->type() != core::json::Type::Bool) return CommandResult::fail("on is true or false");
    if (a.get("kind") != nullptr) {
        const std::string kind = a.str("kind");
        const auto at = std::find_if(kHelperKinds.begin(), kHelperKinds.end(), [&](const HelperKindInfo& k) { return k.id == kind; });
        if (at == kHelperKinds.end()) return CommandResult::fail("kind is colliders, water, zones, splines, ar, chunks, cells or traversal");
        bool& flag = next.on[static_cast<std::size_t>(at - kHelperKinds.begin())];
        flag = on != nullptr ? on->as_bool() : !flag;
    } else if (on != nullptr) return CommandResult::fail("on switches one kind: name it");
    if (next.show != s.helpers.show || next.on != s.helpers.on) { s.helpers = next; changed(s); }
    return CommandResult::success(helpers_to_json(s.helpers));
}
constexpr CommandParam kHelpers[] = {{"show", "string", "whose wires are drawn: selected, all or none", false},
                                     {"kind", "string", "colliders, water, zones, splines, ar, chunks, cells or traversal", false},
                                     {"on", "bool", "that kind on or off; without it the kind toggles", false}};
}  // namespace

void link_helpers_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("view.helpers", "Helpers", "View", "", "the Scene view's helper wires: of the selected objects, of all or none, and each kind on or off; without parameters it answers what is set", kHelpers, &view_helpers, true, false, false, None);
