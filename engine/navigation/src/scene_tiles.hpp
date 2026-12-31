// A scene's own navigation tiles: its settings and the name of their file (manual 47, "A scene outside a world").
#pragma once
#include <string_view>

#include "jage/navigation/navigation.hpp"

namespace jage::scene { class Document; }

namespace jage::navigation::detail {

inline constexpr std::string_view kSceneFolder = "nav", kSceneExtension = ".jagenav";
// The document's NavSettings singleton; `present` false without one, false when it does not load.
[[nodiscard]] bool document_settings(const scene::Document& doc, NavSettings& out, bool& present);

}  // namespace jage::navigation::detail
