#pragma once
#include <array>
#include <optional>
#include <string>
#include <unordered_map>

#include "junction_rings.hpp"
#include "jage/roads/junction.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::area {

// A corner starts at most this far from where the edges cross.
inline constexpr double kCornerRun = 12.0;
inline constexpr double kKerbWidth = 0.14;
inline constexpr double kRun = 16.0;
inline constexpr std::uint32_t kNone = 0xffffffffu;
inline constexpr std::size_t kLeft = 0, kRight = 1;

[[nodiscard]] std::string in_metres(double v);
[[nodiscard]] double smooth(double from, double to, double x) noexcept;

struct Near {
    double metre = 0, sideways = 0, distance = 0;
    std::uint32_t index = 0;
    double part = 0;
    // The place lies past an end of the line.
    bool beyond = false;
};

// The edge of a finished model on the raster, from right to left. A point has a height below its kerb, above it, or both.
struct Model {
    std::size_t row = 0;
    std::vector<Pt> points;
    std::vector<double> low, high;
    // Per side the kerb's front and back among the points, and how far left of the line they and the last point lie.
    std::array<std::size_t, 2> front{}, back{};
    std::array<double, 2> edge{}, kerb{}, walk{};
    double middle = 0, run = 0;
};

// An arm in the area's frame, its edges after the things have moved them.
struct ArmLine {
    const Arm* arm = nullptr;
    bool ring = false;
    // The arm's own metre at the first row.
    double first = 0, length = 0;
    // The ground goes on past the start and the end, as a sweep or as a model.
    std::array<bool, 2> open{};
    std::array<std::optional<Model>, 2> model;
    std::vector<KerbHeight> kerbs;
    std::array<std::vector<char>, 2> held;
    std::array<std::vector<double>, 2> walk_at;
    std::vector<double> metre;
    std::vector<V2> centre, along, left;
    std::array<std::vector<double>, 2> half;
    std::array<double, 2> walk_width{};
    std::vector<Pt> middle;
    std::array<std::vector<Pt>, 2> front, back, walk;

    [[nodiscard]] std::size_t size() const noexcept { return centre.size(); }
    [[nodiscard]] std::size_t spans() const noexcept { return ring ? size() : size() - 1; }
    [[nodiscard]] Near nearest(V2 p) const noexcept;
    // `row` takes the row before `m` and the part of the way to the next.
    [[nodiscard]] V2 at(double m, V2* direction = nullptr, Near* row = nullptr) const noexcept;
    [[nodiscard]] double half_at(std::size_t side, const Near& near) const noexcept;
    [[nodiscard]] double kerb_at(std::size_t side, double m) const noexcept;
    [[nodiscard]] bool has_walk(std::size_t side) const noexcept;
    // How far `p` lies outside the carriageway's strip.
    [[nodiscard]] double outside(const Near& near) const noexcept;
    // The way from metre a to metre b along the line, the short way round a ring.
    [[nodiscard]] double apart(double a, double b) const noexcept;
    void index_blocks();

private:
    struct Block {
        V2 low, high;
    };
    std::vector<Block> blocks_;
};

struct ArmVertex {
    std::uint32_t arm = kNone, side = 0, index = 0;
};

// A rounded corner between two arms' edges.
struct Fillet {
    std::vector<Pt> points;
    // The arms on the way into the arc and out of it, kNone for a cap.
    std::array<std::uint32_t, 2> arm{kNone, kNone}, side{0, 0};
    std::array<double, 2> metre{};
    double radius = 0;
    V2 corner;
};

struct Outline {
    // Carriageway, with its kerb, and with its walks.
    Rings road, kerb, all;
    std::vector<Fillet> fillets;
    std::unordered_map<std::uint64_t, double> kerb_heights;
    // Closed lines whose inside is not the surface's although a kerb runs round it.
    Rings holes;
};

// What stands in or beside the road, in the area's frame.
struct Foot {
    V2 at, axis;
    double across = 0, along = 0, radius = 0;
    std::vector<V2> shape;
    [[nodiscard]] V2 probe() const noexcept { return shape.empty() ? at : shape[0]; }
    [[nodiscard]] bool sound() const noexcept { return radius > 0 || across > 0; }
    // Half its extent in a direction, without what it wants clear.
    [[nodiscard]] double extent(V2 d) const noexcept;
    // Its corners, or none for a round one.
    [[nodiscard]] std::vector<V2> corners() const;
    [[nodiscard]] Ring outline(double grown) const;
};

// Where one thing stands on one arm.
struct Stand {
    std::uint32_t thing = 0, arm = 0;
    double metre = 0, sideways = 0, across = 0, along = 0, width = 0;
    RoadAnswer answer = RoadAnswer::Stand;
    bool in_lane = false;
};

// Two arms part here although their carriageways still run into each other: from this row of `a` on each side is its own.
struct Parting {
    std::uint32_t a = 0, b = 0;
    // It holds from the first to the last of these metres of arm a, which lie in the direction of `way`.
    double metre_a = 0, metre_end = 0;
    int way = 1;
    // Where their edges cross, and the greatest radius that corner may have.
    V2 corner;
    double radius = 1e9;
};

struct Cut {
    std::uint32_t arm = 0, index = 0;
    bool to_end = true;
};

// A part of the carriageway with a name of its own.
struct Marking {
    Rings rings;
    SurfaceStrip strip = SurfaceStrip::road;
};

constexpr std::int32_t kMeasured = -2;

struct Work {
    const Junction* in = nullptr;
    std::int64_t origin_x = 0, origin_z = 0;
    std::vector<ArmLine> arms;
    std::unordered_map<std::uint64_t, ArmVertex> vertices;
    std::vector<Foot> feet;
    std::vector<Stand> stands;
    // Per arm, side and row what stopped the edge on its way out: a thing's index, kMeasured or -1.
    std::vector<std::array<std::vector<std::int32_t>, 2>> stopped;
    Rings cut_out, dividers;
    // Per arm and point the height after all arms are lifted together, and its climb.
    std::vector<std::vector<double>> heights, climbs;
    std::vector<Parting> partings;
    // Open lines at which the ground may step.
    std::vector<std::vector<Pt>> walls;
    std::vector<Marking> markings;
    std::vector<std::vector<Pt>> marks;
    std::vector<Bay> bays;
    Rings decks;
    double steepest = 0, limit = 0;
    Outline outline;
    std::vector<Cut> cuts;
    std::vector<Fault>* faults = nullptr;
    std::vector<ThingAnswer>* answers = nullptr;

    [[nodiscard]] V2 local(XZ p) const noexcept { return {p.x - static_cast<double>(origin_x), static_cast<double>(origin_z) - p.z}; }
    [[nodiscard]] XZ world(V2 v) const noexcept { return {static_cast<double>(origin_x) + v.x, static_cast<double>(origin_z) - v.y}; }
    void fault(FaultKind kind, std::string item, std::string field, std::string sentence, V2 at, std::int32_t first = -1, std::int32_t second = -1, double amount = 0,
               Level level = Level::error);
};

// Steps in order; each is false when the area has no surface.
[[nodiscard]] bool lay_arms(Work& work);
void ask_things(Work& work, RoadAnswer round, std::size_t only);
// Runs the edges and walks of an arm over to the model it ends at.
void fit_models(Work& work);
[[nodiscard]] double pair_radius(const Junction& in, std::uint32_t a, std::uint32_t b);
// Lifts all arms together and finds where two of them have to part.
void level_arms(Work& work);
[[nodiscard]] bool draw_road(Work& work);
[[nodiscard]] bool draw_bands(Work& work);
// Clearance and free lane of every thing, taken from the finished carriageway.
void measure_things(Work& work);
[[nodiscard]] bool cut_ends(Work& work);
// The parts of the carriageway that have a name, and the lines they and the crossings add.
[[nodiscard]] bool mark_strips(Work& work);
// The kerb's height at a place on the carriageway's edge.
[[nodiscard]] double kerb_height(const Work& work, V2 p);
// What a crossing leaves of that height.
[[nodiscard]] double lowered(const Work& work, V2 p, double height);
[[nodiscard]] bool usable(const Work& work, const Crossing& crossing);
[[nodiscard]] bool crossing_ring(const Work& work, const Crossing& crossing, double more, Rings& out);
[[nodiscard]] bool field_rings(const Work& work, const Field& field, Rings& out);
[[nodiscard]] bool usable(const Work& work, const Field& field);

// The arms' shares of a place, those behind a parting left out.
struct Share {
    std::uint32_t arm = 0;
    double part = 0;
    Near near;
};
void shares(const Work& work, V2 p, std::vector<Share>& out);
[[nodiscard]] double level_at(const Work& work, std::uint32_t arm, const Near& near, bool climb = false) noexcept;

// A symmetric positive system kept as rows from their first entry on.
class Envelope {
public:
    explicit Envelope(std::size_t n) : right_(n, 0.0) {}
    void add(std::uint32_t i, std::uint32_t j, double v) { entries_.push_back(i >= j ? Entry{i, j, v} : Entry{j, i, v}); }
    void add_right(std::uint32_t i, double v) { right_[i] += v; }
    // One equation of a least-squares system.
    void add_row(std::span<const std::pair<std::uint32_t, double>> row, double right);
    [[nodiscard]] std::vector<double> solve();

private:
    struct Entry {
        std::uint32_t i, j;
        double v;
    };
    std::vector<Entry> entries_;
    std::vector<double> right_;
};

}  // namespace jage::roads::area
JAGE_FP_STRICT_END
