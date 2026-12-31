#pragma once

#include "jage/platform/file.hpp"
#include "jage/scripting/host.hpp"

namespace jage::editor {

inline bool can_reload_script(const scripting::UnitInfo& unit) {
    return unit.kind == scripting::UnitKind::Assembly ||
           (unit.kind == scripting::UnitKind::Module && !platform::parent_path(unit.path).empty());
}

}  // namespace jage::editor
