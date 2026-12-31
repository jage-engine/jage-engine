#pragma once
#include <string>
#include <string_view>

namespace jage::ui { class Element; }

namespace jage::editor {
class Session;

// The Inspector's line of a Realtime reflection probe: when it was last captured, or what its capture waits for (manual 14, "Capturing a reflection probe").
[[nodiscard]] std::string reflection_probe_line(Session& s, std::string_view id);
void refresh_reflection_probe_line(Session& s, ui::Element& root);

}  // namespace jage::editor
