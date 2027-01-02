#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

#include "jage/core/hash.hpp"
#include "jage/core/registry.hpp"
#include "jage/schema/types.hpp"

namespace jage::editor {

// The Scene view and gizmo.list consume this same stream (manual 14, "Scene gizmos and camera preview").
enum class GizmoKind : std::uint32_t { Line = 0, Triangle = 1, Icon = 2, Label = 3, Marker = 4, Diamond = 5, Outline = 6, Point = 7, Axis = 8, Radius = 9, Box = 10 };
enum class GizmoIcon : std::uint32_t { Directional = 1, Point = 2, Spot = 3, Camera = 4, Audio = 5, Probe = 6, Decal = 7, Effect = 8 };
enum class GizmoFill : std::uint32_t { Wire = 0, Solid = 1 };
enum GizmoRow : std::uint8_t { GizmoVisible = 1, GizmoSelected = 2, GizmoLocked = 4 };

// Distance is view depth in metres, or max(0.5, 2 * ortho_size) in an orthographic view.
// A field handle carries its local position, original value and unit axis in a, b and c, with a UTF-8 field path.
struct GizmoPrimitive {
    schema::Vec3 a{};                 // local centre of a marker or diamond
    float width = 1;                   // line points or marker/diamond reach in point-metres
    // Marker diameter or diamond radius in points = clamp(reach / distance, b.x, b.y).
    schema::Vec3 b{};                 // b.z == 0 frames a selected marker, ignored for diamonds
    std::uint32_t rgba = 0xffffffff;   // red in the low byte
    schema::Vec3 c{};                 // triangle only, zero for markers and diamonds
    std::uint32_t row = 0;
    GizmoKind kind = GizmoKind::Line;
    std::uint32_t pickable = 0;       // bit 0 selects the owner, reserved bits must be zero
    std::uint32_t first = 0, size = 0;  // icon number or UTF-8 byte range, both zero for markers and diamonds
};

struct GizmoChunk {
    const void* components = nullptr;
    const std::uint8_t* flags = nullptr;
    std::uint32_t count = 0;
    std::uint32_t stride = 0;
    void* context = nullptr;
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

static_assert(std::is_standard_layout_v<schema::Vec3> && std::is_trivially_copyable_v<schema::Vec3>);
static_assert(sizeof(schema::Vec3) == 12 && alignof(schema::Vec3) == 4);
static_assert(offsetof(schema::Vec3, x) == 0);
static_assert(offsetof(schema::Vec3, y) == 4);
static_assert(offsetof(schema::Vec3, z) == 8);
static_assert(std::is_standard_layout_v<GizmoPrimitive> && std::is_trivially_copyable_v<GizmoPrimitive>);
static_assert(sizeof(GizmoPrimitive) == 64 && alignof(GizmoPrimitive) == 4);
static_assert(offsetof(GizmoPrimitive, a) == 0);
static_assert(offsetof(GizmoPrimitive, width) == 12);
static_assert(offsetof(GizmoPrimitive, b) == 16);
static_assert(offsetof(GizmoPrimitive, rgba) == 28);
static_assert(offsetof(GizmoPrimitive, c) == 32);
static_assert(offsetof(GizmoPrimitive, row) == 44);
static_assert(offsetof(GizmoPrimitive, kind) == 48);
static_assert(offsetof(GizmoPrimitive, pickable) == 52);
static_assert(offsetof(GizmoPrimitive, first) == 56);
static_assert(offsetof(GizmoPrimitive, size) == 60);
static_assert(std::is_standard_layout_v<GizmoChunk> && std::is_trivially_copyable_v<GizmoChunk>);
static_assert(sizeof(GizmoChunk) == 32 && alignof(GizmoChunk) == 8);
static_assert(offsetof(GizmoChunk, components) == 0);
static_assert(offsetof(GizmoChunk, flags) == 8);
static_assert(offsetof(GizmoChunk, count) == 16);
static_assert(offsetof(GizmoChunk, stride) == 20);
static_assert(offsetof(GizmoChunk, context) == 24);
static_assert(std::is_standard_layout_v<GizmoWriter> && std::is_trivially_copyable_v<GizmoWriter>);
static_assert(sizeof(GizmoWriter) == 48 && alignof(GizmoWriter) == 8);
static_assert(offsetof(GizmoWriter, data) == 0);
static_assert(offsetof(GizmoWriter, text) == 8);
static_assert(offsetof(GizmoWriter, capacity) == 16);
static_assert(offsetof(GizmoWriter, bytes) == 20);
static_assert(offsetof(GizmoWriter, count) == 24);
static_assert(offsetof(GizmoWriter, used) == 28);
static_assert(offsetof(GizmoWriter, row) == 32);
static_assert(offsetof(GizmoWriter, rgba) == 36);
static_assert(offsetof(GizmoWriter, pickable) == 40);
static_assert(offsetof(GizmoWriter, width) == 44);

inline constexpr std::uint64_t kGizmoLayout = [] {
    auto hash = core::fnv1a64("jage.editor.gizmo");
    constexpr std::uint64_t layout[] = {
        sizeof(schema::Vec3), alignof(schema::Vec3), offsetof(schema::Vec3, x),
        offsetof(schema::Vec3, y), offsetof(schema::Vec3, z), sizeof(GizmoPrimitive),
        alignof(GizmoPrimitive), offsetof(GizmoPrimitive, a), offsetof(GizmoPrimitive, width),
        offsetof(GizmoPrimitive, b), offsetof(GizmoPrimitive, rgba), offsetof(GizmoPrimitive, c),
        offsetof(GizmoPrimitive, row), offsetof(GizmoPrimitive, kind), offsetof(GizmoPrimitive, pickable),
        offsetof(GizmoPrimitive, first), offsetof(GizmoPrimitive, size), sizeof(GizmoChunk),
        alignof(GizmoChunk), offsetof(GizmoChunk, components), offsetof(GizmoChunk, flags),
        offsetof(GizmoChunk, count), offsetof(GizmoChunk, stride), offsetof(GizmoChunk, context),
        sizeof(GizmoWriter), alignof(GizmoWriter), offsetof(GizmoWriter, data),
        offsetof(GizmoWriter, text), offsetof(GizmoWriter, capacity), offsetof(GizmoWriter, bytes),
        offsetof(GizmoWriter, count), offsetof(GizmoWriter, used), offsetof(GizmoWriter, row),
        offsetof(GizmoWriter, rgba), offsetof(GizmoWriter, pickable), offsetof(GizmoWriter, width),
        static_cast<std::uint64_t>(GizmoKind::Line), static_cast<std::uint64_t>(GizmoKind::Triangle), static_cast<std::uint64_t>(GizmoKind::Icon),
        static_cast<std::uint64_t>(GizmoKind::Label), static_cast<std::uint64_t>(GizmoKind::Marker), static_cast<std::uint64_t>(GizmoKind::Diamond),
        static_cast<std::uint64_t>(GizmoKind::Outline), static_cast<std::uint64_t>(GizmoIcon::Directional), static_cast<std::uint64_t>(GizmoIcon::Point),
        static_cast<std::uint64_t>(GizmoIcon::Spot), static_cast<std::uint64_t>(GizmoIcon::Camera), static_cast<std::uint64_t>(GizmoIcon::Audio),
        static_cast<std::uint64_t>(GizmoIcon::Probe), static_cast<std::uint64_t>(GizmoIcon::Decal), static_cast<std::uint64_t>(GizmoIcon::Effect),
        static_cast<std::uint64_t>(GizmoFill::Wire), static_cast<std::uint64_t>(GizmoFill::Solid), static_cast<std::uint64_t>(GizmoVisible),
        static_cast<std::uint64_t>(GizmoSelected), static_cast<std::uint64_t>(GizmoLocked),
        static_cast<std::uint64_t>(GizmoKind::Point), static_cast<std::uint64_t>(GizmoKind::Axis),
        static_cast<std::uint64_t>(GizmoKind::Radius), static_cast<std::uint64_t>(GizmoKind::Box),
    };
    for (auto number : layout) hash = core::hash_combine(hash, number);
    return hash;
}();
static_assert(kGizmoLayout == 0xdcb597f0886b9dccULL);

struct GizmoDrawer {
    std::string_view name, component;
    void (*draw)(const GizmoChunk&, GizmoWriter&) = nullptr;
    float max_distance = 100;
    bool volatile_inputs = false;
    std::uint64_t unit = 0;
    void* context = nullptr;
    const bool* failed = nullptr;  // drop every chunk of a stopped drawer
};
inline constinit core::Registry<GizmoDrawer> gizmo_drawers("gizmo drawers", "editor", [](const GizmoDrawer& d) noexcept { return d.name; });

class Session;
// The editor unit owns its names and context until it replaces its drawers or clears them with an empty span.
bool set_gizmo_drawers(Session& s, std::span<const GizmoDrawer> drawers, std::uint64_t layout = kGizmoLayout);

}  // namespace jage::editor
