#pragma once
#include <string>
#include <vector>
#include <unordered_set>

#include "jage/editor/audio_environment.hpp"
#include "jage/editor/gizmos.hpp"
#include "jage/editor/viewport.hpp"

namespace jage::editor {

struct GizmoInstance {
    scene::Mat4 world;
    scene::LocalId id;
    std::uint64_t entity = 0;
    std::string_view type{};
    std::uint8_t flags = 0;
    bool visible = false;
    float radius = 0;
    float padding = 0;
    std::uint64_t stable = 0;
};

struct GizmoBatch {
    std::vector<GizmoPrimitive> primitives;
    std::vector<GizmoInstance> instances;
    std::vector<char> text;
    std::string_view drawer;
    float max_distance = 0;
    std::uint32_t lines = 0, faces = 0;
    bool labels = false, framed = false, pickable = false;
    bool culled = false, transient = false;
    std::array<float, 10> view{};
    std::uint64_t revision = 0;
    void clear();
    void bounds();
    void cull(const Camera& camera, float width, float height);
    [[nodiscard]] std::string_view label(const GizmoPrimitive& p) const { return {text.data() + p.first, p.size}; }
};

// Adapts the built-in drawers that construct points in world axes.
struct GizmoRecorder {
    Session& s;
    GizmoBatch& batch;
    const scene::Document& doc;
    const std::unordered_set<std::uint32_t>& selection;
    scene::LocalId id{};
    std::string_view type{};
    std::uint32_t row = UINT32_MAX;
    bool follows_camera = false;
    void line(const float a[3], const float b[3], float width, ui::Color color, bool) {
        add(GizmoKind::Line, {a[0],a[1],a[2]}, {b[0],b[1],b[2]}, {}, width, color);
    }
    void point(const float at[3], GizmoKind kind, float reach, float low, float high, ui::Color color, bool) {
        add(kind, {at[0],at[1],at[2]}, {low,high,1}, {}, reach, color);
    }
    void begin(scene::LocalId owner, std::string_view component);
    void add(GizmoKind kind, schema::Vec3 a, schema::Vec3 b, schema::Vec3 c, float width, ui::Color color,
             std::uint32_t first = 0, std::uint32_t size = 0);
};

struct FieldHandle {
    std::string name, type, field;
    scene::LocalId id;
    scene::Mat4 world;
    GizmoPrimitive control;
    float x = 0, y = 0;
};

struct GizmoBatches {
    Camera camera;
    std::vector<GizmoBatch*> drawn;
    std::vector<FieldHandle> handles;
    AudioOverlay audio;
    std::uint64_t rebuilds = 0, live_hash = 0;
    const GizmoPrimitive* outline = nullptr;
};

bool volatile_gizmos(Session& s);
const GizmoBatches& collect_gizmos(Session& s, float width, float height, const Camera* from = nullptr);
std::optional<FieldHandle> field_handle_at(Session& s, float width, float height, float x, float y, std::string_view name = {});
void finish_field_drag(Session& s);
void record_helpers(GizmoRecorder& record, bool& follows_camera);
void record_scene_2d_overlays(GizmoRecorder& record);
void reset_scene_2d_overlay_scan_count(Session& s) noexcept;
void record_brushes(GizmoRecorder& record);
void record_tile_preview(GizmoRecorder& record);
void record_components(GizmoRecorder& record, bool wires, const Camera& camera);
void paint_gizmo_batches(Session& s, ui::DrawList& out, const ui::Rect& rect, bool gpu, std::vector<PlacedLabel>& labels, std::string_view hot = {});
void paint_light_controls(Session& s, ui::DrawList& out, const ui::Rect& rect);
void paint_component_badge(ui::DrawList& out, const GizmoPrimitive& icon, float x, float y, bool selected);
CommandResult pick_gizmo_beside(Session& s, float width, float height, float x, float y, CommandResult miss);
ui::Color gizmo_color(std::uint32_t rgba);

}  // namespace jage::editor
