#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/registry.hpp"
#include "jage/core/vec3d.hpp"
#include "jage/editor/scene_handles.hpp"
#include "jage/editor/scene_ray.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/schema/types.hpp"
#include "jage/ui/style.hpp"

// A tool a library brings into the Scene view (manual 14, "Tools of a library"): what it draws over the open scene, and the hand that works on it.
// Every function is called on the session's thread between two frames or within one, never while Play runs.
namespace jage::editor {

// A mesh from memory. The editor reads the arrays when `revision` moves; they stay the tool's and have to hold until `show` is called again.
struct ToolMesh {
    struct Part {
        std::span<const std::uint32_t> indices;  // triangles, counter-clockwise from the drawn side
        std::string_view material;               // its path in the asset index, or an asset id of 16 hex digits; without one the part is not drawn
    };
    std::uint32_t id = 0;        // the tool's own; one mesh of a picture has it
    std::uint64_t revision = 0;
    std::span<const schema::Vec3> positions, normals;  // without normals the editor makes them
    std::span<const std::array<float, 2>> uv;
    std::span<const schema::Vec4> colours;
    std::span<const Part> parts;
    scene::Mat4 to_world;
    bool casts_shadows = true;
    bool held = true;            // a ray of the hand meets it; without it goes on to what lies behind
};
struct ToolLine { core::Vec3d from{}, to{}; ui::Color colour{}; float width = 1.5f; };  // width in points of the view
struct ToolPoint { core::Vec3d at{}; ui::Color colour{}; float size = 6; };

// What a tool shows over the scene; nothing of it is in a document, a build or a saved scene.
struct ToolPicture {
    std::vector<ToolMesh> meshes;
    std::vector<ToolLine> lines;
    std::vector<ToolPoint> points;
    std::vector<SceneHandle> handles;  // for the hand while the tool is the chosen one
};

enum class ToolButton : std::uint8_t { None, Left, Right };

// One point the mouse or the pen gave: every one counts, also several between two frames.
struct ToolInput {
    float x = 0, y = 0;              // in points of the view
    float pressure = 1;              // 0 to 1; 1 for a mouse
    float tilt_x = 0, tilt_y = 0;    // -1 to 1: to the right, downwards
    float turn = 0;                  // the pen around its own axis, in radians from 0 to 2 pi; 0 for a pen that does not say
    bool pen = false, eraser = false;
    bool barrel = false, upper = false;  // the pen's side buttons
    bool shift = false, toggle = false;  // toggle: Ctrl, on a Mac Command as well
    ToolButton button = ToolButton::None;  // the one the drag holds; None for a pointer that holds none
    bool hits = false;               // `surface` holds
    SurfaceHit surface;              // the nearest drawn surface under the point, the tool's own meshes among them
    MeshPlace place;                 // and where it lies in its mesh
    std::uint32_t mesh = 0;          // the tool's own mesh it meets, 0 for a surface of the scene
};
struct ToolPress {
    ToolInput input;
    bool on_handle = false;          // `handle` is under the point: the drag moves it
    std::uint32_t handle = 0;
};
// The points since the last call; for a handle `handles` has one place for each, as scene_handle_drag answers it.
struct ToolDrag {
    std::span<const ToolInput> inputs;
    std::span<const SceneHandleDrag> handles;
};

struct ViewTool {
    std::string_view id, title;      // `tool.scene` takes both
    bool (*offered)(const Session& session) = nullptr;  // false leaves it out of the bar and the menu, as while its window is closed
    // Each frame of the Scene view; `chosen`: the hand is this tool's. A tool shows nothing by adding nothing.
    void (*show)(Session& session, bool chosen, ToolPicture& out) = nullptr;
    // Moves when `show` would give another picture: a still view draws again.
    std::uint64_t (*revision)(const Session& session) = nullptr;
    // True takes the drag; over a mesh that is still read it is asked when that is there, with all that followed waiting behind it. What the tool records from here to the release is one undo step, and Escape takes it back.
    bool (*press)(Session& session, const ToolPress& press) = nullptr;
    void (*drag)(Session& session, const ToolDrag& drag) = nullptr;
    void (*release)(Session& session) = nullptr;   // after the last points; the place for the command that keeps the work
    void (*cancel)(Session& session) = nullptr;    // Escape: what the drag changed in the tool's own memory goes back
    bool (*key)(Session& session, platform::Key key, bool shift) = nullptr;  // true: the tool took it
    // A pointer with no button down, as for a brush's ring: once a frame at most, when its place or what is under it changed. Null: it left, or another tool was chosen.
    void (*hover)(Session& session, const ToolInput* input) = nullptr;
    // The right button pressed with Shift or Ctrl held is this tool's too: press, drag and release hear of it as of the left one. Refused, or without this, it is the camera's.
    bool right_button = false;
    // What mouse and keys do with the tool now. The status bar says it while the tool is chosen and no message stands there; it is asked each frame.
    std::string (*hint)(const Session& session) = nullptr;
    // False: while the tool is chosen the selection stands without its outline, so what the tool changes is seen up to the object's edge.
    bool outline = true;
};
extern core::Registry<ViewTool> view_tool_registry;

// The button of the drag that runs, from its press to the end of its release or cancel; None without one.
[[nodiscard]] ToolButton tool_button(Session& session);

// The ray through a point of a view `width` by `height` points large, against the scene and the tool's own meshes.
// Without `wait` it is for a pointer that moves: false while a mesh is read, and a figure in motion stands as a job last posed it.
[[nodiscard]] bool tool_surface(Session& session, const ViewTool& tool, float width, float height, ToolInput& input, bool wait = true);

}  // namespace jage::editor

#define JAGE_EDITOR_VIEW_TOOL(...) JAGE_REGISTER(::jage::editor::view_tool_registry, ::jage::editor::ViewTool{__VA_ARGS__})
