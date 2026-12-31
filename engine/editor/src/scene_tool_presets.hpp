#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/session.hpp"

// A scene tool's presets (manual 14, "Scene tools"): presets/<tool>/<name>.json in the project, the settings and the brush of each.
namespace jage::editor {

struct SceneToolPreset {
    core::json::Value settings;
    float radius = 1, density = 1;
};
[[nodiscard]] std::vector<std::string> scene_tool_presets(const Session& s, std::string_view tool);  // by name
[[nodiscard]] bool load_scene_tool_preset(const Session& s, std::string_view tool, std::string_view name, SceneToolPreset& out, std::string& error);
// The step that writes the preset, or removes it with `preset` null.
[[nodiscard]] bool plan_scene_tool_preset(const Session& s, std::string_view tool, std::string_view name, const SceneToolPreset* preset, FilePlan& plan, std::string& error);

}  // namespace jage::editor
