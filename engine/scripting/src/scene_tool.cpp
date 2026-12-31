// The C++ side of a project's scene tools: listed, checked and run through Jage.Hosting.SceneToolHost.
#include "jage/scripting/scene_tool.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "clr.hpp"
#include "jage/core/profiler.hpp"

namespace jage::scripting {
namespace {

static_assert(sizeof(SceneToolTriangle) == 56 && offsetof(SceneToolTriangle, entity) == 40 && offsetof(SceneToolTriangle, flags) == 48);
static_assert(sizeof(std::atomic<std::int32_t>) == sizeof(std::int32_t));

using Emit = void (*)(void* user, std::int32_t what, std::int32_t a, std::int32_t b, const void* data, std::int32_t count);
// SceneTool.cs's SceneToolInput
struct ToolCall {
    const void* settings;
    const void* points;
    const SceneToolTriangle* surface;
    const float* to_world;
    const void* cancel;
    void* user;
    Emit emit;
    std::int32_t point_count, surface_count;
    std::uint32_t seed;
    std::uint32_t triangle_size;
    const char* project;
    std::int32_t project_length;
};

template <typename T> void take(std::vector<T>& to, const void* data, std::int32_t count) {
    to.resize(static_cast<std::size_t>(std::max(count, 0)));
    if (!to.empty()) std::memcpy(to.data(), data, to.size() * sizeof(T));
}

void emit(void* user, std::int32_t what, std::int32_t a, std::int32_t b, const void* data, std::int32_t count) {
    SceneToolResult& r = *static_cast<SceneToolResult*>(user);
    if (what == 0) { take(r.heights, data, count); return; }
    if (what == 1) { r.meshes.emplace_back(); r.meshes.back().patch = a; r.meshes.back().level = b; return; }
    if (r.meshes.empty()) return;
    SceneToolMesh& m = r.meshes.back();
    switch (what) {
        case 2: take(m.positions, data, count); break;
        case 3: take(m.normals, data, count); break;
        case 4: take(m.uv0, data, count); break;
        case 5: take(m.uv1, data, count); break;
        case 6: take(m.colors, data, count); break;
        case 7: m.parts.push_back({std::string(static_cast<const char*>(data), static_cast<std::size_t>(count)), {}}); break;
        case 8: if (!m.parts.empty()) take(m.parts.back().indices, data, count); break;
        default: break;
    }
}

}  // namespace

bool check_scene_tools(std::string_view assembly, std::vector<std::pair<std::string, std::string>>& refused, std::string& error) {
    refused.clear();
    error.clear();
    std::string text;
    if (clr_tool_check(assembly, text) < 0) { error = std::move(text); return false; }
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size()), tab = std::min(text.find('\t', at), end);
        refused.emplace_back(text.substr(at, tab - at), text.substr(std::min(tab + 1, end), end - std::min(tab + 1, end)));
        at = end + 1;
    }
    return true;
}

std::vector<SceneToolInfo> open_scene_tools(const SchemaUnit& unit, std::string& error) {
    std::vector<SceneToolInfo> out;
    error.clear();
    if (unit.clr <= 0) return out;
    std::string text;
    if (clr_tool_open(unit.clr, text) < 0) { error = text; return out; }
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        std::array<std::string, 6> part;
        std::size_t from = 0;
        for (std::string& p : part) {
            const std::size_t tab = std::min(line.find('\t', from), line.size());
            p = line.substr(std::min(from, line.size()), tab - std::min(from, line.size()));
            from = tab + 1;
        }
        SceneToolInfo t;
        t.type = part[0];
        t.title = part[1];
        t.version = static_cast<std::uint32_t>(std::strtoul(part[2].c_str(), nullptr, 10));
        t.reach = std::strtof(part[3].c_str(), nullptr);
        t.settings = std::strtoull(part[4].c_str(), nullptr, 10);
        t.problem = part[5];
        out.push_back(std::move(t));
    }
    return out;
}

void close_scene_tools(const SchemaUnit& unit) { if (unit.clr > 0) clr_tool_close(unit.clr); }

bool run_scene_tool(const SchemaUnit& unit, std::size_t index, const SceneToolWork& work, SceneToolResult& result, std::string& error) {
    JAGE_PROFILE_ZONE("editor.scene_tool.compute", "editor");
    result = {};
    error.clear();
    ToolCall call{};
    call.settings = work.settings;
    call.points = work.points;
    call.surface = work.surface.data();
    call.to_world = work.to_world;
    call.cancel = work.cancel;
    call.user = &result;
    call.emit = &emit;
    call.point_count = static_cast<std::int32_t>(work.point_count);
    call.surface_count = static_cast<std::int32_t>(work.surface.size());
    call.seed = work.seed;
    call.triangle_size = static_cast<std::uint32_t>(sizeof(SceneToolTriangle));
    call.project = work.project.data();
    call.project_length = static_cast<std::int32_t>(work.project.size());
    const std::int32_t r = clr_tool_run(unit.clr, static_cast<std::int32_t>(index), &call, error);
    if (r > 0) return true;
    result = {};
    if (r == 0) error.clear();
    return false;
}

}  // namespace jage::scripting
