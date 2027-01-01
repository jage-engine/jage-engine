#pragma once
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

#include "jage/core/registry.hpp"
#include "jage/schema/types.hpp"

namespace jage::editor {

// The Scene view and gizmo.list consume this same stream (manual 14, "Scene gizmos and camera preview").
enum class GizmoKind : std::uint32_t { Line, Triangle, Icon, Label, Marker, Diamond, Outline };
enum class GizmoIcon : std::uint32_t { Directional = 1, Point, Spot, Camera, Audio, Probe, Decal, Effect };
enum class GizmoFill : std::uint32_t { Wire, Solid };
enum GizmoRow : std::uint8_t { GizmoVisible = 1, GizmoSelected = 2, GizmoLocked = 4 };

struct GizmoPrimitive {
    schema::Vec3 a{};
    float width = 1;                   // points
    schema::Vec3 b{};
    std::uint32_t rgba = 0xffffffff;   // red in the low byte
    schema::Vec3 c{};
    std::uint32_t row = 0;
    GizmoKind kind = GizmoKind::Line;
    std::uint32_t pickable = 0, first = 0, size = 0;  // icon number or byte range in text
};

struct GizmoChunk {
    const void* components = nullptr;
    const std::uint8_t* flags = nullptr;
    std::uint32_t count = 0;
    std::uint32_t stride = 0;
};

// On overflow counts still advance. The caller grows the buffer and runs the drawer again.
struct GizmoWriter {
    using Point = schema::Vec3;
    GizmoPrimitive* data = nullptr;
    char* text = nullptr;
    std::uint32_t capacity = 0, bytes = 0, count = 0, used = 0;
    std::uint32_t row = 0, rgba = 0xffffffff, pickable = 0;
    float width = 1;
    [[nodiscard]] bool fits() const noexcept { return count <= capacity && used <= bytes; }
    void add(GizmoKind kind, Point a, Point b = {}, Point c = {}, std::uint32_t first = 0, std::uint32_t size = 0) noexcept {
        if (count < capacity) data[count] = {a, width, b, rgba, c, row, kind, pickable, first, size};
        if (count < UINT32_MAX) ++count;
    }
    void line(Point a, Point b) noexcept { add(GizmoKind::Line, a, b); }
    void triangle(Point a, Point b, Point c) noexcept { add(GizmoKind::Triangle, a, b, c); }
    void icon(Point at, GizmoIcon image) noexcept { add(GizmoKind::Icon, at, {}, {}, static_cast<std::uint32_t>(image)); }
    void label(Point at, std::string_view value) noexcept;
    void box(Point center, Point half, GizmoFill fill = GizmoFill::Wire) noexcept;
    void sphere(Point center, float radius, GizmoFill fill = GizmoFill::Wire) noexcept;
    void capsule(Point a, Point b, float radius, GizmoFill fill = GizmoFill::Wire) noexcept;
    void cylinder(Point a, Point b, float radius, GizmoFill fill = GizmoFill::Wire) noexcept;
    void cone(Point base, Point tip, float radius, GizmoFill fill = GizmoFill::Wire) noexcept;
    void arc(Point center, Point u, Point v, float start, float sweep, GizmoFill fill = GizmoFill::Wire) noexcept;
    void frustum(std::span<const Point, 8> corners, GizmoFill fill = GizmoFill::Wire) noexcept;
    bool mesh(std::span<const Point> vertices, std::span<const std::uint32_t> indices, GizmoFill fill = GizmoFill::Wire) noexcept;
};

static_assert(sizeof(GizmoPrimitive) == 64 && sizeof(GizmoWriter) == 48 && sizeof(GizmoChunk) == 24);
static_assert(std::is_trivially_copyable_v<GizmoPrimitive> && std::is_standard_layout_v<GizmoPrimitive>);
static_assert(std::is_trivially_copyable_v<GizmoWriter> && std::is_standard_layout_v<GizmoWriter>);

struct GizmoDrawer {
    std::string_view name, component;
    void (*draw)(const GizmoChunk&, GizmoWriter&) = nullptr;
    float max_distance = 100;
    bool volatile_inputs = false;
    std::uint64_t unit = 0;
};
inline constinit core::Registry<GizmoDrawer> gizmo_drawers("gizmo drawers", "editor", [](const GizmoDrawer& d) noexcept { return d.name; });

}  // namespace jage::editor
