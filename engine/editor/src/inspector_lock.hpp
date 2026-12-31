// The locked Inspector (manual 14, "Lock"): what its elements run acts on the locked object, whatever is selected by then.
#pragma once

#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/menu.hpp"

namespace jage::editor {

// Inside a locked Inspector's scope: the handlers below `tree`, and a commit elements made later call, open that scope again. Outside: nothing.
void hold_handlers(Session& s, ui::Element& tree);
[[nodiscard]] FieldCommit held_commit(Session& s, FieldCommit commit);
[[nodiscard]] std::vector<ui::MenuItem> held_menu(Session& s, std::vector<ui::MenuItem> items);

}  // namespace jage::editor
