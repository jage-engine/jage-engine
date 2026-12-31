#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scripting/host.hpp"

JAGE_FP_STRICT_BEGIN

// A project's scene tools (manual 14, "Scene tools"): C# classes that make meshes of strokes over the scene's surfaces, beside the frame.
namespace jage::scripting {

struct SceneToolInfo {
    std::string type, title;
    std::uint32_t version = 0;
    float reach = 0;             // metres past the brush whose surface it gets
    ecs::TypeId settings = 0;    // the component of its settings
    std::string problem;         // why it cannot run
};

struct SceneToolTriangle {
    schema::Vec3 a{}, b{}, c{};
    std::uint64_t entity = 0;
    std::uint8_t flags = 0;
};

struct SceneToolMesh {
    int patch = 0, level = 0;
    std::vector<schema::Vec3> positions, normals;
    std::vector<schema::Vec2> uv0, uv1;
    std::vector<schema::Color> colors;
    struct Part { std::string material; std::vector<std::uint32_t> indices; };  // the material's path below assets/
    std::vector<Part> parts;
};

struct SceneToolWork {
    const void* settings = nullptr;  // of the tool's settings component
    const void* points = nullptr;    // scene::SceneToolPoint
    std::size_t point_count = 0;
    std::span<const SceneToolTriangle> surface;
    float to_world[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};  // column-major
    std::uint32_t seed = 0;
    std::string_view project;        // its folder
    const std::atomic<std::int32_t>* cancel = nullptr;
};
struct SceneToolResult {
    std::vector<SceneToolMesh> meshes;  // by patch and level
    std::vector<float> heights;    // of the screen, per level
};

// The scene tools of an assembly that may not run without the engine, by type, and why; on any thread. False with `error` when it cannot be read.
[[nodiscard]] bool check_scene_tools(std::string_view assembly, std::vector<std::pair<std::string, std::string>>& refused, std::string& error);
// The unit's tools, by name; between frames. close_scene_tools before the unit is unloaded.
[[nodiscard]] std::vector<SceneToolInfo> open_scene_tools(const SchemaUnit& unit, std::string& error);
void close_scene_tools(const SchemaUnit& unit);
// One run of tool `index` of open_scene_tools; on any thread. False when it was cancelled (`error` stays empty) or threw.
[[nodiscard]] bool run_scene_tool(const SchemaUnit& unit, std::size_t index, const SceneToolWork& work, SceneToolResult& result, std::string& error);

}  // namespace jage::scripting

JAGE_FP_STRICT_END
