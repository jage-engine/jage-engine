#pragma once
#include "jage/scene/paint_pattern.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// Where the object brush puts its objects (manual 14, "Paint Objects"): places of a pattern without a repeat, a set's rules, what a stroke changes.
namespace jage::editor::brush {

using scene::paint::Kind;
inline constexpr std::size_t kKinds = 4;
[[nodiscard]] std::string_view kind_name(Kind kind) noexcept;
[[nodiscard]] bool parse_kind(std::string_view text, Kind& out) noexcept;

struct Range {
    float low = 0, high = 0;
    [[nodiscard]] bool operator==(const Range&) const = default;
};
inline constexpr float kNoHeight = 1000000;  // a height limit that is none

// A prefab of a set and its rules.
struct Entry {
    std::string name, prefab;
    Kind kind = Kind::Tree;
    float share = 1;                       // of its kind's places; more than 1 in all is shared in proportion, less leaves places empty
    float spacing = 5;                     // metres to the next of its kind
    float room = 0.5f;                     // metres around it that stay free of everything else
    Range scale{0.85f, 1.15f};
    float turn = 180, tilt = 3;            // degrees either way around the upright, and away from it
    float sink = 0;                        // metres into the ground
    float follow = 0;                      // 0 upright, 1 along the ground's normal
    Range slope{0, 40};                    // degrees
    Range height{-kNoHeight, kNoHeight};   // metres
    std::vector<std::string> layers;       // of the terrain, empty for any ground
    Range water{0, 0};                     // metres to the nearest water; a far end of 0 is none
    bool in_water = false;                 // may stand under water
    [[nodiscard]] bool operator==(const Entry&) const = default;
};
struct PaintSet {
    std::string name;
    std::vector<Entry> entries;
    [[nodiscard]] int find(std::string_view entry) const noexcept;  // -1 for none
};

// The metres between a kind's places, 0 for none: of all its entries, so one painted alone takes places the others would have had.
[[nodiscard]] float spacing_of(const PaintSet& set, Kind kind) noexcept;

using scene::paint::mix;
using scene::paint::share_of;
using scene::paint::Place;
using scene::paint::Pattern;

// The brush at one point of a stroke; `joined`: the stroke went there from the one before.
struct Dab {
    double x = 0, y = 0, z = 0;
    float nx = 0, ny = 1, nz = 0;
    float radius = 4;
    float lift = 60;  // how far above it the ground is looked for
    bool joined = false;
    [[nodiscard]] bool operator==(const Dab&) const = default;
};
struct Box { double x0 = 0, z0 = 0, x1 = 0, z1 = 0; };
// How much of the brush a place has, 0 to 1; with `y` only where that height is the brush's. `boxes`: around each dab, for a stroke of many.
[[nodiscard]] float covers(std::span<const Dab> dabs, double x, double z, float soft, const float* y = nullptr, std::span<const Box> boxes = {}) noexcept;
[[nodiscard]] Box around(const Dab* from, const Dab& to) noexcept;
[[nodiscard]] Box around(std::span<const Dab> dabs) noexcept;
// How far from the plane of a brush of that radius ground is still its own.
[[nodiscard]] double slack_of(double radius) noexcept;
// The brush's plane at a place, and from where a ray looks down for the ground there.
struct Level {
    float y = 0, slack = 0, from = 0;
    double share = std::numeric_limits<double>::infinity();  // how far from the brush's middle, 1 at its edge
    [[nodiscard]] bool same(const Level& o) const noexcept { return y == o.y && slack == o.slack && from == o.from; }
};
[[nodiscard]] Level level_of(const Dab* from, const Dab& to, double x, double z) noexcept;
[[nodiscard]] Level level_at(std::span<const Dab> dabs, double x, double z, std::size_t* nearest = nullptr) noexcept;

enum class Refusal : std::uint8_t { None, NoGround, Covered, Surface, Slope, Height, Layer, Water, Blocked, Crowded, Loading, Count };
inline constexpr std::size_t kRefusals = static_cast<std::size_t>(Refusal::Count);
[[nodiscard]] std::string_view refusal_text(Refusal why) noexcept;

// What stands or lies at a place of the pattern.
struct Ground {
    bool asked = false;                 // the rest is known
    Refusal refused = Refusal::None;    // by the brush itself: no ground, a roof, a mesh that never came
    bool mesh = false;                  // not terrain
    std::uint32_t layers = ~0u;         // of the mesh: its render layers
    float y = 0, nx = 0, ny = 1, nz = 0;
    float over = 0;                     // how far something beside it rises above the slope
    bool wet = false;
    float water = std::numeric_limits<float>::infinity();
    std::int32_t layer = -1;            // of the terrain's list, -1 off the terrain
};

enum class Mode : std::uint32_t { Paint, Erase, Thin, Replace };
[[nodiscard]] std::string_view mode_name(Mode mode) noexcept;
struct Op {
    Mode mode = Mode::Paint;
    float density = 0.6f, soft = 0.5f;
    std::string only;                   // the one entry it is for
    bool terrain = true, objects = true;  // what it paints on
    std::uint32_t layers = ~0u;         // of the objects: their render layers
    [[nodiscard]] bool operator==(const Op&) const = default;
};

// What stands in the scene, as far as it matters to a stroke.
enum class Whose : std::uint8_t {
    Painted,   // as the brush made it
    Changed,   // painted, and changed by hand since
    Loose,     // of a prefab of the set, put there by hand
    Other,     // anything else that wants its room
    KeptFree,  // nothing: what stood there was deleted by hand
};
struct Standing {
    double x = 0, z = 0;
    float y = 0;
    Kind kind = Kind::Tree;
    Whose whose = Whose::Painted;
    bool fixed = false;                 // hidden or locked in the editor: nothing takes it away
    bool of_set = false;                // of the set the brush paints with
    int entry = -1;                     // of that set
    std::uint32_t seed = 0;
    std::uint64_t place = 0;
    float spacing = 5, room = 0.5f;
    float pattern = 0;                  // the spacing of the pattern its place is of
    std::uint32_t owner = 0;            // the caller's number for it
};
class Crowd {
public:
    std::uint32_t add(const Standing& s);
    void remove(std::uint32_t at);
    void clear();
    [[nodiscard]] std::size_t size() const noexcept { return all_.size(); }
    [[nodiscard]] const Standing& operator[](std::size_t at) const noexcept { return all_[at]; }
    [[nodiscard]] Standing& at(std::size_t at) noexcept { return all_[at]; }
    [[nodiscard]] bool gone(std::size_t at) const noexcept { return gone_[at]; }
    void in_box(const Box& box, std::vector<std::uint32_t>& out) const;
    // The nearest thing that leaves no room at a place, or -1; `without`: what is gone meanwhile, by number.
    [[nodiscard]] std::int64_t blocked(double x, double z, float y, Kind kind, float spacing, float room, const std::vector<bool>* without = nullptr) const;

private:
    [[nodiscard]] static std::int64_t cell(double v) noexcept;
    [[nodiscard]] static std::uint64_t key(std::int64_t i, std::int64_t j) noexcept;
    std::vector<Standing> all_;
    std::vector<bool> gone_;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells_;
    std::array<float, kKinds> spacing_{};
    float room_ = 0;
};

struct Candidate { Place at; Ground ground; };

// The entry that takes a place, -1 for none: why, or None where the shares leave it empty.
[[nodiscard]] int choose(const PaintSet& set, const std::vector<std::string>& layers, const Op& op, const Place& at, const Ground& ground, Refusal& why);

struct Outcome {
    struct New { std::uint32_t candidate = 0; int entry = -1; };
    std::vector<New> made;
    std::vector<std::uint32_t> gone;                               // of the crowd
    std::vector<std::pair<std::uint32_t, int>> changed;            // of the crowd, with the entry that replaces it
    std::array<std::uint32_t, kRefusals> refused{};
};
// What a stroke changes; `layers` are the terrain's names, `loose` lets an eraser take what somebody placed by hand.
void resolve(const PaintSet& set, const std::vector<std::string>& layers, const Op& op, std::span<const Dab> dabs, std::span<const Candidate> candidates,
             const Crowd& crowd, bool loose, Outcome& out);

// How a new object stands: its place, turn as a quaternion and size, before the prefab's own turn and size.
struct Stand {
    double x = 0, y = 0, z = 0;
    float qx = 0, qy = 0, qz = 0, qw = 1;
    float scale = 1;
};
[[nodiscard]] Stand stand(const Entry& entry, const Place& at, const Ground& ground) noexcept;

}  // namespace jage::editor::brush
