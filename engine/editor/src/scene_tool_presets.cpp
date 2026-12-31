// The files of a scene tool's presets.
#include "scene_tool_presets.hpp"

#include <algorithm>

#include "jage/core/content_hash.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor {
namespace {
using core::json::Value;

// The class's name, without its namespace.
std::string folder_of(std::string_view tool) {
    if (const std::size_t at = tool.find_last_of(".+"); at != std::string_view::npos) tool.remove_prefix(at + 1);
    return "presets/" + std::string(tool);
}
bool path_of(std::string_view tool, std::string_view name, std::string& out, std::string& error) {
    const bool good = !name.empty() && name.size() <= 64 && name.front() != ' ' && name.back() != ' ' &&
                      std::all_of(name.begin(), name.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '-' || c == '_'; });
    if (!good) { error = "a preset's name holds up to 64 letters, digits, spaces, - and _"; return false; }
    out = folder_of(tool) + "/" + std::string(name) + ".json";
    return true;
}
}  // namespace

std::vector<std::string> scene_tool_presets(const Session& s, std::string_view tool) {
    std::vector<std::string> out;
    std::string full, error;
    std::vector<platform::FileInfo> files;
    if (!project_path(s, {}, folder_of(tool), full, error) || !platform::is_directory(full) || !platform::list_directory(full, files)) return out;
    for (const platform::FileInfo& f : files) if (!f.directory && f.name.ends_with(".json") && f.name.size() > 5) out.push_back(f.name.substr(0, f.name.size() - 5));
    std::sort(out.begin(), out.end());
    return out;
}

bool load_scene_tool_preset(const Session& s, std::string_view tool, std::string_view name, SceneToolPreset& out, std::string& error) {
    std::string path, full, text;
    if (!path_of(tool, name, path, error) || !project_path(s, "name", path, full, error)) return false;
    if (!platform::exists(full) || platform::is_directory(full) || !platform::read_text(full, text)) { error = "no preset " + std::string(name) + " at " + path; return false; }
    Value v;
    core::json::ParseError wrong;
    if (!core::json::parse(text, v, wrong) || v.type() != core::json::Type::Object) { error = path + " is no preset: " + (wrong.message.empty() ? std::string("no object") : wrong.message); return false; }
    if (const Value* settings = v.find("settings"); settings != nullptr) out.settings = *settings;
    const auto number = [&](const char* key, double low, double high) {
        const Value* n = v.find(key);
        return n != nullptr && n->is_number() ? static_cast<float>(std::clamp(n->as_double(), low, high)) : 1.0f;
    };
    out.radius = number("radius", 0.01, 64);
    out.density = number("density", 0, 4);
    return true;
}

bool plan_scene_tool_preset(const Session& s, std::string_view tool, std::string_view name, const SceneToolPreset* preset, FilePlan& plan, std::string& error) {
    std::string path, full, text;
    if (!path_of(tool, name, path, error) || !project_path(s, "name", path, full, error)) return false;
    const bool there = platform::exists(full);
    if (preset == nullptr) {
        if (!there) { error = "no preset " + std::string(name) + " at " + path; return false; }
        plan.remove(path);
        return true;
    }
    std::optional<core::ContentHash> before;
    if (there) {
        if (!platform::read_text(full, text)) { error = "cannot read " + path; return false; }
        before = core::content_hash(std::string_view(text));
    }
    core::json::Object o;
    o.emplace_back("tool", Value(std::string(tool)));
    o.emplace_back("radius", Value(static_cast<double>(preset->radius)));
    o.emplace_back("density", Value(static_cast<double>(preset->density)));
    o.emplace_back("settings", preset->settings);
    plan.write(path, core::json::write(Value(std::move(o))), before);
    return true;
}

}  // namespace jage::editor
