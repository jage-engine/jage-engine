#pragma once
#include <functional>
#include <span>
#include <string_view>

#include "jage/scene/commands.hpp"
#include "jage/streaming/convert.hpp"

namespace jage::editor {

// The command with what keeps a root's place on the Earth and its Transform one: an edit of the Transform also writes WorldPosition,
// an edit of WorldPosition the Transform, in the axes `frame` answers (unset: the edit moves it in its own level frame); `as_written` keep their place.
[[nodiscard]] scene::Command with_earth_place(scene::Document& doc, streaming::PrefabSource& prefabs, const std::function<streaming::EarthFrame()>& frame, const scene::Command& command, std::span<const scene::LocalId> as_written = {},
                                              const std::function<bool(scene::LocalId, std::string_view)>& whole = {});  // the components a drag's step has set whole: its next edits do so too and stay one step

}  // namespace jage::editor
