#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "jage/roads/document.hpp"
#include "jage/roads/needs.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {

// Final for callers: everything `build_junction` takes. Final for readers: strips, sweeps, kerb lines, bays and faults.
// Every point of a surface lies on one raster of 1/1024 m that all areas share.
inline constexpr std::int32_t kRasterPerMetre = 1024;

// Passage is the ground of a crossing where it cuts an island; it, lanes, parking and cycle strips lie level with the road.
enum class SurfaceStrip : std::uint8_t { road, passage, lane, parking, cycle, kerb_top, kerb_face, pavement, island, wall };
inline constexpr std::size_t kStripCount = 10;
[[nodiscard]] std::string_view strip_name(SurfaceStrip strip) noexcept;

struct WantedHeight {
    double height = 0, climb = 0;
    bool fixed = false;
};

struct ArmPoint {
    double metre = 0;
    XZ at, direction;
    // Half widths of the carriageway, both positive.
    double left = 0, right = 0;
    // A measured half width that no thing may push outward.
    bool left_fixed = false, right_fixed = false;
};

// A part of an arm's kerb with a height of its own, 0 to 0.30 m, that runs back to the arm's kerb over `run` metres on
// both sides. At 0 the kerb has no face, its line stays.
struct KerbHeight {
    bool left = true;
    double from = 0, to = 0, height = 0.025, run = 1;
};

// A lane, parking or cycle strip inside an arm's carriageway, between two distances left of its middle line.
struct ArmStrip {
    std::string id;
    SurfaceStrip strip = SurfaceStrip::parking;
    double from = 0, to = 0, right = 0, left = 0;
};

// One point of a finished model's edge and the strip between it and the next. Two points in one place are a kerb's face.
struct EdgePoint {
    XZ at;
    double height = 0;
    SurfaceStrip strip = SurfaceStrip::road;
};

// The edge of a finished model an arm ends at, from the arm's left to its right. The surface holds these points and none
// between them; widths and heights run over to the arm's own within `run` metres.
struct ModelEdge {
    std::vector<EdgePoint> points;
    double run = 16;
};

struct Arm {
    std::string id;
    std::vector<ArmPoint> points;
    double walk_left = 0, walk_right = 0, kerb = 0.12;
    // The carriageway falls by this much per metre away from its middle line.
    double fall = 0;
    int rank = 0;
    // A ring is closed: its last point is followed by its first.
    bool ring = false;
    // The way goes on past this end as a sweep; an end that does not lies inside the area.
    bool goes_on_start = false, goes_on_end = false;
    std::vector<KerbHeight> kerbs;
    std::vector<ArmStrip> strips;
    ModelEdge edge_start, edge_end;
    std::function<WantedHeight(double metre)> height;
};

// A ring of a roundabout that turns left, with points close enough for a kerb within 1 cm of the circle.
[[nodiscard]] Arm ring_arm(std::string id, XZ centre, double radius, double width);

[[nodiscard]] std::string_view answer_name(RoadAnswer answer) noexcept;

struct Thing {
    std::string id;
    XZ at;
    // Degrees from +z toward +x; the box is `box_across` wide and `box_along` deep along that direction.
    double turn = 0;
    double radius = 0, box_across = 0, box_along = 0;
    // A closed line of its own instead of a circle or a box: x to the right of the direction, z along it.
    std::vector<XZ> line;
    double clear = 0.25, lane = 2.75;
    RoadAnswer answer = RoadAnswer::Auto;
    bool building = false;
    XZ forward{0,1}, offset{};
    double lift = 0;
    // Offsets from at in the same raster as the surface.
    [[nodiscard]] std::vector<XZ> outline(double gap) const;
};

// Road and parking add to the carriageway; lane and cycle only name a part of it.
enum class FieldUse : std::uint8_t { road, parking, deck, island, pavement, green, water, lane, cycle };

struct Field {
    std::string id;
    FieldUse use = FieldUse::island;
    std::vector<XZ> line;
    double round = 0;
};

struct CornerRadius {
    std::uint32_t first = 0, second = 0;
    double radius = 6;
};

// A crossing at street level: every kerb it meets is `kerb` high over its width, and it cuts the islands it meets or stops
// at them. Where two low kerbs meet the lower one counts.
struct Crossing {
    std::string id;
    std::vector<XZ> line;
    double width = 4, kerb = 0.025, run = 1;
    bool cut = true;
};

struct Junction {
    std::vector<Arm> arms;
    std::vector<Thing> things;
    std::vector<Field> fields;
    std::vector<CornerRadius> corners;
    double corner_radius = 6;
    std::vector<Crossing> crossings;
};

struct SurfaceVertex {
    // Raster steps east and south of the surface's origin.
    std::int32_t x = 0, z = 0;
    // Metres above the origin's height.
    float y = 0;
    friend bool operator==(const SurfaceVertex&, const SurfaceVertex&) = default;
};

struct StripRange {
    std::uint32_t first = 0, count = 0;
};

// The front edge of a kerb with the road on its left: road vertices and the kerb's own above them.
struct KerbLine {
    std::vector<std::uint32_t> low, high;
    bool closed = false;
};

// One row of an arm's cross section from right to left: walk, kerb back, kerb front, middle, kerb front, kerb back, walk.
struct ArmRow {
    double metre = 0;
    std::array<SurfaceVertex, 7> points{};
};

// The part of an arm that its own sweep draws. The row next to the area holds the area's own points.
struct ArmSweep {
    std::uint32_t arm = 0;
    // The metre at the area; the sweep runs from there to the arm's start or end.
    double metre = 0;
    bool to_end = true;
    std::vector<ArmRow> rows;
    // All points of the area on that first row, from right to left; more than the row's own where a strip's line meets it.
    std::vector<SurfaceVertex> seam;
};

// What the things leave of a strip: from metre to metre of its arm.
struct Bay {
    std::uint32_t arm = 0, strip = 0;
    double from = 0, to = 0;
};

// What lies behind an edge of the border: open ground, an arm's sweep, a finished model, or the air beside a deck.
enum class BorderKind : std::uint8_t { side, seam, model, deck };

struct BorderEdge {
    // The vertex the edge starts at, the upper one where a kerb or a wall has two.
    std::uint32_t vertex = 0;
    // The arm whose side it is, -1 at a cap or a field; an arc between two arms belongs to the nearer one.
    std::int32_t arm = -1;
    bool left = false;
    BorderKind kind = BorderKind::side;
};

struct ThingAnswer {
    RoadAnswer done = RoadAnswer::Stand;
    // The least distance between its outline and the carriageway, and the least free width of an arm beside it, -1 where none is.
    double clear = 0, lane = -1;
};

enum class FaultKind : std::uint8_t { input, not_alone, cut_off, no_lane, too_close, step, steep, failed, answer };

struct Fault {
    FaultKind kind = FaultKind::input;
    Problem problem;
    XZ at;
    // Arms concerned, -1 for none, and the height, slope or width the sentence names.
    std::int32_t first = -1, second = -1;
    double amount = 0;
};

struct SurfaceTimes {
    // `surface_ms` is the part of `heights_ms` the system on the triangles takes.
    double outline_ms = 0, triangles_ms = 0, heights_ms = 0, surface_ms = 0;
};

struct RoadContact {
    std::uint32_t thing = 0, arm = 0;
    double metre = 0, width = 0, needed = 0;
    RoadAnswer answer = RoadAnswer::Stand;
    bool in_lane = false;
};

struct JunctionSurface {
    // Whole metres; the origin's height is a whole metre too.
    std::int64_t origin_x = 0, origin_y = 0, origin_z = 0;
    std::vector<SurfaceVertex> vertices;
    std::vector<std::uint32_t> triangles;
    std::array<StripRange, kStripCount> strips{};
    // Per triangle 1 where a deck field covers it.
    std::vector<std::uint8_t> deck;
    std::vector<KerbLine> kerbs;
    // The border of the whole surface as rings of raster points, the surface on their left.
    std::vector<std::vector<std::array<std::int32_t, 2>>> border;
    // Per ring and point of the border the edge that starts there.
    std::vector<std::vector<BorderEdge>> border_edges;
    std::vector<ArmSweep> sweeps;
    std::vector<ThingAnswer> things;
    std::vector<RoadContact> contacts;
    std::vector<Bay> bays;
    std::vector<Fault> faults;
    SurfaceTimes times;
    [[nodiscard]] std::uint64_t held_bytes() const noexcept;
    // The same surface has the same digest on every machine.
    [[nodiscard]] std::uint64_t digest() const noexcept;
    [[nodiscard]] XZ world(std::uint32_t vertex) const noexcept;
    [[nodiscard]] double height(std::uint32_t vertex) const noexcept;
};

[[nodiscard]] JunctionSurface build_junction(const Junction& junction);

// Exact counts over whole numbers; a sound surface has zero everywhere.
struct SurfaceCheck {
    std::uint32_t twice = 0, gaps = 0, flat = 0, crossing_kerbs = 0, open_faces = 0;
    [[nodiscard]] bool sound() const noexcept { return twice + gaps + flat + crossing_kerbs + open_faces == 0; }
};
[[nodiscard]] SurfaceCheck check_surface(const JunctionSurface& surface);

}  // namespace jage::roads
JAGE_FP_STRICT_END
